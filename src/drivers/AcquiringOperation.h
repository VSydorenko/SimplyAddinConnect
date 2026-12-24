#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>
#include "../platform/JobEngine.h"
#include "../platform/ResultEnvelope.h"
#include "AcquiringJudgement.h"

class AcquiringOperation;

/// Що саме відправляємо на дріт. method, amount і fields дає драйвер; решту заповнює клас.
struct AcquiringIntent {
    std::string method;
    std::string amount;
    std::string requestId;                                ///< ідентифікатор запиту каси; "" - не задано
    std::chrono::system_clock::time_point startedAt{};
    bool repeated = false;                                ///< каса цей ідентифікатор уже вживала; у JSON не виходить
    std::string targetKey;                                ///< ціль на старті операції; у JSON не виходить
    nlohmann::json fields = nlohmann::json::object();     ///< поля протоколу; у JSON - поруч зі спільними
    nlohmann::json portData = nullptr;                    ///< власні дані порту для Perform; у JSON і журнал не виходять
};

/// З'ясована доля операції. Клас її зберігає й віддає касі, але не тлумачить.
struct AcquiringResolution {
    nlohmann::json facts = nullptr;    ///< об'єкт або null
    bool           factsOk = false;
    std::string    factsCode;
    bool           terminalIdle = false;
    nlohmann::json portData = nullptr;  ///< власні дані порту для Judge; у JSON і журнал не виходять
};

/// Чим закінчилась команда. Стан за замовчуванням - «доля невідома»: забути заповнити безпечно.
struct AcquiringOutcome {
    bool                               known = false;
    bool                               refused = false;   ///< однозначна відмова: гроші не рухались; ставить лише Refused
    ResultEnvelope                     envelope;      ///< лише для відомого результату
    std::string                        reason;        ///< чому доля невідома; "" - одразу з'ясовано
    /// Факти. Доля невідома - вони вже є. Результат відомий - гроші рухались або могли рухатись: доки каса
    /// такого асинхронного результату не прочитала, гейт закритий. Однозначна відмова розв'язки не має.
    std::optional<AcquiringResolution> resolution;
    std::string                        description;   ///< текст для касира; "" - текст порту UnknownOutcomeText, а без нього загальний текст класу

    /// Відомий результат. Без розв'язки він ще НЕ доводить, що гроші не рухались: для цього є Refused.
    static AcquiringOutcome Known(ResultEnvelope env,
                                  std::optional<AcquiringResolution> resolution = std::nullopt) {
        AcquiringOutcome o;
        o.known = true;
        o.envelope = std::move(env);
        o.resolution = std::move(resolution);
        return o;
    }
    /// Однозначна відмова: термінал команди не прийняв або нічого за нею не провів.
    static AcquiringOutcome Refused(ResultEnvelope env) {
        AcquiringOutcome o = Known(std::move(env));
        o.refused = true;
        return o;
    }
    static AcquiringOutcome Unknown(std::string reason,
                                    std::optional<AcquiringResolution> resolution = std::nullopt,
                                    std::string description = {}) {
        AcquiringOutcome o;
        o.reason = std::move(reason);
        o.resolution = std::move(resolution);
        o.description = std::move(description);
        return o;
    }
};

/// Одна спроба з'ясування.
struct AcquiringQuery {
    const AcquiringIntent&    intent;
    std::uint64_t             generation;   ///< його драйвер із фоновим з'ясуванням передає в Complete
    bool                      sameTarget;   ///< поточна ціль та сама, що на старті операції
    std::chrono::milliseconds limit;        ///< скільки може тривати спроба
};

/// Стан зв'язку й відповідність мерчанта для знімка.
struct AcquiringLinkInfo {
    bool        channelConnected = false;
    std::string linkState = "disconnected";    ///< ready | connecting | disconnected
    std::string merchantCheck = "unknown";     ///< match | mismatch | unknown
};

