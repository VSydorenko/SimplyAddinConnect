#pragma once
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
#include <nlohmann/json.hpp>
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
/// Життєвий цикл фінансової операції (слот, ідентифікатор, гейт, знімок долі, скасування, асинхронне
/// виконання) веде AcquiringOperation (ADR-0020); драйвер - її порт із фоновим з'ясуванням.
class EcrPrivatJsonDriver : private IAcquiringPort {
public:
    // Конструктор/деструктор — поза класом (у .cpp): unique_ptr<DeviceSession> над
    // forward-оголошеним типом вимагає повного типу при інстанціюванні спецчленів;
    // out-of-line визначення тримає цю вимогу в TU драйвера (не протікає у фасад).
    EcrPrivatJsonDriver();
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

    /// «Термінал підтвердив готовність» - саме це бачить 1С у Подключен (ecrprivatjson.md §5.2).
    /// Внутрішній IsConnected() лишається «сокет відкритий».
    bool IsReady() const;

    /// Покоління з'єднання (ecrprivatjson.md §5.2). Публічний ЛИШЕ заради детермінованого тесту
    /// епохи (SetBeforeReadyHookForTest): тест чекає ЗМІНИ епохи замість непрямого проксі IsConnected().
    std::uint64_t LinkEpoch() const;

    std::string Vendor() const;
    std::string Model() const;

    // Синхронні операції (start+wait). Повертають ResultEnvelope (ok/code/description/payload).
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
    /// Єдина точка «конверт -> розв'язка» (ADR-0020 п. 8, 10). nullopt - відмова: каса може її не прочитати,
    /// гейт вона не тримає. Що гроші не рухались, вона доводить не завжди - див. AnswerOutcome. Решта відповідей, зокрема нерозібрана й суперечлива, гейт тримає.
    /// factsOk:true - результат можна зарахувати за таблицею 1С; для Answer це ще й збіг суми з intentAmount.
    /// Публічна для тесту матриці, як MapResult.
    static std::optional<AcquiringResolution> ResolutionOf(const ResultEnvelope& env, FactsOrigin origin,
                                                           const std::string& intentAmount, bool terminalIdle);

    /// Відповідь на команду, що була на дроті -> підсумок для класу операції. Публічна для тесту таблиці вердиктів.
    static AcquiringOutcome AnswerOutcome(ResultEnvelope env, const std::string& intentAmount);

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

    /// Увімкнути/вимкнути wire-трасування (діє з наступного Connect).
    void SetTrace(bool on) { traceEnabled_.store(on); }

    /// Опційний обробник подій термінала (state/status/result) → у 1С через ExternalEvent.
    /// Викликається з poller/worker-потоку; nullptr → події не емітяться (за замовчуванням).
    using EventHandler = std::function<void(const std::string& event, const std::string& dataJson)>;
    void SetEventHandler(EventHandler h);

    AcquiringReply Purchase(const std::string& amount, const nlohmann::json& extra = {});
    AcquiringReply Refund(const std::string& amount, const std::string& rrn, const nlohmann::json& extra = {});
    /// Скасування за номером чека (протокол §5.3, docs/architecture/ecrprivatjson.md §6.8). Порожній номер -
    /// BAD_INPUT до дроту. НЕ фінансовий у сенсі IsFinancial (причина - коментар над IsFinancial у .cpp).
    AcquiringReply Withdrawal(const std::string& invoiceNumber);
    ResultEnvelope CheckConnection();
    ResultEnvelope GetReceiptInfo(const std::string& invoiceNumber);
    /// X-звіт (протокол §5.17 "Audit. Він же X-balance") — підсумки без вилучення.
    ResultEnvelope Audit(const std::string& merchantId = "0");
    /// Звірка / Загальний звіт (протокол §5.18 "Verify") — звірка підсумків із хостом.
    AcquiringReply Verify(const std::string& merchantId = "0");
    /// Маски (TID) мерчантів термінала: ServiceMessage/getMaskList (протокол §6.5), СЛУЖБОВА доріжка.
    /// payload = params відповіді (ключі - індекси мерчантів, плюс msgType). Доріжку тримає poller
    /// чи з'ясування долі -> CONCURRENT; фінансових наслідків не має (docs/architecture/ecrprivatjson.md §7.2).
    ResultEnvelope GetMaskList();

    /// Останній прочитаний getLastStatMsgCode (-1, якщо ще не було).
    int LastStatus() const;

    /// Запит на скасування активної фінансової операції: poller надішле interrupt на service-доріжці.
    void RequestInterrupt();

