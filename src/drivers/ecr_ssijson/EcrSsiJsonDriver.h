#pragma once
// Драйвер термінала SSI JSON: хід фінансової команди й з'ясування її долі. Правила -
// docs/specs/2026-12-18-ssi-json-acquiring-design.md §5.3.3-§5.3.5, §5.3.10. Рішення про гроші тут не
// дублюються: чий запис і яка категорія - SsiOutcome; слот, покоління, операції з невідомою долею - AcquiringOperation.
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include "../AcquiringOperation.h"
#include "../IAcquiringDriver.h"
#include "SsiLink.h"
#include "SsiOutcome.h"

/// Числа часу в мілісекундах. Тести скорочують усі разом, зберігаючи співвідношення.
struct EcrSsiTimings {
    SsiLinkTimings link;
    int operationMs = 180000;   ///< уся фінансова команда
    int offlineMs = 60000;      ///< без жодної відповіді термінала
    int maturityMs = 8000;      ///< доки неуспіх не остаточний, якщо термінал не виходив із S00
    int unusableMs = 8000;      ///< скільки мусять тривати непридатні відповіді на пошук
    int firstPollMs = 500;      ///< від підтвердження команди до першого GetStatus
    int pollMs = 300;           ///< між наступними GetStatus
    int reconnectMs = 700;      ///< між спробами після запиту без відповіді
    int inquireMs = 3000;       ///< увесь InquireOutcomeOf разом із відкриттям зв'язку: доти форма 1С не відповідає
    int reportMs = 15000;       ///< Audit: від XReport до зміни відповіді GetLastReport
};
static_assert(EcrSsiTimings{}.inquireMs <= 3000, "контракт §4.1: ИтогОперацииJSON SSI - не довше 3 с");

/// Публічні методи можна кликати з різних потоків: команди розводить слот AcquiringOperation.
class EcrSsiJsonDriver : private IAcquiringPort {
public:
    /// journalObject - номер об'єкта компоненти в журналі; 0 - події обміну нічиї.
    explicit EcrSsiJsonDriver(EcrSsiTimings timings = {}, unsigned journalObject = 0);
    ~EcrSsiJsonDriver() override;   ///< як Close
    EcrSsiJsonDriver(const EcrSsiJsonDriver&) = delete;
    EcrSsiJsonDriver& operator=(const EcrSsiJsonDriver&) = delete;

    /// Спершу як Close, потім нова ціль, з'єднання й PingDevice. Невдача ціль не скасовує: наступна команда чи
    /// InquireOutcomeOf відкриє зв'язок сама. Операцій з невідомою долею зміна цілі не завершує: вони чекають на свій
    /// термінал.
    ResultEnvelope Open(const std::string& host, int port);
    /// Чекає активну операцію; перепідключення, з'ясування й очікування звіту перериває (§5.3.10 п. 8).
    void Close();
    /// Close без дописування журналу: для невдалого Open. Повільний диск його не затримує, а серія невдалих спроб лишається
    /// однією.
    void Abandon();
    bool IsReady() const;   ///< останній запит дістав відповідь
    /// Канал відкрито або слот зайнятий: під час перепідключення каналу немає, а ціль драйвер тримає (§5.4.1).
    bool HasSomethingToClose() const;
    /// Ключ цілі, за яким Open відрізняє інший термінал.
    static std::string TargetKeyOf(const std::string& host, int port);

    /// Мерчант наступних команд. Уже проведених не стосується: merchantCheck звіряє запис із мерчантом операції.
    void SetMerchant(const std::string& merchantId);
    void SetRequestId(const std::string& id);

    AcquiringReply Purchase(double amount);
    AcquiringReply Refund(double amount, const OriginalRef& orig);   ///< обов'язковий approvalCode
    /// Власна операція Void, на дріт іде лише номер чека; без нього чи без rrn - BAD_INPUT. Чи нею скасовувати, вирішує
    /// адаптер (EcrSsiJsonAcquiring::Void).
    AcquiringReply Void(double amount, const OriginalRef& orig);
    /// Скасувати оплату, проведену на іншу суму: номер операції завжди новий, ідентифікатор каси не вживається.
    AcquiringReply CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn);

    /// Доля операції покоління generation з однією спробою з'ясування; nullopt - клас її не пам'ятає. Операція іншого
    /// термінала - «очікує» одразу: на дріт не йде нічого.
    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation);

    // Звичайні команди (§5.3.9): слот займають (інакше CONCURRENT), операцій не запам'ятовують.
    ResultEnvelope Probe();              ///< ok, description - «на зв'язку, стан Sxx»
    ResultEnvelope TerminalIdentity();   ///< payload {serialNumber, version}; порожній номер - термінал його не дав
    ResultEnvelope MerchantList();       ///< payload {merchants: [{merchantId, terminalId, merchantName}]}
    ResultEnvelope Audit();              ///< X-звіт; payload {receipt} - текст підсумків
    AcquiringReply DayTotals();          ///< звірка, закриває зміну; payload {receipt}. (unverified)