/// За чим порт виносить вердикт. Відповідь самої команди й розв'язка після обриву - різні докази: ті самі факти
/// у відповіді доводять оплату, а в чеку після обриву можуть бути чужими.
struct AcquiringEvidence {
    enum class Source {
        Answer,     ///< відповідь на саму команду, зокрема незабраний асинхронний результат; є envelope
        Pending,    ///< доля невідома, фактів ще немає
        Resolved    ///< доля невідома, її з'ясовано; є resolution
    };
    Source                     source;
    const AcquiringIntent&     intent;
    const ResultEnvelope*      envelope = nullptr;     ///< лише для Answer
    const AcquiringResolution* resolution = nullptr;   ///< для Resolved - завжди; для Answer - якщо її дав порт
    AcquiringMarks             marks;                  ///< лише для Answer
    bool                       sameTarget = false;     ///< доведено: доказ дала та сама ціль, що на старті операції
};

/// Рядки таблиці вердиктів, однакові для всіх протоколів: ознака класу - rejected, «очікує» - pending.
/// Решта - review; далі її уточнює таблиця протоколу.
inline AcquiringJudgement AcquiringCommonJudgement(const AcquiringEvidence& evidence) {
    AcquiringJudgement judgement;
    if (evidence.marks.Any()) judgement.verdict = AcquiringVerdict::Rejected;
    else if (evidence.source == AcquiringEvidence::Source::Pending) judgement.verdict = AcquiringVerdict::Pending;
    return judgement;
}

/// Зв'язок порту чи звичайної команди з класом. Живе лише до повернення з виклику.
class AcquiringContext {
public:
    /// Кликати безпосередньо ПЕРЕД відправкою фінансової команди, у потоці Perform.
    void OnWire() { onWire_ = true; }
    bool CancelRequested() const;   ///< каса просить перервати операцію
    /// Клас закривають. Перепідключення й з'ясування припинити; живу операцію довести до кінця.
    bool StopRequested() const;

private:
    friend class AcquiringOperation;
    explicit AcquiringContext(const AcquiringOperation& owner) : owner_(owner) {}
    const AcquiringOperation& owner_;
    bool onWire_ = false;
};

/// Порт драйвера протоколу. Клас кличе його без своїх м'ютексів. Close і деструктор класу
/// з методів порту не кликати: вони чекають завершення цих самих методів.
class IAcquiringPort {
public:
    virtual ~IAcquiringPort() = default;

