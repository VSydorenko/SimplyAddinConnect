#include "../core/pch.h"
#include "AcquiringOperation.h"
#include "../helpers/ServiceTools.h"
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <exception>

namespace {
constexpr const char* kLog = "AcquiringOperation";

ResultEnvelope Concurrent() {
    return ResultEnvelope::Fail("CONCURRENT", "Операція вже виконується");
}

/// Виняток замість відповіді команди; у фінансовій - лише до відправки. Конверт несе його касі, а журнал - єдиний слід для розбору.
ResultEnvelope ExceptionEnvelope(const std::string& what, const std::string& method = {}) {
    NEUTRAL_REPORT_ERROR(kLog, "Виняток у команді" + (method.empty() ? std::string{} : " " + method) + ": " + what);
    return ResultEnvelope::Fail("EXCEPTION", what);
}

/// Звичайна команда наміру не має, тож порт за неї не судить: вердикт - той самий, що дає ознака.
AcquiringReply PlainConcurrent() {
    AcquiringReply reply = Concurrent();
    reply.marks.moneyUntouched = true;
    reply.judgement.verdict = AcquiringVerdict::Rejected;
    return reply;
}

/// Що просила каса, коли порт цього не назвав.
std::string OperationOf(const std::string& method) {
    return method == "Purchase" ? "sale" : method == "Refund" ? "refund" : method == "Void" ? "void" : "";
}

/// ISO 8601 UTC з мілісекундами; порожній рядок - час не задано.
std::string IsoUtc(std::chrono::system_clock::time_point tp) {
    if (tp == std::chrono::system_clock::time_point{}) return std::string{};
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()) % 1000;
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tmv{};
    gmtime_s(&tmv, &t);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec, static_cast<int>(ms.count()));
    return std::string(buf);
}

/// Спільні поля й поля протоколу одним об'єктом. Спільні мають перевагу: порт їх не перекриє.
nlohmann::json IntentJson(const AcquiringIntent& intent) {
    nlohmann::json j = intent.fields.is_object() ? intent.fields : nlohmann::json::object();
    j["method"]    = intent.method;
    j["amount"]    = intent.amount;
    j["requestId"] = intent.requestId;
    j["startedAt"] = IsoUtc(intent.startedAt);
    return j;
}

/// Кликати під замком переліку: далі вказівник недійсний. nullptr - такої операції немає.
template <class List>
auto FindIn(List& operations, std::uint64_t generation) -> decltype(operations.data()) {
    for (auto& operation : operations)
        if (operation.generation == generation) return &operation;
    return nullptr;
}
}

bool AcquiringContext::StopRequested() const { return owner_.stopping_.load() > 0; }

/// Звільняє слот на будь-якому виході, зокрема після винятку.
class AcquiringOperation::SlotLease {
public:
    explicit SlotLease(AcquiringOperation& op, bool closing = false) : op_(op), closing_(closing) {}
    SlotLease(const SlotLease&) = delete;
    SlotLease& operator=(const SlotLease&) = delete;
    ~SlotLease() {
        std::lock_guard<std::mutex> lk(op_.m_);
        op_.busy_ = false;
        if (closing_) --op_.stopping_;
        op_.slotFree_.notify_all();
    }

private:
    AcquiringOperation& op_;
    bool closing_;
};

AcquiringOperation::AcquiringOperation(IAcquiringPort& port, AcquiringLimits limits)
    : port_(port), limits_(limits) {}

AcquiringOperation::~AcquiringOperation() { Close(); }

void AcquiringOperation::SetRequestId(std::string id, bool repeated) {
    std::lock_guard<std::mutex> lk(m_);
    pendingRequestId_ = std::move(id);
    pendingRepeated_ = repeated;
}

bool AcquiringOperation::AcquireSlot() {
    std::lock_guard<std::mutex> lk(m_);
    if (busy_ || stopping_.load() > 0) return false;
    busy_ = true;
    return true;
}

bool AcquiringOperation::EnterFinancial(AcquiringIntent& intent) {
    std::lock_guard<std::mutex> lk(m_);
    // Ідентифікатор забираємо ДО відмови: інакше він прилип би до наступної, чужої команди.
    intent.requestId = std::exchange(pendingRequestId_, std::string{});
    intent.repeated  = std::exchange(pendingRepeated_, false);
    intent.startedAt = std::chrono::system_clock::now();
    if (busy_ || stopping_.load() > 0) return false;
    busy_ = true;
    return true;
}

