#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>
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
    /// Факти. Доля невідома - вони вже є. Результат відомий - гроші рухались або могли рухатись: розв'язка тут лише
    /// доказ для вердикту. Однозначна відмова розв'язки не має.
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

/// Операція, чия доля ще невідома.
struct AcquiringPending {
    std::uint64_t   generation = 0;
    std::string     reason;
    AcquiringIntent intent;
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
        Answer,     ///< відповідь на саму команду; є envelope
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
    /// Вердикт операції. Мережею не ходити, стану не змінювати. Кличеться раз на кожен доказ, з будь-якого потоку,
    /// зокрема ПАРАЛЕЛЬНО з Perform. Типової реалізації немає: драйвер, що забув про вердикт, не збереться.
    virtual AcquiringJudgement Judge(const AcquiringEvidence& evidence) = 0;
    /// Дані знімка. Мережею не ходити. Може йти ПАРАЛЕЛЬНО з Perform і з дією Close(exclusive):
    /// InquireOf і PeekOutcome слота не чекають.
    /// resolution == nullptr - доля ще не з'ясована.
    virtual AcquiringLinkInfo Describe(const AcquiringIntent& intent, const AcquiringResolution* resolution) = 0;
    /// Текст конверта 17; "" - загальний текст класу. Порожній reason - долю з'ясовано одразу.
    /// AcquiringOutcome::description має перевагу. Може йти паралельно з Perform.
    virtual std::string UnknownOutcomeText(const AcquiringIntent& intent, const std::string& reason,
                                           const AcquiringResolution* resolution) {
        (void)intent; (void)reason; (void)resolution;
        return {};
    }
};

/// Скільки триває одна спроба з'ясування.
struct AcquiringLimits {
    std::chrono::milliseconds inquire{ 3000 };   ///< в InquireOf, на всю спробу разом із відкриттям зв'язку
};

/// Життєвий цикл фінансової операції, спільний для драйверів еквайрингу: один зайнятий слот,
/// одноразовий ідентифікатор запиту, покоління й перелік операцій з невідомою долею (ADR-0020). Попередня операція
/// нової команди НЕ зупиняє: клас з'ясовує долі, а чи продавати далі, вирішує 1С.
///
/// Порт мусить пережити об'єкт. Фонову роботу, запущену з OnPending, драйвер зупиняє сам і до знищення
/// об'єкта: інакше її Complete прийшов би в уже знищений клас. Викликачів може бути кілька потоків.
class AcquiringOperation {
public:
    explicit AcquiringOperation(IAcquiringPort& port, AcquiringLimits limits = {});
    ~AcquiringOperation();   ///< як Close
    AcquiringOperation(const AcquiringOperation&) = delete;
    AcquiringOperation& operator=(const AcquiringOperation&) = delete;

    /// Ідентифікатор запиту для наступної фінансової команди. repeated - каса його вже вживала: клас відмовляє, і на
    /// дріт команда не йде. Діє один раз, разом з ідентифікатором.
    void SetRequestId(std::string id, bool repeated);

    /// Фінансова команда.
    AcquiringReply Run(AcquiringIntent intent);
    /// Дія звичайної команди. Довга дія питає ctx.StopRequested(): Close чекає її завершення.
    using PlainFn = std::function<ResultEnvelope(const AcquiringContext& ctx)>;
    /// Звичайна команда: займає слот, у перелік операцій не пише. За command порт не судить: вердикт є лише в
    /// CONCURRENT (rejected).
    AcquiringReply RunPlain(const PlainFn& command);

    /// Слот зайнятий просто зараз - для питання «чи є що закривати». Допуску команди за ним не вирішувати:
    /// відповідь застаріває одразу, а перевірку й зайняття одним кроком роблять Run і RunPlain.
    bool Busy() const;

    /// Стільки операцій з невідомою долею клас пам'ятає. Нова витісняє найстаршу, чию долю вже з'ясовано, а коли таких
    /// немає - найстаршу.
    static constexpr std::size_t kRemembered = 20;