    /// Ключ поточної цілі. Слот зайнято, тож зміна цілі в Close(exclusive) сюди не вклиниться.
    virtual std::string TargetKey() = 0;
    /// Провести команду. Може доповнити intent.fields (номер операції) до OnWire.
    virtual AcquiringOutcome Perform(AcquiringIntent& intent, AcquiringContext& ctx) = 0;
    /// Одна спроба з'ясувати долю; nullopt - ще невідомо (зокрема коли неуспіх ще не остаточний).
    virtual std::optional<AcquiringResolution> TryResolve(const AcquiringQuery& query,
                                                          const AcquiringContext& ctx) = 0;
    /// Доля щойно стала невідомою, знімок «очікує» вже записано. Рівно раз на таке завершення, у потоці
    /// операції, слот ще зайнято. Тут драйвер із фоновим з'ясуванням запускає свою роботу; Complete
    /// можна кликати одразу, з будь-якого потоку: факти, що встигли, підуть касі вже в цій відповіді.
    virtual void OnPending(std::uint64_t generation, const AcquiringIntent& intent) {
        (void)generation; (void)intent;
    }
    /// Відповідь команди готова, конверт і вердикт остаточні. Рівно раз на команду, що дійшла до Perform, у потоці
    /// операції; на гейті не кличеться. Слот ще зайнято, а каса результату ще не має: State асинхронної
    /// операції - Running або Interrupting. Тут драйвер шле подію; «віддано касі» вона не означає.
    /// Знімок звідси читати лише через PeekOutcome: Inquire позначив би факти відданими.
    virtual void OnAnswerReady(const AcquiringIntent& intent, const AcquiringReply& reply) {
        (void)intent; (void)reply;
    }
    /// Вердикт операції. Мережею не ходити, стану не змінювати. Кличеться раз на кожен доказ, з будь-якого потоку,
    /// зокрема ПАРАЛЕЛЬНО з Perform. Типової реалізації немає: драйвер, що забув про вердикт, не збереться.
    virtual AcquiringJudgement Judge(const AcquiringEvidence& evidence) = 0;
    /// Дані знімка. Мережею не ходити. Може йти ПАРАЛЕЛЬНО з Perform і з дією Close(exclusive):
    /// Inquire і PeekOutcome слота не чекають.
    /// resolution == nullptr - доля ще не з'ясована.
    virtual AcquiringLinkInfo Describe(const AcquiringIntent& intent, const AcquiringResolution* resolution) = 0;
    /// Текст гейта для касира про ПОПЕРЕДНЮ операцію; resolution == nullptr - ще невідомо.
    virtual std::string GateText(const AcquiringIntent& intent, const AcquiringResolution* resolution) = 0;
    /// Текст конверта 17; "" - загальний текст класу. Порожній reason - долю з'ясовано одразу або результату
    /// каса не прочитала. AcquiringOutcome::description і GateText мають перевагу. Може йти паралельно з Perform.
    virtual std::string UnknownOutcomeText(const AcquiringIntent& intent, const std::string& reason,
                                           const AcquiringResolution* resolution) {
        (void)intent; (void)reason; (void)resolution;
        return {};
    }
};

/// Скільки триває одна спроба з'ясування.
struct AcquiringLimits {
    std::chrono::milliseconds gate{ 8000 };      ///< на гейті нової команди, разом із відкриттям зв'язку
    std::chrono::milliseconds inquire{ 3000 };   ///< в Inquire, на запити; відкриття зв'язку драйвер додає сам
};

/// Життєвий цикл фінансової операції, спільний для драйверів еквайрингу: один зайнятий слот,
/// одноразовий ідентифікатор запиту, гейт нової команди, покоління, знімок долі, скасування й
/// асинхронне виконання (ADR-0020, docs/specs/2026-12-18-ssi-json-acquiring-design.md §5.3.10).
///
/// Порт мусить пережити об'єкт. Фонову роботу, запущену з OnPending, драйвер зупиняє сам і до знищення
/// об'єкта: інакше її Complete прийшов би в уже знищений клас. Викликачів може бути кілька потоків.
class AcquiringOperation {
public:
    explicit AcquiringOperation(IAcquiringPort& port, AcquiringLimits limits = {});
    ~AcquiringOperation();   ///< як Close
    AcquiringOperation(const AcquiringOperation&) = delete;
    AcquiringOperation& operator=(const AcquiringOperation&) = delete;

    /// Ідентифікатор запиту для наступної фінансової команди. repeated - каса його вже вживала: гейт таку команду
    /// перевіряє, як і всі, а далі клас відмовляє, і на дріт вона не йде. Діє один раз, разом з ідентифікатором.
    void SetRequestId(std::string id, bool repeated);

    /// Фінансова команда, синхронно.
    AcquiringReply Run(AcquiringIntent intent);
    /// Фінансова команда в робочому потоці. false - слот зайнятий або потік не стартував;
    /// ідентифікатор запиту спожито в обох випадках. Стирає попередній результат; непрочитані факти лишаються у знімку.
    bool Start(AcquiringIntent intent);
    /// Текст гейта про попередню операцію; resolution == nullptr - ще невідомо.
    using GateTextFn = std::function<std::string(const AcquiringIntent&, const AcquiringResolution*)>;
    /// Дія звичайної команди. Довга дія питає ctx.StopRequested(): Close чекає її завершення.
    using PlainFn = std::function<ResultEnvelope(const AcquiringContext& ctx)>;
    /// Звичайна команда: займає слот, знімка не пише. Із gateText - команда з гейтом, як фінансова: доки доля
    /// невідома чи не віддана касі, відповідь - 17 зі знімком і цим текстом, а command не кличеться.
    /// За command порт не судить: вердикт є лише в CONCURRENT (rejected) і в команди, яку зупинив гейт.
    AcquiringReply RunPlain(const PlainFn& command, const GateTextFn& gateText = {});