AcquiringReply AcquiringOperation::Run(AcquiringIntent intent) {
    if (!EnterFinancial(intent)) return Untouched(intent, Concurrent());
    SlotLease lease(*this);
    try {
        intent.targetKey = port_.TargetKey();
    } catch (const std::exception& e) {
        return Untouched(intent, ExceptionEnvelope(e.what(), intent.method));
    }
    return intent.repeated ? RefuseRepeat(intent) : Conduct(intent);
}

AcquiringReply AcquiringOperation::RunPlain(const PlainFn& command) {
    if (!AcquireSlot()) return PlainConcurrent();
    SlotLease lease(*this);
    try {
        return command(AcquiringContext(*this));
    } catch (const std::exception& e) {
        return ExceptionEnvelope(e.what());
    } catch (...) {
        return ExceptionEnvelope("Unknown");
    }
}

bool AcquiringOperation::Busy() const {
    std::lock_guard<std::mutex> lk(m_);
    return busy_;
}

std::optional<AcquiringReply> AcquiringOperation::InquireOf(std::uint64_t generation) {
    ResolveIfFree(generation);
    const std::optional<Snapshot> s = Find(generation);
    if (!s) return std::nullopt;
    return DescribeOutcome(*s);
}

void AcquiringOperation::ResolveIfFree(std::uint64_t generation) {
    const auto pending = [&] {
        std::optional<Snapshot> s = Find(generation);
        if (s && s->fate != Fate::Pending) s.reset();
        return s;
    };
    if (!pending() || !AcquireSlot()) return;
    SlotLease lease(*this);
    const std::optional<Snapshot> s = pending();   // доки брали слот, долю міг записати фон
    if (!s) return;
    const AcquiringContext ctx(*this);
    bool sameTarget = false;
    std::optional<AcquiringResolution> resolution;
    try {
        sameTarget = s->intent.targetKey == port_.TargetKey();
        resolution = port_.TryResolve(AcquiringQuery{ s->intent, generation, sameTarget, limits_.inquire }, ctx);
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_WARN(kLog, std::string("З'ясування долі перервано винятком: ") + e.what());
    } catch (...) {
        NEUTRAL_REPORT_WARN(kLog, "З'ясування долі перервано невідомим винятком");
    }
    if (resolution) Complete(generation, std::move(*resolution), sameTarget);
}

std::vector<AcquiringPending> AcquiringOperation::PendingOperations() const {
    std::vector<AcquiringPending> pending;
    std::lock_guard<std::mutex> lk(m_);
    for (const Snapshot& s : operations_)
        if (s.fate == Fate::Pending) pending.push_back({ s.generation, s.reason, s.intent });
    return pending;
}

nlohmann::json AcquiringOperation::PeekOutcome() const {
    Snapshot last;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!operations_.empty()) last = operations_.back();
    }
    return OutcomeJson(last);
}

bool AcquiringOperation::Complete(std::uint64_t generation, AcquiringResolution resolution, bool sameTarget) {
    const std::string code = resolution.factsCode;
    const std::optional<Snapshot> s = Find(generation);
    if (!s || s->fate != Fate::Pending) return false;
    // Судимо до замка: порт під ним не кличемо. Доки судили, долю міг записати інший потік - тоді діє його вердикт.
    AcquiringJudgement judgement = SafeJudge(
        { AcquiringEvidence::Source::Resolved, s->intent, nullptr, &resolution, {}, sameTarget });
    {
        std::lock_guard<std::mutex> lk(m_);
        Snapshot* const current = FindIn(operations_, generation);
        if (!current || current->fate != Fate::Pending) return false;
        current->fate = Fate::Resolved;
        current->resolution = std::move(resolution);
        current->judgement = std::move(judgement);
    }
    NEUTRAL_REPORT_INFO(kLog, "Долю операції з'ясовано: покоління " + std::to_string(generation)
                        + ", факти " + code);
    return true;
}

void AcquiringOperation::Close(const std::function<void()>& exclusive) {
    {
        std::unique_lock<std::mutex> lk(m_);
        ++stopping_;
        slotFree_.wait(lk, [this] { return !busy_; });
        busy_ = true;
    }
    SlotLease lease(*this, /*closing=*/true);
    if (exclusive) exclusive();
}

