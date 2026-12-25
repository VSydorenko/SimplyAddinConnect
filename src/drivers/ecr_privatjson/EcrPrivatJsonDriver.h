#pragma once
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <string>
#include <chrono>
#include <atomic>
#include <functional>
#include <optional>
#include <cstdint>
#include <vector>
#include <nlohmann/json.hpp>
#include "../../platform/DeviceExchange.h"
#include "../../platform/ResultEnvelope.h"
#include "../../platform/JobEngine.h"
#include "../../transport/RequestTypes.h"
#include "../AcquiringOperation.h"

class DeviceSession;
class ITransport;

/// Розібраний рядок підключення.
struct EcrConnParams {
    enum class Kind { Tcp, Com } kind = Kind::Tcp;
    std::string host;        ///< для Tcp
    int tcpPort = 2000;      ///< для Tcp
    std::string comPort;     ///< для Com, напр. "COM3"
    int baud = 115200;       ///< для Com
};

/// Стан зв'язку з терміналом (ecrprivatjson.md §5.2). НЕ дублює connected_ транспорту:
/// Ready означає «термінал відповів на Ping», а не «сокет відкрився».
enum class LinkState { Disconnected, Connecting, Ready };

/// Пілотний драйвер ECRPrivatJSON: розбір підключення, фабрика транспорту, життєвий
/// цикл за еталонною схемою протоколу, операції (ecrprivatjson.md §6).
/// Життєвий цикл фінансової операції (слот, ідентифікатор, операції з невідомою долею) веде AcquiringOperation
/// (ADR-0020); драйвер - її порт із фоновим з'ясуванням.
class EcrPrivatJsonDriver : private IAcquiringPort {
public:
    // Конструктор/деструктор — поза класом (у .cpp): unique_ptr<DeviceSession> над
    // forward-оголошеним типом вимагає повного типу при інстанціюванні спецчленів;
    // out-of-line визначення тримає цю вимогу в TU драйвера (не протікає у фасад).
    /// journalObject - номер об'єкта компоненти в журналі; 0 - події обміну нічиї.
    explicit EcrPrivatJsonDriver(unsigned journalObject = 0);
    ~EcrPrivatJsonDriver() override;

    /// Розбір рядка підключення → out. false, якщо не розібрано:
    ///   tcp://host:port — host як IPv4/hostname (IPv6-літерали не підтримуються);
    ///   COMn[:baud[,8,N,1]] — з рядка береться лише baud (дефолт 115200); формат кадру
    ///   завжди 8N1 (протокол §1), поля після baud ігноруються.
    static bool ParseConnString(const std::string& s, EcrConnParams& out);

    /// Еталонна схема: Ping(+dc) → Identify(+dc) → постійний конект. true — на зв'язку.
    bool Connect(const std::string& connString);
    void Disconnect();
    bool IsConnected() const;
    /// Сесія є: сокет відкритий або супервізор його перевідкриє. Кликати з потоку, що кличе Connect і Disconnect.
    bool HasSession() const;

    /// Термінал відповів на Ping (ecrprivatjson.md §5.2); доки ні, команда дістає RECONNECTING.
    /// Внутрішній IsConnected() лишається «сокет відкритий».
    bool IsReady() const;

    /// Покоління з'єднання (ecrprivatjson.md §5.2). Публічний ЛИШЕ заради детермінованого тесту
    /// епохи (SetBeforeReadyHookForTest): тест чекає ЗМІНИ епохи замість непрямого проксі IsConnected().
    std::uint64_t LinkEpoch() const;

    std::string Vendor() const;
    std::string Model() const;

    // Операції. Викликач чекає відповіді термінала.
    AcquiringReply Execute(const std::string& method, const nlohmann::json& params, int timeoutMs);

    /// Розбір результату запиту у конверт (правило успіху й категорії, docs/architecture/ecrprivatjson.md §6.5).
    /// `method` потрібен лише для GetReceiptInfo (там responseCode - факт чека, а не результат методу).
    /// Публічний для тесту матриці в ecr_privatjson_selftest.
    static ResultEnvelope MapResult(const RequestResult& r, const std::string& method = std::string{});