    /// Просить перервати активну фінансову операцію. Без неї - нічого не робить.
    void Cancel();

    /// Слот зайнятий просто зараз - для питання «чи є що закривати». Допуску команди за ним не вирішувати:
    /// відповідь застаріває одразу, а перевірку й зайняття одним кроком роблять Run, Start і RunPlain.
    bool Busy() const;

    /// Стан і результат останньої АСИНХРОННОЇ операції; синхронні команди їх не чіпають.
    JobState State() const;
    /// Прочитаний тут результат вважається відданим касі: кликати, лише щоб віддати його їй.
    bool TryGetResult(AcquiringReply& out) const;

    /// Знімок долі або факти незабраного результату. Слот вільний і доля невідома - ще й одна спроба з'ясування.
    AcquiringReply Inquire();
    /// Те саме, але лише про операцію покоління generation; завершену через Abandon читають і тоді, коли знімок уже
    /// замінено. nullopt - знімок уже не її: нічого не змінено, чужого незабраного результату не перенесено й відданим
    /// не позначено, тож наступну команду зупинить гейт.
    std::optional<AcquiringReply> InquireOf(std::uint64_t generation);

    /// Знімок тієї самої форми, що payload.outcome, лише для читання: нічого не з'ясовує, слота не бере,
    /// незабраного результату не переносить і «віддано касі» не ставить. З будь-якого потоку.
    nlohmann::json PeekOutcome() const;

    /// Факти з фонового з'ясування. false - відкинуто: інше покоління або доля вже відома.
    /// sameTarget - драйвер певен, що факти дала ціль операції: слота фонова робота не тримає, тож клас сам цього
    /// не знає.
    bool Complete(std::uint64_t generation, AcquiringResolution resolution, bool sameTarget = false);

    /// Дочекатись активної операції, перервавши її перепідключення чи з'ясування. Потім виконати
    /// exclusive, ще тримаючи слот: там драйвер закриває сесію або міняє ціль, і жодна команда
    /// між цими кроками не вклиниться. Далі клас знову приймає команди. З самої exclusive кликати
    /// Close не можна: він чекав би слота, який тримає сам.
    void Close(const std::function<void()>& exclusive = {});

    /// Ціль міняють, і долі «очікує» вже не з'ясувати: resolution стає її розв'язкою, одразу відданою, тож гейт за нею
    /// не тримає. Покоління те саме: підсумок операції каса далі читає за ним. Решти не чіпає: з'ясоване, але не
    /// віддане, і незабраний асинхронний результат каса ще мусить побачити.
    /// Кликати ЛИШЕ з дії Close(exclusive): без слота цю долю могли б саме з'ясовувати.
    void Abandon(AcquiringResolution resolution);

private:
    friend class AcquiringContext;
    class SlotLease;

    enum class Fate { None, Pending, Resolved };
    struct Snapshot {
        Fate                fate = Fate::None;
        std::uint64_t       generation = 0;
        std::string         reason;
        AcquiringIntent     intent;
        AcquiringResolution resolution;   ///< поза Resolved - порожня
        /// Винесено раз, разом із fate. Пізніше порт судив би вже за іншою пам'яттю про попередні операції.
        AcquiringJudgement  judgement;
        const AcquiringResolution* Known() const { return fate == Fate::Resolved ? &resolution : nullptr; }
    };
    /// Відповідь разом із поколінням розв'язки, яку вона несе касі (0 - не несе).
    struct Reply {
        AcquiringReply          envelope;
        std::uint64_t           delivers = 0;
        std::optional<Snapshot> facts;   ///< відомий результат із розв'язкою; покоління ще не має
    };