AcquiringReply AcquiringOperation::RefuseRepeat(const AcquiringIntent& intent) {
    NEUTRAL_REPORT_WARN(kLog, "Команду не пущено: каса повторила ідентифікатор запиту " + intent.requestId
                        + ", " + intent.method + ", сума " + intent.amount);
    // Число 17, а не відмова: на відмову каса зняла б намір ПЕРШОЇ операції з цим номером.
    AcquiringReply reply = ResultEnvelope::Fail("UNKNOWN_OUTCOME",
        "Операцію з цим номером уже виконували. Нову команду не виконано; перевірте операцію на терміналі, "
        "перш ніж повторювати");
    reply.marks.repeatRefused = true;
    reply.marks.moneyUntouched = true;
    reply.judgement = SafeJudge({ AcquiringEvidence::Source::Answer, intent, &reply, nullptr, reply.marks,
                                  /*sameTarget=*/true });
    return reply;
}

AcquiringReply AcquiringOperation::Untouched(const AcquiringIntent& intent, ResultEnvelope envelope) {
    AcquiringReply reply = std::move(envelope);
    reply.marks.moneyUntouched = true;
    reply.judgement = SafeJudge({ AcquiringEvidence::Source::Answer, intent, &reply, nullptr, reply.marks });
    return reply;
}

AcquiringJudgement AcquiringOperation::SafeJudge(const AcquiringEvidence& evidence) {
    AcquiringJudgement judgement;
    try {
        judgement = port_.Judge(evidence);
    } catch (const std::exception& e) {
        judgement = AcquiringJudgement{};
        NEUTRAL_REPORT_ERROR(kLog, std::string("Вердикт не винесено, операція йде на розбір: ") + e.what());
    } catch (...) {
        judgement = AcquiringJudgement{};
        NEUTRAL_REPORT_ERROR(kLog, "Вердикт не винесено, операція йде на розбір");
    }
    if (judgement.operation.empty()) judgement.operation = OperationOf(evidence.intent.method);
    return judgement;
}

AcquiringReply AcquiringOperation::Conduct(AcquiringIntent& intent) {
    AcquiringContext ctx(*this);
    AcquiringOutcome outcome;
    std::string failure;
    try {
        outcome = port_.Perform(intent, ctx);
    } catch (const std::exception& e) {
        failure = *e.what() ? e.what() : "exception";
    } catch (...) {
        failure = "Unknown";
    }
    if (!failure.empty()) {
        if (!ctx.onWire_) return Untouched(intent, ExceptionEnvelope(failure, intent.method));
        NEUTRAL_REPORT_ERROR(kLog, "Виняток після відправки команди, доля невідома: " + failure);
        outcome = AcquiringOutcome::Unknown("STOPPED");
    }
    if (outcome.known) {
        AcquiringReply reply = std::move(outcome.envelope);
        // Успіх чи факти без OnWire - порт забув його покликати; доказом «гроші не рухались» це не є.
        const bool beforeWire = !ctx.onWire_ && !reply.ok && !outcome.resolution;
        reply.marks.moneyUntouched = outcome.refused || beforeWire;
        reply.judgement = SafeJudge({ AcquiringEvidence::Source::Answer, intent, &reply,
                                      outcome.resolution ? &*outcome.resolution : nullptr, reply.marks,
                                      /*sameTarget=*/true });
        return reply;
    }

    const bool resolvedAtOnce = outcome.resolution.has_value();
    Snapshot lost;
    lost.fate = resolvedAtOnce ? Fate::Resolved : Fate::Pending;
    lost.reason = outcome.reason;
    lost.intent = intent;
    lost.judgement = SafeJudge({
        resolvedAtOnce ? AcquiringEvidence::Source::Resolved : AcquiringEvidence::Source::Pending, intent, nullptr,
        resolvedAtOnce ? &*outcome.resolution : nullptr, {}, /*sameTarget=*/true });   // слот тримає ця операція
    if (resolvedAtOnce) lost.resolution = std::move(*outcome.resolution);
    const std::uint64_t generation = lost.generation = Remember(lost);
    NEUTRAL_REPORT_WARN(kLog, "Доля операції невідома: " + intent.method + ", сума " + intent.amount
                        + ", покоління " + std::to_string(generation) + ", причина " + outcome.reason
                        + (resolvedAtOnce ? ", факти вже є" : ""));
    if (!resolvedAtOnce) NotifyPending(generation, intent);
    // Копія - ПІСЛЯ OnPending: якщо фонове з'ясування встигло, каса дістає факти вже тут.
    const Snapshot s = Find(generation).value_or(std::move(lost));
    AcquiringReply reply = DescribeOutcome(s);
    // Текст порту писався до OnPending: якщо доля відтоді з'ясувалась, він уже неправда.
    if (!outcome.description.empty() && (s.Known() != nullptr) == resolvedAtOnce)
        reply.description = outcome.description;
    return reply;
}