private:
    using Clock = std::chrono::steady_clock;

    /// Що відомо про відправлену команду. Живе між Perform і пізнішими TryResolve, свій у кожної операції. Змінює лише
    /// власник слота.
    struct Trail {
        std::string target;              ///< ціль, на яку пішла команда; далі не змінюється
        SsiAck ack = SsiAck::Unknown;
        bool sessionAlive = false;       ///< сесія, якою пішла команда, ще відкрита
        bool latest = true;              ///< після неї на цю ціль команд не слали: зайнятий стан може бути її
        bool leftIdle = false;           ///< після відправки бачили стан, відмінний від S00, поки вона була останньою
        Clock::time_point matureAt{};    ///< далі неуспіх остаточний, навіть якщо іншого стану не бачили
        std::optional<Clock::time_point> unusableSince;   ///< перша з непридатних відповідей поспіль
    };

    /// Межі однієї роботи з терміналом і чи відповідає він.
    struct Watch {
        const AcquiringContext& ctx;
        Clock::time_point deadline;
        Clock::time_point silentUntil;   ///< рухає кожна відповідь
        bool breakable = false;          ///< зупинка перериває й на живому зв'язку: з'ясування і очікування звіту
        bool single = false;             ///< одна спроба: після запиту без відповіді далі не йти
        bool answered = true;            ///< останній запит дістав відповідь, хоч би й непридатну
        int LeftMs() const;
        /// Фінансову операцію, що отримує відповіді, зупинка не перериває.
        bool Stopped() const { return ctx.StopRequested() && (breakable || !answered); }
    };

    /// Підсумок одного пошуку запису.
    struct Finding {
        enum class Kind { Unknown, Record, NotFound, UidTaken, Code };
        Kind kind = Kind::Unknown;
        /// Для Unknown - схвалений запис за номером, якому бракує лише відповіді GetLastResult.
        std::optional<SsiResponse> record;
        bool receiptIsOwn = false;
        std::string code;
    };

    // IAcquiringPort
    std::string TargetKey() override;
    AcquiringOutcome Perform(AcquiringIntent& intent, AcquiringContext& ctx) override;
    std::optional<AcquiringResolution> TryResolve(const AcquiringQuery& query, const AcquiringContext& ctx) override;
    AcquiringJudgement Judge(const AcquiringEvidence& evidence) override;
    void OnPending(std::uint64_t generation, const AcquiringIntent& intent) override;

    AcquiringIntent MakeIntent(const char* method, double amount, const OriginalRef& orig = {}) const;
    std::string Merchant() const;

    AcquiringOutcome Await(const AcquiringIntent& intent, Watch& watch);
    AcquiringOutcome Conclude(const AcquiringIntent& intent, const Finding& found, Watch& watch);
    /// Єдине місце, де вирішується, чи досить доказів: дозрілість і відлік непридатних відповідей. Операцію називають
    /// лише номер і метод з intent, стан її пошуку - trail.
    Finding Search(const AcquiringIntent& intent, Trail& trail, Watch& watch);
    std::string OwnReceipt(Watch& watch);

    SsiAskResult Request(Watch& watch, const std::string& method, const nlohmann::ordered_json& params = nullptr);
    std::string AskStatus(Watch& watch);   ///< порожньо - стану не дізнались
    void Pause(const Watch& watch, int ms) const;
    /// Закриту сесію врахувати в усіх операціях, чия команда нею пішла.
    void NoteCommandSession();
    /// Кликати перед відправкою команди на target_: зайнятий стан термінала попереднім уже не належить.
    void NoteNewCommand();
    void CloseLink();
    void SetTarget(const std::string& target);
    /// Операція чекає на інший термінал. З будь-якого потоку.
    bool IsElsewhere(std::uint64_t generation) const;

    // Звичайні команди
    /// Запит наявною чи новою сесією. nullopt - з'єднання немає, нічого не надіслано.
    std::optional<SsiAskResult> SendPlain(const std::string& method, const nlohmann::ordered_json& params = nullptr);
    /// Запит, що сам є командою. nullopt - у response відповідь без помилки, інакше конверт невдачі.
    std::optional<ResultEnvelope> AskPlain(const std::string& method, SsiResponse& response);
    /// Стан перед командою звіту. nullopt - можна слати.
    std::optional<ResultEnvelope> RefuseReport();
    nlohmann::ordered_json ReportParams() const;
    /// Підсумок команди звіту: failure - команди не прийнято, не надіслано, на неї не відповіли або новий звіт
    /// прийшов з помилкою.
    struct ReportRun {
        std::optional<ResultEnvelope> failure;
        bool maybeSent = false;   ///< лише за failure: команда могла дійти
        /// Остання відповідь GetLastReport; порожньо, якщо вона з помилкою або це звіт іншого типу.
        std::optional<nlohmann::ordered_json> report;
        bool changed = false;     ///< report - новий, а не той, що був до команди
    };
    ReportRun RunReport(const AcquiringContext& ctx, const char* method, int limitMs);
    /// Чекати нового звіту: не довше limitMs, не довше offlineMs без відповіді й доки пристрій не закривають.
    void AwaitReport(const AcquiringContext& ctx, const char* method, int limitMs, const SsiResponse& before,
                     ReportRun& run);
    ResultEnvelope RunAudit(const AcquiringContext& ctx);
    ResultEnvelope RunZReport(const AcquiringContext& ctx);

    const EcrSsiTimings timings_;
    SsiLink link_;
    mutable std::mutex merchantMutex_;
    std::string merchant_;
    /// Змінює target_ і склад trails_ лише власник слота, під замком; сам він читає без замка, решта потоків - під ним.
    mutable std::mutex targetMutex_;
    std::string target_;
    std::map<std::uint64_t, Trail> trails_;   ///< за поколінням, лише операції, чию долю ще не з'ясовано
    Trail active_;   ///< команда, що йде: покоління вона дістає, коли її доля лишилась невідомою
    AcquiringOperation op_;   ///< останнім: зупиняється раніше за все, чим користується порт
};