    bool AcquireSlot();
    /// Вхід фінансової команди: забрати ідентифікатор, зайняти слот, скинути скасування.
    bool EnterFinancial(AcquiringIntent& intent);

    /// Єдина перевірка гейта. Порожньо - команда проходить; інакше відповідь замість неї.
    std::optional<Reply> HoldAtGate(const std::string& currentTarget, const GateTextFn& gateText);
    Reply Execute(AcquiringIntent& intent);
    /// Команда після гейта: Perform і остаточна відповідь за його підсумком.
    Reply Conduct(AcquiringIntent& intent);
    /// Відмова на повтор ідентифікатора: гейт пройдено, до порту команда не дійшла.
    Reply RefuseRepeat(const AcquiringIntent& intent);
    /// Вердикт порту; його виняток - review.
    AcquiringJudgement SafeJudge(const AcquiringEvidence& evidence);
    /// Відповідь команди, що до Perform не дійшла або скінчилась у ньому до відправки.
    AcquiringReply Untouched(const AcquiringIntent& intent, ResultEnvelope envelope);
    void NotifyAnswerReady(const AcquiringIntent& intent, const AcquiringReply& reply);
    void NotifyPending(std::uint64_t generation, const AcquiringIntent& intent);
    void ResolveOnce(const std::string& currentTarget, std::chrono::milliseconds limit);
    /// Спроба з'ясування для Inquire: лише коли доля невідома й слот вільний.
    void ResolveIfFree();
    /// delivered - фактів каса не чекає: гейт за цією операцією не тримає.
    bool ApplyResolution(std::uint64_t generation, AcquiringResolution resolution, bool sameTarget, bool delivered = false);
    /// Факти асинхронного результату, якого каса не прочитала, стають знімком «з'ясовано, не віддано».
    /// Кликати перед кожним питанням до знімка й перед стиранням asyncReply_.
    void PromoteUnread();
    Snapshot CopySnapshot() const;
    nlohmann::json OutcomeJson(const Snapshot& s) const;
    Reply DescribeOutcome(const Snapshot& s);
    std::string UnknownText(const Snapshot& s);
    std::string SafeGateText(const Snapshot& s, const GateTextFn& gateText);
    void MarkDelivered(std::uint64_t generation) const;

    IAcquiringPort&       port_;
    const AcquiringLimits limits_;

    mutable std::mutex      m_;          ///< усе нижче до job_; порт під ним не кличемо
    std::condition_variable slotFree_;
    bool                    busy_ = false;        ///< слот зайнято
    bool                    financial_ = false;   ///< слот тримає фінансова команда
    std::atomic<int>        stopping_{ 0 };       ///< скільки Close чекають або виконують exclusive
    std::atomic<bool>       cancel_{ false };
    std::string             pendingRequestId_;
    bool                    pendingRepeated_ = false;
    Snapshot                snapshot_;
    /// Чи дістала каса розв'язку snapshot_. Доки ні, гейт закритий: інакше фонове Complete
    /// зняло б його мовчки, і каса провела б другу оплату, не дізнавшись про першу.
    mutable bool            delivered_ = false;
    /// Завершені через Abandon. Знімок замінить операція іншої цілі, а підсумок мусить і далі слати на попередній термінал.
    /// Скільки операцій пам'ятає фасад; старішої може бракувати лише через асинхронні, і вона дістане загальний текст.
    static constexpr std::size_t kAbandonedKept = 2;
    std::vector<Snapshot>   abandoned_;
    JobState                asyncState_ = JobState::Idle;
    /// Його facts є, лише доки результат не прочитано й не перенесено у знімок.
    mutable Reply           asyncReply_;

    /// Лише робочий потік: стан і результат - вище, бо їх треба міняти разом зі слотом.
    /// Доступ - лише для власника слота.
    std::unique_ptr<JobEngine> job_;
};