std::uint64_t AcquiringOperation::Remember(Snapshot s) {
    std::uint64_t generation = 0;
    std::uint64_t unresolved = 0;   // забута операція, долі якої так і не з'ясували
    {
        std::lock_guard<std::mutex> lk(m_);
        if (operations_.size() >= kRemembered) {
            auto oldest = std::find_if(operations_.begin(), operations_.end(),
                                       [](const Snapshot& known) { return known.fate == Fate::Resolved; });
            if (oldest == operations_.end()) {
                oldest = operations_.begin();
                unresolved = oldest->generation;
            }
            operations_.erase(oldest);
        }
        generation = s.generation = ++lastGeneration_;
        operations_.push_back(std::move(s));
    }
    if (unresolved != 0)
        NEUTRAL_REPORT_WARN(kLog, "Операцію забуто, долі не з'ясовано: покоління " + std::to_string(unresolved));
    return generation;
}

void AcquiringOperation::NotifyPending(std::uint64_t generation, const AcquiringIntent& intent) {
    try {
        port_.OnPending(generation, intent);
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kLog, std::string("Фонове з'ясування не запущено: ") + e.what());
    } catch (...) {
        NEUTRAL_REPORT_ERROR(kLog, "Фонове з'ясування не запущено");
    }
}

std::optional<AcquiringOperation::Snapshot> AcquiringOperation::Find(std::uint64_t generation) const {
    std::lock_guard<std::mutex> lk(m_);
    const Snapshot* const s = FindIn(operations_, generation);
    return s ? std::make_optional(*s) : std::nullopt;
}

nlohmann::json AcquiringOperation::OutcomeJson(const Snapshot& s) const {
    AcquiringLinkInfo link;
    try {
        link = port_.Describe(s.intent, s.Known());
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_WARN(kLog, std::string("Стан зв'язку для знімка недоступний: ") + e.what());
    } catch (...) {
        NEUTRAL_REPORT_WARN(kLog, "Стан зв'язку для знімка недоступний");
    }

    nlohmann::json outcome = nlohmann::json::object();
    outcome["state"]            = s.fate == Fate::None ? "none" : s.Known() ? "resolved" : "pending";
    outcome["generation"]       = s.generation;
    outcome["reason"]           = s.reason;
    outcome["intent"]           = IntentJson(s.intent);
    outcome["merchantCheck"]    = link.merchantCheck;
    outcome["terminalIdle"]     = s.resolution.terminalIdle;
    outcome["facts"]            = s.resolution.facts;
    outcome["factsCode"]        = s.resolution.factsCode;
    outcome["channelConnected"] = link.channelConnected;
    outcome["linkState"]        = link.linkState;
    return outcome;
}

AcquiringReply AcquiringOperation::DescribeOutcome(const Snapshot& s) {
    AcquiringReply reply = ResultEnvelope::Fail("UNKNOWN_OUTCOME", UnknownText(s));
    reply.payload["outcome"] = OutcomeJson(s);
    reply.generation = s.generation;
    reply.reason = s.reason;
    reply.judgement = s.judgement;
    return reply;
}

std::string AcquiringOperation::UnknownText(const Snapshot& s) {
    std::string text;
    try {
        text = port_.UnknownOutcomeText(s.intent, s.reason, s.Known());
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_WARN(kLog, std::string("Текст порту про невідому долю недоступний: ") + e.what());
    } catch (...) {
        NEUTRAL_REPORT_WARN(kLog, "Текст порту про невідому долю недоступний");
    }
    if (!text.empty()) return text;
    return !s.Known() ? "Зв'язок із терміналом обірвався під час операції; доля невідома"
           : s.resolution.facts.is_object() ? "Операція завершилась; звірте її факти, перш ніж повторювати"
                                            : "Операція завершилась без однозначної відповіді; перевірте її, перш ніж повторювати";
}
