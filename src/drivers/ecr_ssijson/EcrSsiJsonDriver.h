#pragma once
// Драйвер термінала SSI JSON: хід фінансової команди й з'ясування її долі. Правила -
// docs/specs/2026-12-18-ssi-json-acquiring-design.md §5.3.3-§5.3.5, §5.3.10. Рішення про гроші тут не
// дублюються: чий запис і яка категорія - SsiOutcome; гейт, слот, покоління, знімок - AcquiringOperation.
#include <atomic>
#include <chrono>
#include <cstdint>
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
    int gateMs = 8000;          ///< з'ясування на гейті, разом із відкриттям зв'язку
    int inquireMs = 3000;       ///< з'ясування в InquireLastOutcome, без відкриття зв'язку
    int reportMs = 15000;       ///< Audit: від XReport до зміни відповіді GetLastReport
};

/// Публічні методи можна кликати з різних потоків: команди розводить слот AcquiringOperation.
class EcrSsiJsonDriver : private IAcquiringPort {
public:
    explicit EcrSsiJsonDriver(EcrSsiTimings timings = {});
    ~EcrSsiJsonDriver() override;   ///< як Close
    EcrSsiJsonDriver(const EcrSsiJsonDriver&) = delete;
    EcrSsiJsonDriver& operator=(const EcrSsiJsonDriver&) = delete;

    /// Спершу як Close, потім нова ціль, з'єднання й PingDevice. Невдача ціль не скасовує: наступна команда чи
    /// InquireLastOutcome відкриє зв'язок сама. Та сама ціль - знімок долі лишається. Інша - «очікує» завершується
    /// як TARGET_CHANGED і гейта не тримає, навіть коли нова адреса не відповіла (ADR-0023).
    ResultEnvelope Open(const std::string& host, int port);
    /// Чекає активну операцію; перепідключення, з'ясування й очікування звіту перериває (§5.3.10 п. 8).
    void Close();
    bool IsReady() const;   ///< останній запит дістав відповідь
    /// Канал відкрито або слот зайнятий: під час перепідключення каналу немає, а ціль драйвер тримає (§5.4.1).
    bool HasSomethingToClose() const;
    /// Ключ цілі, за яким Open відрізняє інший термінал.
    static std::string TargetKeyOf(const std::string& host, int port);

    /// Мерчант наступних команд; з ним же знімок звіряє merchantCheck.
    void SetMerchant(const std::string& merchantId);
    void SetRequestId(const std::string& id, bool repeated);

    AcquiringReply Purchase(double amount);
    AcquiringReply Refund(double amount, const OriginalRef& orig);   ///< обов'язковий approvalCode
    /// Без invoiceNumber - UNSUPPORTED, і ідентифікатор запиту лишається відкатному Refund (§5.3.3).
    AcquiringReply Void(double amount, const OriginalRef& orig);
    /// Скасувати оплату, проведену на іншу суму: номер операції завжди новий, ідентифікатор каси не вживається.
    AcquiringReply CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn);

    bool StartPurchase(double amount);
    bool StartRefund(double amount, const OriginalRef& orig);
    void CancelOperation();
    JobState OperationState() const;
    bool TryGetOperationResult(AcquiringReply& out) const;

    int LastStatus() const;   ///< номер стану термінала: S00 -> 0; -1 - ще не було
    AcquiringReply InquireLastOutcome();
    /// Те саме, але лише про операцію покоління generation; nullopt - знімок уже не її, нічого не змінено.
    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation);
    void SetTrace(bool on);

    // Звичайні команди (§5.3.9): слот займають (інакше CONCURRENT), знімка не пишуть. Гейт має лише DayTotals.
    ResultEnvelope Probe();              ///< ok, description - «на зв'язку, стан Sxx»
    ResultEnvelope TerminalIdentity();   ///< payload {serialNumber, version}; порожній номер - термінал його не дав
    ResultEnvelope MerchantList();       ///< payload {merchants: [{merchantId, terminalId, merchantName}]}
    ResultEnvelope Audit();              ///< X-звіт; payload {receipt} - текст підсумків
    AcquiringReply DayTotals();          ///< звірка, закриває зміну; payload {receipt}. (unverified)

private:
    using Clock = std::chrono::steady_clock;

    /// Що відомо про відправлену команду. Живе між Perform і пізнішими TryResolve; доступ - лише у
    /// власника слота. uid прив'язує стан до операції: чужого не застосовуємо.
    struct Trail {
        std::string uid;
        SsiAck ack = SsiAck::Unknown;
        bool sessionAlive = false;       ///< сесія, якою пішла команда, ще відкрита
        bool leftIdle = false;           ///< після відправки бачили стан, відмінний від S00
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
        Clock::time_point reopenUntil{}; ///< лише single: пізніше сесії не перевідкривати - з'єднання вийшло б за межу гейта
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
    AcquiringLinkInfo Describe(const AcquiringIntent& intent, const AcquiringResolution* resolution) override;
    std::string GateText(const AcquiringIntent& intent, const AcquiringResolution* resolution) override;

    AcquiringIntent MakeIntent(const char* method, double amount, const OriginalRef& orig = {}) const;
    std::string Merchant() const;

    AcquiringOutcome Await(const AcquiringIntent& intent, Watch& watch);
    AcquiringOutcome Conclude(const AcquiringIntent& intent, const Finding& found, Watch& watch);
    /// Єдине місце, де вирішується, чи досить доказів: дозрілість і відлік непридатних відповідей.
    Finding Search(const AcquiringIntent& intent, Watch& watch);
    std::string OwnReceipt(Watch& watch);

    SsiAskResult Request(Watch& watch, const std::string& method, const nlohmann::ordered_json& params = nullptr);
    std::string AskStatus(Watch& watch);   ///< порожньо - стану не дізнались
    void Pause(const Watch& watch, int ms) const;
    void NoteStatus(const std::string& status);
    void NoteCommandSession();
    void CloseLink();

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
    std::atomic<int> lastStatus_{ -1 };   ///< стан термінала target_: інша ціль його скидає
    mutable std::mutex merchantMutex_;
    std::string merchant_;
    std::string target_;   ///< пише дія Open; доступ - лише у власника слота
    Trail trail_;
    AcquiringOperation op_;   ///< останнім: зупиняється раніше за все, чим користується порт
};