    /// Доля операції покоління generation, хоч би скільки команд пройшло після неї. Слот вільний і доля невідома - ще й
    /// одна спроба з'ясувати саме її; слот зайнято - теперішній стан без чекання. nullopt - такої операції клас не
    /// пам'ятає: витіснено або не було.
    std::optional<AcquiringReply> InquireOf(std::uint64_t generation);

    /// Копії операцій з невідомою долею, за зростанням покоління. З будь-якого потоку; слота не чекає.
    std::vector<AcquiringPending> PendingOperations() const;

    /// Знімок ОСТАННЬОЇ операції тієї самої форми, що payload.outcome, лише для читання: нічого не з'ясовує, слота не
    /// бере. З будь-якого потоку. Про названу операцію питати InquireOf.
    nlohmann::json PeekOutcome() const;

    /// Факти з фонового з'ясування про будь-яку з операцій, що їх клас пам'ятає. false - відкинуто: операції немає або її
    /// доля вже відома. Із двох одночасних завершень діє перше.
    /// sameTarget - драйвер певен, що факти дала ціль операції: слота фонова робота не тримає, тож клас сам цього
    /// не знає.
    bool Complete(std::uint64_t generation, AcquiringResolution resolution, bool sameTarget = false);

    /// Дочекатись активної операції, перервавши її перепідключення чи з'ясування. Потім виконати
    /// exclusive, ще тримаючи слот: там драйвер закриває сесію або міняє ціль, і жодна команда
    /// між цими кроками не вклиниться. Далі клас знову приймає команди. З самої exclusive кликати
    /// Close не можна: він чекав би слота, який тримає сам.
    void Close(const std::function<void()>& exclusive = {});

    /// Нічого не робить: зміна цілі операцій не завершує. Зникає в задачі 4.
    void Abandon(const AcquiringResolution& resolution) { (void)resolution; }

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
        /// Винесено раз, разом із fate. Пізніше порт судив би вже за іншою пам'яттю про попередні чеки.
        AcquiringJudgement  judgement;
        const AcquiringResolution* Known() const { return fate == Fate::Resolved ? &resolution : nullptr; }
    };

    bool AcquireSlot();
    /// Вхід фінансової команди: забрати ідентифікатор, зайняти слот.
    bool EnterFinancial(AcquiringIntent& intent);

    /// Perform і остаточна відповідь за його підсумком.
    AcquiringReply Conduct(AcquiringIntent& intent);
    /// Відмова на повтор ідентифікатора: до порту команда не дійшла.
    AcquiringReply RefuseRepeat(const AcquiringIntent& intent);
    /// Вердикт порту; його виняток - review.
    AcquiringJudgement SafeJudge(const AcquiringEvidence& evidence);
    /// Відповідь команди, що до Perform не дійшла або скінчилась у ньому до відправки.
    AcquiringReply Untouched(const AcquiringIntent& intent, ResultEnvelope envelope);
    void NotifyPending(std::uint64_t generation, const AcquiringIntent& intent);
    /// Спроба з'ясування для InquireOf: лише коли доля невідома й слот вільний.
    void ResolveIfFree(std::uint64_t generation);
    /// Внести операцію під новим поколінням, витіснивши зайву.
    std::uint64_t Remember(Snapshot s);
    /// Копія операції для роботи без m_; порожньо - такої немає.
    std::optional<Snapshot> Find(std::uint64_t generation) const;
    nlohmann::json OutcomeJson(const Snapshot& s) const;
    AcquiringReply DescribeOutcome(const Snapshot& s);
    std::string UnknownText(const Snapshot& s);

    IAcquiringPort&       port_;
    const AcquiringLimits limits_;

    mutable std::mutex      m_;          ///< усе нижче; порт під ним не кличемо
    std::condition_variable slotFree_;
    bool                    busy_ = false;        ///< слот зайнято
    std::atomic<int>        stopping_{ 0 };       ///< скільки Close чекають або виконують exclusive
    std::string             pendingRequestId_;
    bool                    pendingRepeated_ = false;
    std::uint64_t           lastGeneration_ = 0;
    /// Лише операції, чия доля була невідома; за зростанням покоління. Додає й витісняє тільки власник слота, а
    /// «очікує» на «з'ясовано» міняє будь-який потік.
    std::vector<Snapshot>   operations_;
};