    // Асинхронний API (неблокуючий; результат — TryGetOperationResult). Лише фінансові методи.
    /// false - зв'язку немає, слот зайнятий або метод не фінансовий; ідентифікатор запиту гине разом із відмовою.
    bool StartOperation(const std::string& method, const nlohmann::json& params, int timeoutMs);
    bool StartPurchase(const std::string& amount, const nlohmann::json& extra = {});
    bool StartRefund(const std::string& amount, const std::string& rrn, const nlohmann::json& extra = {});
    /// Стан і результат останньої асинхронної операції. Прочитаний або заміщений новою оплатою результат
    /// не повертається (Idle і false): інакше каса прочитала б старий ok:true як відповідь на нову команду.
    JobState OperationState() const;
    bool TryGetOperationResult(AcquiringReply& out) const;
    void CancelOperation();   ///< те саме, що RequestInterrupt

    // Send-арбітр (ecrprivatjson.md §6.1): мін. інтервал 0.1с між ФАКТИЧНИМИ відправленнями.
    void GateSend();   // блокує до дозволеного моменту, оновлює мітку

    /// Знімок долі останньої операції для 1С. Сам мережею не ходить, працює в будь-якому стані;
    /// самозцілення може розбудити recoveryJob_. Віддані тут факти відкривають гейт нової оплати.
    AcquiringReply InquireLastOutcome();
    /// Те саме, але лише про операцію покоління generation; nullopt - знімок уже не її, нічого не змінено.
    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation);

    /// ИдентификаторЗапроса каси, що пройде у знімок прозорим рядком. Забирається
    /// одноразово на вході наступної фінансової операції.
    void SetRequestId(std::string id, bool repeated);

    /// Ключ цілі (TargetKey фасаду), під яким драйвер тримає відповідність «(ключ, індекс мерчанта) ->
    /// номер мерчанта банку» (docs/architecture/ecrprivatjson.md §6.9). Ставить Open адаптера. Відповідність НЕ скидається
    /// ні тут, ні в Connect/Disconnect: вона живе стільки, скільки драйвер.
    void SetTargetKey(std::string key);

    /// Тестові шви (у продакшені не викликаються).
    using TransportFactory = std::function<std::unique_ptr<ITransport>(const EcrConnParams&)>;
    /// Підмінити фабрику транспорту (стаб Send<0 без закриття сокета). Ставити ДО Connect.
    void SetTransportFactoryForTest(TransportFactory f);
    /// Скоротити очікування з'ясування: 120с ліміту спокою в тесті нестерпні.
    /// pingTimeoutMs < 0 - не чіпати (дефолт kHandshakeTimeoutMs); коротке значення потрібне
    /// тесту Ping-backoff, щоб джоб гарантовано ДІЙШОВ до backoff-сну, а не стояв у чеканні відповіді.
    void SetOutcomeTimingForTest(int idleWaitMs, int syncWaitMs, int pingTimeoutMs = -1);
    /// Зафіксувати намір БЕЗ старту джоба - модель вікна «Pending без виконавця» (ecrprivatjson.md §6.6).
    /// Іде через клас, тож під закритим гейтом нічого не фіксує.
    void MarkPendingForTest(const std::string& method, const std::string& amount, const std::string& reason,
                            const std::string& merchantIndex = std::string{});
    /// Шов для детермінованого тесту епохи: хук викликається в EnsureReady МІЖ
    /// отриманням Response/Busy на Ping і SetLinkState(Ready, "", epoch) - у вікні, де тест сам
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
    std::unique_ptr<DeviceSession> session_;   ///< постійна сесія (після Connect)
    std::string vendor_, model_;

    static constexpr int kOperationTimeoutMs = 120000;   ///< до 120с на фінансову операцію

    /// Poller-цикл: під час активної primary-операції полить getLastStatMsgCode на
    /// service-доріжці й оновлює lastStatus_. Єдиний власник service-доріжки. Скасування каси
    /// (лише фінансової операції) - один interrupt на операцію.
    void PollerLoop(std::atomic<bool>& stop, const AcquiringContext& ctx);
    std::atomic<int> lastStatus_{ -1 };
    static constexpr int kPollIntervalMs = 500;    ///< 0.5с полінг статусу
    static constexpr int kServiceTimeoutMs = 3000;

    // IAcquiringPort
    std::string TargetKey() override;
    AcquiringOutcome Perform(AcquiringIntent& intent, AcquiringContext& ctx) override;
    /// Лише будить фонове з'ясування: гейт відповідає одразу, а не тримає касу до ліміту класу.
    std::optional<AcquiringResolution> TryResolve(const AcquiringQuery& query, const AcquiringContext& ctx) override;
    void OnPending(std::uint64_t generation, const AcquiringIntent& intent) override;
    void OnAnswerReady(const AcquiringIntent& intent, const AcquiringReply& reply) override;
    AcquiringJudgement Judge(const AcquiringEvidence& evidence) override;
    AcquiringLinkInfo Describe(const AcquiringIntent& intent, const AcquiringResolution* resolution) override;
    std::string GateText(const AcquiringIntent& intent, const AcquiringResolution* resolution) override;
    std::string UnknownOutcomeText(const AcquiringIntent& intent, const std::string& reason,
                                   const AcquiringResolution* resolution) override;

    static AcquiringIntent MakeIntent(const std::string& method, const nlohmann::json& params, int timeoutMs);

    /// NOT_CONNECTED / RECONNECTING, коли команду слати не можна; nullopt - можна.
    std::optional<ResultEnvelope> RefuseByLink();
    /// Спільний хід команди primary-доріжкою: подія state, poller, GateSend, відправка, відповідь.
    /// onWire кличеться безпосередньо перед відправкою.
    RequestResult Exchange(const std::string& method, const nlohmann::json& params, int timeoutMs,
                           const AcquiringContext& ctx, const std::function<void()>& onWire = {});
    /// Звичайна (нефінансова) команда; слот уже зайнято.
    ResultEnvelope RunPlainCommand(const std::string& method, const nlohmann::json& params, int timeoutMs,
                                   const AcquiringContext& ctx);
    void EmitResult(const ResultEnvelope& env);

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

    /// Вузький запит чека для з'ясування долі операції: БЕЗ EmitEvent, без дотику до
    /// lastStatus_ і без слота. Публічний GetReceiptInfo (ПолучитьЧек) лишається як є.
    ResultEnvelope RequestReceiptFacts(const std::string& invoiceNumber);

    /// Єдина точка старту фонового відновлення (ecrprivatjson.md §6.6). Ідемпотентна: якщо джоб іде -
    /// нічого не робить. Кличуть: OnPending, dispatcher-хук (up=true), гейт нової оплати (TryResolve),
    /// InquireLastOutcome, команда під RECONNECTING, Connect() після старту сесії.
    void EnsureRecoveryRunning();
    /// Тіло фонового джоба: крок 0 - готовність (Ping), крок 1 - з'ясування долі.
    /// БЕЗ параметра покоління: намір з'ясовується той, що існує НА МОМЕНТ ГОТОВНОСТІ, а не
    /// на момент старту джоба (джоб міг стартувати з хука up=true ще до OnPending) - див.
    /// коментар у .cpp.
    ResultEnvelope RecoveryJob();
    /// Крок 0: цикл Ping із backoff, доки термінал не відповість (Response або deviceBusy).
    bool EnsureReady();
    /// Крок 1: полінг статусу до спокою -> MarkSynchronized -> RequestReceiptFacts -> Complete.
    ResultEnvelope CaptureOutcome(std::uint64_t generation);
    /// Bounded очікування знімка в синхронному виклику (ecrprivatjson.md §6.7).
    void WaitOutcomeBounded(std::uint64_t generation);
    /// Сон, перериваний Disconnect-ом: кроками по 100 мс із перевіркою closing_. Голий
    /// sleep_for(backoff) до 15 с ззовні не перервати, і Отключить під silence монополії
    /// висів би на recoveryJob_.Join() до кінця інтервалу, а Disconnect() має повертатись швидко (ecrprivatjson.md §5).
    void SleepInterruptible(int ms);

    JobEngine          recoveryJob_;      ///< окремо від класу: слота не займає, op_.Close не кличе
    /// Покоління, яке з'ясовує recoveryJob_; 0 - нічого. Пише OnPending; обнуляє джоб після Complete, і лише
    /// якщо воно ще те саме. TryResolve його не пише: на щойно з'ясованому це дало б зайвий GetReceiptInfo.
    std::atomic<std::uint64_t> resolving_{ 0 };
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

    static constexpr int kOutcomeSyncWaitMs   = 8000;   ///< менше за терпіння касира в РМК
    /// Ритм Ping-повторів навмисно дублює дефолти SessionConfig (DeviceSession.h:35-38):
    /// сесія конфіг назовні не віддає, а стукати ми маємо в такт із супервізором.
    static constexpr int kReconnectDelayMs    = 1000;
    static constexpr int kReconnectMaxDelayMs = 15000;

    static bool IsFinancial(const std::string& method);   ///< WHITELIST {Purchase, Refund}: гейт нової оплати + requestId + тригер «доля невідома»; новий фінансовий метод — сюди, інакше тихо випаде; Withdrawal свідомо поза ним (див. .cpp)

    /// Назва поточного стану зв'язку ("disconnected"|"connecting"|"ready") для поля linkState
    /// у знімку (ecrprivatjson.md §6.7). Бере linkMutex_, тому кличеться ЛИШЕ ПОЗА merchantMutex_:
    /// вкладення цих двох локів у драйвері немає ніде, і заводити його заради одного поля не можна.
    const char* LinkStateNameNow() const;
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
    /// Поповнити відповідність з успішної Purchase/StartPurchase; розбіжність видаляє запис (WARN).
    void LearnMerchant(const std::string& targetKey, const std::string& merchantIndex, const std::string& merchantName);

    /// За чим судять чек після обриву. Пишуть потік операції, з'ясування й Connect; op_ під цим м'ютексом не кликати.
    mutable std::mutex receiptMutex_;
    LastReceipt        lastReceipt_;
    std::uint64_t      receiptWrites_ = 0;   ///< запис чека з'ясуванням дійсний, лише доки команда його не випередила
    /// Рядок підключення сесії. Не targetKey_: його Open міняє вже після Connect, а з'ясування стартує всередині.
    std::string        sessionTarget_;
    std::string        resolvingTarget_;     ///< sessionTarget_ на старті операції, яку з'ясовує resolving_

    /// Єдина точка зміни стану зв'язку. Пишуть три потоки: dispatcher-хук, фоновий джоб
    /// і потік 1С. reason - для події; epoch береться до участі ЛИШЕ для Ready: Ping зі
    /// вже мертвої епохи не має піднімати прапорець на новому сокеті.
    void SetLinkState(LinkState target, const char* reason, std::uint64_t epoch = 0);

    mutable std::mutex linkMutex_;
    LinkState          linkState_ = LinkState::Disconnected;   ///< під linkMutex_
    /// ПОКОЛІННЯ З'ЄДНАННЯ: ++ на КОЖНОМУ записі не-Ready, ДО перевірки «той самий стан».
    /// Не «вихід із Ready»: в гонці «Ping відповіли, сокет упав» хук вийшов би без інкременту,
    /// а Ready ліг би на мертвий сокет (ecrprivatjson.md §5.2).
    std::uint64_t      linkEpoch_ = 0;
    /// Серіалізує ЕМІСІЮ подій "connection" (ecrprivatjson.md §6.1): порядок подій = порядок переходів,
    /// остання отримана подія відповідає поточному стану. Береться ЗОВНІ linkMutex_, на весь
    /// SetLinkState - інакше джоб (пише Ready, витісняється) і хук (пише Connecting, емітить
    /// одразу) можуть емітити "ready" ПІСЛЯ "connecting", хоча стан УЖЕ Connecting - 1С бачила б
    /// ready останнім при фактичному Connecting. Порядок узяття - ЗАВЖДИ linkEmitMutex_ →
    /// linkMutex_ і linkEmitMutex_ → eventMutex_ (усередині EmitEvent), НІКОЛИ навпаки: жоден
    /// обробник події не кличе SetLinkState, тож дедлоку це не додає. Свідомий, задокументований
    /// ВИНЯТОК із правила «під linkMutex_ жодного EmitEvent» - сам EmitEvent лишається ПОЗА
    /// linkMutex_ (коротким лишається лише внутрішній лок), просто тепер ще й ПІД linkEmitMutex_.
    /// Наступний читач: не «полагодь» це назад, прибравши linkEmitMutex_ - саме він і є фіксом.
    std::mutex linkEmitMutex_;
    /// Wire-трасування: якщо true — MakeSession чіпляє SetWireTraceHandler (діє з наступного Connect).
    std::atomic<bool> traceEnabled_{ false };

    /// Події термінала → 1С (опційно). EmitEvent будує JSON і кличе eventHandler_ (якщо є).
    void EmitEvent(const std::string& event, const nlohmann::json& data);
    static std::string StatusText(int code);   ///< getLastStatMsgCode → людський текст (укр)
    EventHandler eventHandler_;
    std::mutex eventMutex_;                     ///< захист eventHandler_ (set із 1С vs виклик з poller)

    mutable std::mutex sendGateMutex_;
    std::chrono::steady_clock::time_point lastSend_{};
    static constexpr int kSendGapMs = 100;     ///< 0.1с між командами (протокол)

    // Видимість завершеного асинхронного результату. Клас його не стирає, а старий ok:true після нової оплати
    // каса прочитала б як її успіх. Приховування результату в класі «прочитаним» НЕ робить: гейт про
    // незабраний лишається.
    static bool IsLive(JobState s) { return s == JobState::Running || s == JobState::Interrupting; }
    /// Після синхронної команди. Під живою асинхронною операцією слот відбиває команду саме з CONCURRENT, тож
    /// окремо її стану не питаємо: між питанням і зайняттям слота вона могла б завершитись.
    void HideAsyncResultAfter(const std::string& code, bool financial);
    mutable std::atomic<bool> asyncRead_{ false };   ///< каса результат прочитала
    std::atomic<bool>         asyncHidden_{ false };

    AcquiringOperation op_;   ///< останнім: зупиняється раніше за все, чим користується порт
};