    /// Звідки результат, за яким вирішується доля грошей.
    enum class FactsOrigin {
        Answer,    ///< відповідь на саму команду
        Receipt    ///< чек, дістаний фоновим з'ясуванням: останній на терміналі, можливо чужий
    };
    /// Єдина точка «конверт -> розв'язка» (ADR-0020 п. 8, 10). nullopt - відмова.
    /// Що гроші не рухались, вона доводить не завжди - див. AnswerOutcome.
    /// Публічна для тесту матриці, як MapResult.
    static std::optional<AcquiringResolution> ResolutionOf(const ResultEnvelope& env, FactsOrigin origin);

    /// Відповідь на команду, що була на дроті -> підсумок для класу операції. Публічна для тесту таблиці вердиктів.
    static AcquiringOutcome AnswerOutcome(ResultEnvelope env);

    /// Останній чек термінала, який знає компонента. Невідомий - команда рухала або могла рухати гроші, а чека не дала.
    struct LastReceipt {
        enum class State { None, Known, Unknown };
        State       state = State::None;
        std::string rrn, invoiceNumber;   ///< лише для Known
    };
    /// Вердикт за таблицями спеки стандарту §5.1.2-§5.1.3. Після обриву approved не буває: чек може бути чужий.
    /// before - чек, відомий на СТАРТІ операції, а не тепер. Чиста функція; публічна для тесту таблиць.
    static AcquiringJudgement JudgementOf(const AcquiringEvidence& evidence, const std::string& merchantCheck,
                                          const LastReceipt& before);

    AcquiringReply Purchase(const std::string& amount, const nlohmann::json& extra = {});
    AcquiringReply Refund(const std::string& amount, const std::string& rrn, const nlohmann::json& extra = {});
    /// Скасування за номером чека (протокол §5.3, docs/architecture/ecrprivatjson.md §6.8). Порожній номер -
    /// BAD_INPUT до дроту. НЕ фінансовий у сенсі IsFinancial (причина - коментар над IsFinancial у .cpp).
    AcquiringReply Withdrawal(const std::string& invoiceNumber);
    /// X-звіт (протокол §5.17 "Audit. Він же X-balance") — підсумки без вилучення.
    ResultEnvelope Audit(const std::string& merchantId = "0");
    /// Звірка / Загальний звіт (протокол §5.18 "Verify") — звірка підсумків із хостом.
    AcquiringReply Verify(const std::string& merchantId = "0");
    /// Маски (TID) мерчантів термінала: ServiceMessage/getMaskList (протокол §6.5), СЛУЖБОВА доріжка.
    /// payload = params відповіді (ключі - індекси мерчантів, плюс msgType). Доріжку тримає poller
    /// чи з'ясування долі -> CONCURRENT; фінансових наслідків не має (docs/architecture/ecrprivatjson.md §7.2).
    ResultEnvelope GetMaskList();

    // Send-арбітр (ecrprivatjson.md §6.1): мін. інтервал 0.1с між ФАКТИЧНИМИ відправленнями.
    void GateSend();   // блокує до дозволеного моменту, оновлює мітку

    /// Доля операції покоління generation; nullopt - клас її не пам'ятає. Невідома - будить recoveryJob_ і чекає її, але
    /// не довше за kInquireWaitMs від початку з'ясування в цій сесії зв'язку (Connect або обрив, що пізніше).
    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation);

    /// ИдентификаторЗапроса каси. Забирається одноразово на вході наступної фінансової операції.
    void SetRequestId(std::string id);

    /// Ключ цілі (TargetKey фасаду), під яким драйвер тримає відповідність «(ключ, індекс мерчанта) ->
    /// номер мерчанта банку» (docs/architecture/ecrprivatjson.md §6.9). Ставить Open адаптера. Відповідність НЕ скидається
    /// ні тут, ні в Connect/Disconnect: вона живе стільки, скільки драйвер.
    void SetTargetKey(std::string key);

    /// Тестові шви (у продакшені не викликаються).
    using TransportFactory = std::function<std::unique_ptr<ITransport>(const EcrConnParams&)>;
    /// Підмінити фабрику транспорту (стаб Send<0 без закриття сокета). Ставити ДО Connect.
    void SetTransportFactoryForTest(TransportFactory f);
    /// Скоротити очікування з'ясування: 120с ліміту спокою в тесті нестерпні. Від'ємне значення - не чіпати.
    /// Коротке pingTimeoutMs потрібне тесту Ping-backoff, щоб джоб гарантовано ДІЙШОВ до backoff-сну, а не стояв у
    /// чеканні відповіді.
    void SetOutcomeTimingForTest(int idleWaitMs, int syncWaitMs, int pingTimeoutMs = -1, int inquireWaitMs = -1,
                                 int receiptTimeoutMs = -1);
    /// Зафіксувати намір БЕЗ старту джоба - модель вікна «Pending без виконавця» (ecrprivatjson.md §6.6).
    /// Повертає відповідь класу: її generation - покоління наміру.
    AcquiringReply MarkPendingForTest(const std::string& method, const std::string& amount, const std::string& reason,
                                      const std::string& merchantIndex = std::string{});
    /// Шов для детермінованого тесту епохи: хук викликається в EnsureReady МІЖ
    /// отриманням Response/Busy на Ping і SetLinkState(Ready, epoch) - у вікні, де тест сам
    /// рве з'єднання, епоха встигає піти вперед, і Ready записується зі СВІДОМО застарілим
    /// знімком epoch. Викликається СИНХРОННО на потоці джоба; nullptr (дефолт) - без хука.
    void SetBeforeReadyHookForTest(std::function<void()> hook);

    /// Тестовий шов: зупинити ЛИШЕ сесію (усі pending -> Stopped), не чіпаючи драйвер.
    /// Моделює Stopped-тригер без session_.reset() під активним запитом.
    void StopSessionForTest();

    /// Поставити Connecting БЕЗ старту відновлення - модель вікна «Connecting без виконавця»
    /// (docs/architecture/ecrprivatjson.md §6.8: Connecting після таймауту Withdrawal ліг, коли джоб уже
    /// поставив Ready і вийшов). Детерміновано відтворює те, що в живому коді - гонка потоків.
    void MarkConnectingForTest();
    /// Стан джоба відновлення - доказ «виконавця немає» в тесті самозцілення.
    JobState RecoveryJobStateForTest() const;

private:
    std::unique_ptr<ITransport> MakeTransport(const EcrConnParams& p) const;
    /// Зібрати нову DeviceSession з колбеками (ставляться ДО Start()).
    std::unique_ptr<DeviceSession> MakeSession(const EcrConnParams& p);

    EcrConnParams params_{};
    TerminalExchange exchange_;                ///< раніше за сесії: останні події пише вже після них
    std::unique_ptr<DeviceSession> session_;   ///< постійна сесія (після Connect)
    std::string vendor_, model_;

    static constexpr int kOperationTimeoutMs = 120000;   ///< до 120с на фінансову операцію

    /// Poller-цикл: під час активної primary-операції полить getLastStatMsgCode на
    /// service-доріжці. Значення ніхто не читає: опитування лишається, бо дріт незмінний.
    /// Єдиний власник service-доріжки.
    void PollerLoop(std::atomic<bool>& stop);
    static constexpr int kPollIntervalMs = 500;    ///< 0.5с полінг статусу
    static constexpr int kServiceTimeoutMs = 3000;

    // IAcquiringPort
    std::string TargetKey() override;
    AcquiringOutcome Perform(AcquiringIntent& intent, AcquiringContext& ctx) override;
    /// Нічого не робить: з'ясування веде recoveryJob_, а будить його й чекає InquireOutcomeOf драйвера, не тримаючи слота.
    std::optional<AcquiringResolution> TryResolve(const AcquiringQuery& query, const AcquiringContext& ctx) override;
    void OnPending(std::uint64_t generation, const AcquiringIntent& intent) override;
    AcquiringJudgement Judge(const AcquiringEvidence& evidence) override;
    std::string UnknownOutcomeText(const AcquiringIntent& intent, const std::string& reason,
                                   const AcquiringResolution* resolution) override;

    static AcquiringIntent MakeIntent(const std::string& method, const nlohmann::json& params, int timeoutMs);

    /// NOT_CONNECTED / RECONNECTING, коли команду слати не можна; nullopt - можна.
    std::optional<ResultEnvelope> RefuseByLink() const;

    // Первинну доріжку ділять команда й recoveryJob_, і рівно один із них її займає (docs/architecture/ecrprivatjson.md
    // §6.6). Гроші: чек, про який джоб питає термінал, мусить бути чеком ТІЄЇ операції, а не новішої команди.
    /// Зайняти доріжку під команду. Попередня команда лишилась без відповіді - дочекатись бар'єра, але не довше за
    /// kOutcomeSyncWaitMs. Відмова - до дроту, доріжку не зайнято.
    std::optional<ResultEnvelope> EnterLane(const AcquiringContext& ctx);
    /// Звільнити доріжку й розбудити з'ясування, якщо є що з'ясовувати. Повторний виклик нешкідливий.
    void LeaveLane();
    class LaneLease;

    struct Sent {
        RequestResult result;
        bool          desync = false;   ///< сесія в desync одразу після відправки
    };
    /// Команда первинною доріжкою (вже зайнятою): відправка, ознака «без відповіді», останній чек і доля попередніх
    /// операцій, чий чек вона витіснила. onWire кличеться безпосередньо перед відправкою.
    Sent SendCommand(const std::string& method, const nlohmann::json& params, int timeoutMs,
                     const std::function<void()>& onWire = {});
    /// Обмін: poller, GateSend, відправка, відповідь.
    RequestResult Exchange(const std::string& method, const nlohmann::json& params, int timeoutMs,
                           const std::function<void()>& onWire);
    /// Звичайна (нефінансова) команда; слот уже зайнято.
    ResultEnvelope RunPlainCommand(const std::string& method, const nlohmann::json& params, int timeoutMs,
                                   const AcquiringContext& ctx);
    /// Після операції на термінал пішла нова команда: її чека вже не дізнатись.
    void Supersede(std::uint64_t generation);

    LastReceipt CurrentReceipt() const;
    /// Команда йде на дріт: доки її чека немає, останній чек невідомий. Саме перед відправкою, а не після відповіді:
    /// тоді виняток посередині не лишить старого чека.
    void ForgetReceipt();
    /// Відповідь на команду, що рухає гроші: відомий чек запам'ятати, після однозначної відмови повернути before.
    void RememberAnswer(const ResultEnvelope& env, const LastReceipt& before);
    void SetReceipt(LastReceipt receipt);

    /// Тіло закриття БЕЗ op_.Close: його кличуть дії Close з Connect і Disconnect, а Close із дії чекав би сам себе.
    void CloseSession();
    /// Хендшейк, Identify і постійна сесія; старої вже немає.
    bool OpenSession();

    /// Єдина точка старту фонового відновлення (ecrprivatjson.md §6.6). Ідемпотентна: джоб іде, доріжку веде команда або
    /// робити нічого - нічого не робить. Кличуть: LeaveLane, EnterLane, dispatcher-хук (up=true), InquireOutcomeOf,
    /// Connect() після старту сесії.
    void EnsureRecoveryRunning();
    /// Є відповідь, якої не дочекались, або операція, про чек якої ще варто питати.
    bool HasWork() const;
    /// Тіло фонового джоба: готовність (Ping), далі бар'єр.
    void RecoveryJob();
    /// Цикл Ping із backoff, доки термінал не відповість (Response або deviceBusy).
    bool EnsureReady();
    /// Бар'єр: стан 0, а після нього відповідь на первинний запит у тій самій епосі зв'язку. Запит - чек, і його
    /// відповідь заразом з'ясовує долі; чека термінал не дає - Ping. true - почати заново з готовності.
    bool PassBarrier();
    /// Долі операцій pending за чеком термінала.
    /// true - чек схожий на останню з операцій за всіма перевірками, тож втрачену оплату знайдено.
    bool SettleByReceipt(const std::vector<AcquiringPending>& pending, const ResultEnvelope& receipt);
    /// Чекати долі операції до deadline, доки її є кому з'ясовувати.
    void WaitFate(std::uint64_t generation, std::chrono::steady_clock::time_point deadline);
    /// Сон, перериваний Disconnect-ом: кроками по 100 мс із перевіркою closing_. Голий
    /// sleep_for(backoff) до 15 с ззовні не перервати, і Отключить під silence монополії
    /// висів би на recoveryJob_.Join() до кінця інтервалу, а Disconnect() має повертатись швидко (ecrprivatjson.md §5).
    void SleepInterruptible(int ms);

    JobEngine          recoveryJob_;      ///< окремо від класу: слота не займає, op_.Close не кличе
    std::mutex              laneMutex_;               ///< commandOnLane_, jobOnLane_, inquirySince_
    std::condition_variable laneFree_;
    bool                    commandOnLane_ = false;   ///< первинну доріжку веде команда
    bool                    jobOnLane_ = false;       ///< її веде recoveryJob_: від старту до виходу
    std::chrono::steady_clock::time_point inquirySince_{};   ///< Connect або остання втрачена операція, що пізніше
    std::atomic<bool>  closing_{ false }; ///< Disconnect у процесі: джоб і хук виходять
    TransportFactory   transportFactory_; ///< тестовий шов; nullptr -> справжні транспорти
    /// Тестовий шов епохи: кличеться в EnsureReady МІЖ Response на Ping і SetLinkState(Ready).
    /// mutable не потрібен - EnsureReady не const; захисту мютексом не потребує (ставиться ДО
    /// Connect(), як і transportFactory_, читається лише на одному потоці джоба).
    std::function<void()> beforeReadyHookForTest_;
    std::atomic<int>   outcomeIdleWaitMs_{ kOperationTimeoutMs };  ///< скільки чекати спокою
    std::atomic<int>   outcomeSyncWaitMs_{ kOutcomeSyncWaitMs };   ///< скільки чекати в синхронному виклику
    /// Таймаут Ping у EnsureReady. Дефолт = kHandshakeTimeoutMs (.cpp); поле, а не константа,
    /// лише заради тесту Ping-backoff - інакше джоб до backoff-сну не доходить (стоїть у чеканні Ping).
    std::atomic<int>   pingTimeoutMs_{ 5000 };
    std::atomic<int>   inquireWaitMs_{ kInquireWaitMs };
    std::atomic<int>   receiptTimeoutMs_{ kReceiptTimeoutMs };

    static constexpr int kOutcomeSyncWaitMs   = 8000;   ///< менше за терпіння касира в РМК
    static constexpr int kInquireWaitMs       = 6000;   ///< доти форма 1С не відповідає
    static_assert(kInquireWaitMs <= 6000, "контракт §4.1: ИтогОперацииJSON ПриватБанку - не довше 6 с");
    /// Після стану 0 авторизації термінал уже не чекає; поле - 2,4 с, один вимір (#60). Опитування стану (до 1 с), чек і
    /// паузи між командами разом мають вміститись у kInquireWaitMs: «чека не дає» мусить стати раніше, ніж 1С
    /// від'єднається після підсумку чи відмови, інакше обрив стирав би його щоразу.
    static constexpr int kReceiptTimeoutMs    = 4500;
    /// Ритм Ping-повторів навмисно дублює дефолти SessionConfig (DeviceSession.h:35-38):
    /// сесія конфіг назовні не віддає, а стукати ми маємо в такт із супервізором.
    static constexpr int kReconnectDelayMs    = 1000;
    static constexpr int kReconnectMaxDelayMs = 15000;

    static bool IsFinancial(const std::string& method);   ///< WHITELIST {Purchase, Refund}: requestId + тригер «доля невідома»; новий фінансовий метод — сюди, інакше тихо випаде; Withdrawal свідомо поза ним (див. .cpp)

    /// Один цикл getLastStatMsgCode на service-доріжці. Спільний для PollerLoop і
    /// з'ясування долі. code валідний ЛИШЕ при Response; інакше не чіпається.
    RequestStatus PollStatusOnce(int& code);

    mutable std::mutex merchantMutex_;  ///< targetKey_ + merchantNames_
    std::string        targetKey_;      ///< ключ цілі для merchantNames_ (SetTargetKey)
    /// (targetKey_, індекс мерчанта) -> номер мерчанта банку з params.merchant успішної Purchase
    /// (docs/architecture/ecrprivatjson.md §6.9). Живе стільки, скільки драйвер: не чиститься в Connect/Disconnect.
    std::map<std::pair<std::string, std::string>, std::string> merchantNames_;
    /// match | mismatch | unknown (docs/architecture/ecrprivatjson.md §6.9).
    std::string MerchantCheckOf(const AcquiringIntent& intent, const AcquiringResolution* resolution) const;
    /// Поповнити відповідність з успішної Purchase; розбіжність видаляє запис (WARN).
    void LearnMerchant(const std::string& targetKey, const std::string& merchantIndex, const std::string& merchantName);

    /// За чим судять чек після обриву. Пишуть той, хто веде доріжку, і Connect; op_ під цим м'ютексом не кликати.
    mutable std::mutex receiptMutex_;
    LastReceipt        lastReceipt_;
    /// Рядок підключення сесії. Не targetKey_: його Open міняє вже після Connect, а з'ясування стартує всередині.
    std::string        sessionTarget_;
    /// Номер останнього боргу: первинної команди, на яку не прийшло відповіді. Пізня могла б завершити наступну з тим самим
    /// method. Борг спільний для всіх рядків підключення: той самий термінал буває під різними (IP чи ім'я, швидкість COM).
    std::uint64_t      lastDebt_ = 0;   ///< під receiptMutex_
    /// Що відомо про термінал. За рядком підключення: відповідь термінала Б не доводить, що термінал А вже не надішле
    /// пізньої. Змінює лише той, хто веде доріжку.
    struct TerminalState {
        std::uint64_t passedDebt = 0;   ///< lastDebt_ на мить, коли тут пройдено бар'єр
        /// На запит чека термінал промовчав або відповів, що не вміє: більше його не питати, доки він не взяв команди, що
        /// дає НОВИЙ чек. Подключить не знімає: каса під'єднується перед кожною командою.
        bool          noReceipt = false;
        /// RRN чека з останнього бар'єра, доки після нього не пішла команда, що дає новий чек.
        std::string   barrierRrn;
        /// Останній бар'єр чека втраченої оплати не дав: чека немає, він без RRN або не схожий на неї (міг бути старіший).
        /// Звірити відповідь на нову оплату нема з чим. Знімають разом із barrierRrn.
        bool          blindBarrier = false;
    };
    std::map<std::string, TerminalState> terminals_;   ///< sessionTarget_ -> стан; під receiptMutex_
    /// Стан термінала цієї сесії. receiptMutex_ беруть і під laneMutex_, тож навпаки не можна.
    TerminalState CurrentTerminal() const;
    void ChangeTerminal(const std::function<void(TerminalState&)>& change);
    /// Після останнього боргу бар'єра на терміналі цієї сесії ще не пройдено.
    bool BarrierNeeded() const;
    /// Команда йде на дріт: відповідь винна, доки не прийшла.
    void OweAnswer();
    /// Відповідь прийшла, термінал команди не взяв або кадр не пішов. Рівно раз на OweAnswer, доки доріжку веде та сама команда.
    void ForgiveAnswer();

    /// Єдина точка зміни стану зв'язку. Пишуть три потоки: dispatcher-хук, фоновий джоб
    /// і потік 1С. epoch береться до участі ЛИШЕ для Ready: Ping зі вже мертвої епохи не має
    /// піднімати прапорець на новому сокеті.
    void SetLinkState(LinkState target, std::uint64_t epoch = 0);

    mutable std::mutex linkMutex_;
    LinkState          linkState_ = LinkState::Disconnected;   ///< під linkMutex_
    /// ПОКОЛІННЯ З'ЄДНАННЯ: ++ на КОЖНОМУ записі не-Ready, і тоді, коли стан не міняється.
    /// Не «вихід із Ready»: у гонці «Ping відповіли, сокет упав» стан уже Connecting, і без інкременту
    /// Ready ліг би на мертвий сокет (ecrprivatjson.md §5.2).
    std::uint64_t      linkEpoch_ = 0;
    mutable std::mutex sendGateMutex_;
    std::chrono::steady_clock::time_point lastSend_{};
    static constexpr int kSendGapMs = 100;     ///< 0.1с між командами (протокол)

    AcquiringOperation op_;   ///< останнім: зупиняється раніше за все, чим користується порт
};
