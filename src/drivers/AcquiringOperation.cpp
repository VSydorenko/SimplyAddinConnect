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
}

bool AcquiringContext::CancelRequested() const { return owner_.cancel_.load(); }
bool AcquiringContext::StopRequested() const { return owner_.stopping_.load() > 0; }

/// Звільняє слот на будь-якому виході, зокрема після винятку.
class AcquiringOperation::SlotLease {
public:
    explicit SlotLease(AcquiringOperation& op, bool closing = false) : op_(&op), closing_(closing) {}
    SlotLease(const SlotLease&) = delete;
    SlotLease& operator=(const SlotLease&) = delete;
    ~SlotLease() {
        if (!op_) return;
        std::lock_guard<std::mutex> lk(op_->m_);
        op_->busy_ = false;
        if (closing_) --op_->stopping_;
        op_->slotFree_.notify_all();
    }
    void HandOver() { op_ = nullptr; }   ///< слот далі звільняє робочий потік

private:
    AcquiringOperation* op_;
    bool closing_;
};

AcquiringOperation::AcquiringOperation(IAcquiringPort& port, AcquiringLimits limits)
    : port_(port), limits_(limits), job_(std::make_unique<JobEngine>()) {}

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
    financial_ = false;
    cancel_.store(false);   // інакше спроба з'ясування бачила б скасування попередньої операції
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
    financial_ = true;
    // Скидає вхід, а не робочий потік: Cancel одразу після Start не має губитись.
    cancel_.store(false);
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
    Reply reply = Execute(intent);
    MarkDelivered(reply.delivers);
    return std::move(reply.envelope);
}

bool AcquiringOperation::Start(AcquiringIntent intent) {
    if (!EnterFinancial(intent)) return false;
    SlotLease lease(*this);
    JobState previousState = JobState::Idle;
    Reply previousReply;
    bool replaced = false;
    try {
        intent.targetKey = port_.TargetKey();
        // Попередній робочий потік звільнив слот, але міг ще не вийти: без Join рушій
        // вважав би його активним і відмовив би.
        job_->Join();
        PromoteUnread();
        {
            std::lock_guard<std::mutex> lk(m_);
            previousState = asyncState_;
            previousReply = std::exchange(asyncReply_, Reply{});
            asyncState_ = cancel_.load() ? JobState::Interrupting : JobState::Running;
            replaced = true;
        }
        const bool started = job_->Start([this, intent]() mutable {
            Reply reply;
            JobState state = JobState::Done;
            try {
                reply = Execute(intent);
            } catch (...) {
                // Винятки порту сюди не доходять. Команда могла піти на дріт, тож це не відмова.
                reply = Reply{ ResultEnvelope::Fail("UNKNOWN_OUTCOME",
                                                    "Збій під час завершення операції; її доля невідома"), 0 };
                state = JobState::Error;
            }
            // Результат і слот - одним кроком: хто побачив вільний слот, той уже має результат.
            std::lock_guard<std::mutex> lk(m_);
            asyncReply_ = std::move(reply);
            asyncState_ = state;
            busy_ = false;
            slotFree_.notify_all();
            return ResultEnvelope::Ok();
        });
        if (started) {
            lease.HandOver();
            return true;
        }
        NEUTRAL_REPORT_ERROR(kLog, "Робочий потік не стартував");
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kLog, std::string("Асинхронна операція не стартувала: ") + e.what());
        // Рушій, чий потік не створився, назавжди лишається «виконується».
        job_ = std::make_unique<JobEngine>();
    }
    if (replaced) {
        std::lock_guard<std::mutex> lk(m_);
        asyncState_ = previousState;
        asyncReply_ = std::move(previousReply);
    }
    return false;
}

AcquiringReply AcquiringOperation::RunPlain(const PlainFn& command, const GateTextFn& gateText) {
    if (!AcquireSlot()) return PlainConcurrent();
    SlotLease lease(*this);
    try {
        if (gateText) {
            if (std::optional<Reply> held = HoldAtGate(port_.TargetKey(), gateText)) {
                MarkDelivered(held->delivers);
                return std::move(held->envelope);
            }
        }
        return command(AcquiringContext(*this));
    } catch (const std::exception& e) {
        return ExceptionEnvelope(e.what());
    } catch (...) {
        return ExceptionEnvelope("Unknown");
    }
}

void AcquiringOperation::Cancel() {
    std::lock_guard<std::mutex> lk(m_);
    if (!busy_ || !financial_) return;
    cancel_.store(true);
    if (asyncState_ == JobState::Running) asyncState_ = JobState::Interrupting;
}

bool AcquiringOperation::Busy() const {
    std::lock_guard<std::mutex> lk(m_);
    return busy_;
}

JobState AcquiringOperation::State() const {
    std::lock_guard<std::mutex> lk(m_);
    return asyncState_;
}

bool AcquiringOperation::TryGetResult(AcquiringReply& out) const {
    std::uint64_t delivers = 0;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (asyncState_ != JobState::Done && asyncState_ != JobState::Error) return false;
        out = asyncReply_.envelope;
        delivers = asyncReply_.delivers;
        asyncReply_.facts.reset();
    }
    MarkDelivered(delivers);
    return true;
}

AcquiringReply AcquiringOperation::Inquire() {
    PromoteUnread();
    ResolveIfFree();
    Reply reply = DescribeOutcome(CopySnapshot());
    MarkDelivered(reply.delivers);
    return std::move(reply.envelope);
}

std::optional<AcquiringReply> AcquiringOperation::InquireOf(std::uint64_t generation) {
    // PromoteUnread тут не кличемо: він поставив би на місце названої операції чужий незабраний результат.
    const auto isOurs = [generation](const Snapshot& s) { return s.fate != Fate::None && s.generation == generation; };
    if (!isOurs(CopySnapshot())) {
        std::optional<Snapshot> abandoned;
        {
            std::lock_guard<std::mutex> lk(m_);
            const auto it = std::find_if(abandoned_.begin(), abandoned_.end(), isOurs);
            if (it != abandoned_.end()) abandoned = *it;
        }
        if (!abandoned) return std::nullopt;
        return std::move(DescribeOutcome(*abandoned).envelope);   // віддано ще в Abandon
    }
    ResolveIfFree();
    const Snapshot s = CopySnapshot();   // доки з'ясовували, знімок могла замінити команда з іншого потоку
    if (!isOurs(s)) return std::nullopt;
    Reply reply = DescribeOutcome(s);
    MarkDelivered(reply.delivers);
    return std::move(reply.envelope);
}

void AcquiringOperation::ResolveIfFree() {
    if (CopySnapshot().fate != Fate::Pending || !AcquireSlot()) return;
    SlotLease lease(*this);
    try {
        ResolveOnce(port_.TargetKey(), limits_.inquire);
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_WARN(kLog, std::string("З'ясування долі перервано винятком: ") + e.what());
    }
}

nlohmann::json AcquiringOperation::PeekOutcome() const { return OutcomeJson(CopySnapshot()); }

bool AcquiringOperation::Complete(std::uint64_t generation, AcquiringResolution resolution, bool sameTarget) {
    return ApplyResolution(generation, std::move(resolution), sameTarget);
}

void AcquiringOperation::Close(const std::function<void()>& exclusive) {
    {
        std::unique_lock<std::mutex> lk(m_);
        ++stopping_;
        slotFree_.wait(lk, [this] { return !busy_; });
        busy_ = true;
        financial_ = false;
    }
    SlotLease lease(*this, /*closing=*/true);
    job_->Join();   // слот вільний, але потік міг ще не вийти, а він тримає this
    if (exclusive) exclusive();
}

void AcquiringOperation::Abandon(AcquiringResolution resolution) {
    const Snapshot s = CopySnapshot();
    if (!ApplyResolution(s.generation, std::move(resolution), /*sameTarget=*/false, /*delivered=*/true)) return;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (abandoned_.size() == kAbandonedKept) abandoned_.erase(abandoned_.begin());
        abandoned_.push_back(snapshot_);
    }
    NEUTRAL_REPORT_WARN(kLog, "Ціль змінено до з'ясування долі: " + s.intent.method + ", сума " + s.intent.amount
                        + ", ідентифікатор запиту " + s.intent.requestId + ", покоління " + std::to_string(s.generation));
}

std::optional<AcquiringOperation::Reply> AcquiringOperation::HoldAtGate(const std::string& currentTarget,
                                                                        const GateTextFn& gateText) {
    // Гейт: доля попередньої операції невідома або каса про неї ще не знає. Нова команда в цьому
    // виклику не йде, навіть коли долю щойно з'ясовано: попередню могло бути схвалено.
    PromoteUnread();
    {
        std::lock_guard<std::mutex> lk(m_);
        if (snapshot_.fate != Fate::Pending && (snapshot_.fate != Fate::Resolved || delivered_)) return std::nullopt;
    }
    ResolveOnce(currentTarget, limits_.gate);
    const Snapshot s = CopySnapshot();   // текст і знімок - з однієї копії: Complete може вклинитись
    Reply reply = DescribeOutcome(s);
    reply.envelope.description = SafeGateText(s, gateText);
    reply.envelope.marks.heldByGate = true;   // ознака - про нову команду, а вердикт поруч - про попередню
    NEUTRAL_REPORT_INFO(kLog, "Нову команду не пущено: попередня операція, покоління "
                        + std::to_string(s.generation) + (s.Known() ? ", з'ясовано" : ", доля невідома"));
    return reply;
}

AcquiringOperation::Reply AcquiringOperation::Execute(AcquiringIntent& intent) {
    const GateTextFn gateText = [this](const AcquiringIntent& previous, const AcquiringResolution* resolution) {
        return port_.GateText(previous, resolution);
    };
    if (std::optional<Reply> held = HoldAtGate(intent.targetKey, gateText)) return std::move(*held);
    // Після гейта: під ним каса мусить дістати факти попередньої операції, а не відмову на номер.
    if (intent.repeated) return RefuseRepeat(intent);

    Reply reply = Conduct(intent);
    // Єдина точка для всіх виходів Conduct, зокрема винятку до відправки. Стан і результат пише вже викликач.
    NotifyAnswerReady(intent, reply.envelope);
    return reply;
}

AcquiringOperation::Reply AcquiringOperation::RefuseRepeat(const AcquiringIntent& intent) {
    NEUTRAL_REPORT_WARN(kLog, "Команду не пущено: каса повторила ідентифікатор запиту " + intent.requestId
                        + ", " + intent.method + ", сума " + intent.amount);
    Reply reply;
    // Число 17, а не відмова: на відмову каса зняла б намір ПЕРШОЇ операції з цим номером.
    reply.envelope = ResultEnvelope::Fail("UNKNOWN_OUTCOME",
        "Операцію з цим номером уже виконували. Нову команду не виконано; перевірте операцію на терміналі, "
        "перш ніж повторювати");
    reply.envelope.marks.repeatRefused = true;
    reply.envelope.marks.moneyUntouched = true;
    reply.envelope.judgement = SafeJudge({ AcquiringEvidence::Source::Answer, intent, &reply.envelope, nullptr,
                                           reply.envelope.marks, /*sameTarget=*/true });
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

AcquiringOperation::Reply AcquiringOperation::Conduct(AcquiringIntent& intent) {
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
        if (!ctx.onWire_) return Reply{ Untouched(intent, ExceptionEnvelope(failure, intent.method)), 0 };
        NEUTRAL_REPORT_ERROR(kLog, "Виняток після відправки команди, доля невідома: " + failure);
        outcome = AcquiringOutcome::Unknown("STOPPED");
    }
    if (outcome.known) {
        Reply reply{ std::move(outcome.envelope), 0 };
        // Успіх чи факти без OnWire - порт забув його покликати; доказом «гроші не рухались» це не є.
        const bool beforeWire = !ctx.onWire_ && !reply.envelope.ok && !outcome.resolution;
        reply.envelope.marks.moneyUntouched = outcome.refused || beforeWire;
        reply.envelope.judgement = SafeJudge({ AcquiringEvidence::Source::Answer, intent, &reply.envelope,
                                               outcome.resolution ? &*outcome.resolution : nullptr,
                                               reply.envelope.marks, /*sameTarget=*/true });
        if (outcome.resolution)
            reply.facts = Snapshot{ Fate::Resolved, 0, {}, intent, std::move(*outcome.resolution),
                                    reply.envelope.judgement };
        return reply;
    }

    const bool resolvedAtOnce = outcome.resolution.has_value();
    AcquiringJudgement judgement = SafeJudge({
        resolvedAtOnce ? AcquiringEvidence::Source::Resolved : AcquiringEvidence::Source::Pending, intent, nullptr,
        resolvedAtOnce ? &*outcome.resolution : nullptr, {}, /*sameTarget=*/true });   // слот тримає ця операція
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lk(m_);
        ++snapshot_.generation;
        generation = snapshot_.generation;
        snapshot_.fate       = resolvedAtOnce ? Fate::Resolved : Fate::Pending;
        snapshot_.reason     = outcome.reason;
        snapshot_.intent     = intent;
        snapshot_.resolution = resolvedAtOnce ? std::move(*outcome.resolution) : AcquiringResolution{};
        snapshot_.judgement  = std::move(judgement);
        delivered_ = false;
    }
    NEUTRAL_REPORT_WARN(kLog, "Доля операції невідома: " + intent.method + ", сума " + intent.amount
                        + ", покоління " + std::to_string(generation) + ", причина " + outcome.reason
                        + (resolvedAtOnce ? ", факти вже є" : ""));
    if (!resolvedAtOnce) NotifyPending(generation, intent);
    // Копія - ПІСЛЯ OnPending: якщо фонове з'ясування встигло, каса дістає факти вже тут.
    const Snapshot s = CopySnapshot();
    Reply reply = DescribeOutcome(s);
    // Текст порту писався до OnPending: якщо доля відтоді з'ясувалась, він уже неправда.
    if (!outcome.description.empty() && (s.Known() != nullptr) == resolvedAtOnce)
        reply.envelope.description = outcome.description;
    return reply;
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

void AcquiringOperation::NotifyAnswerReady(const AcquiringIntent& intent, const AcquiringReply& reply) {
    // Виняток звідси зробив би з готової відповіді «збій»: результат операції важливіший за подію.
    try {
        port_.OnAnswerReady(intent, reply);
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kLog, std::string("Збій порту в сповіщенні про готову відповідь: ") + e.what());
    } catch (...) {
        NEUTRAL_REPORT_ERROR(kLog, "Збій порту в сповіщенні про готову відповідь");
    }
}

void AcquiringOperation::ResolveOnce(const std::string& currentTarget, std::chrono::milliseconds limit) {
    const Snapshot s = CopySnapshot();
    if (s.fate != Fate::Pending) return;
    const AcquiringContext ctx(*this);
    const bool sameTarget = s.intent.targetKey == currentTarget;
    std::optional<AcquiringResolution> resolution;
    try {
        resolution = port_.TryResolve(
            AcquiringQuery{ s.intent, s.generation, sameTarget, limit }, ctx);
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_WARN(kLog, std::string("З'ясування долі перервано винятком: ") + e.what());
    } catch (...) {
        NEUTRAL_REPORT_WARN(kLog, "З'ясування долі перервано невідомим винятком");
    }
    if (resolution) ApplyResolution(s.generation, std::move(*resolution), sameTarget);
}

bool AcquiringOperation::ApplyResolution(std::uint64_t generation, AcquiringResolution resolution, bool sameTarget,
                                         bool delivered) {
    const std::string code = resolution.factsCode;
    const Snapshot s = CopySnapshot();
    if (s.fate != Fate::Pending || s.generation != generation) return false;
    // Судимо до замка: порт під ним не кличемо. Доки судили, долю міг записати інший потік - тоді діє його вердикт.
    AcquiringJudgement judgement = SafeJudge(
        { AcquiringEvidence::Source::Resolved, s.intent, nullptr, &resolution, {}, sameTarget });
    {
        std::lock_guard<std::mutex> lk(m_);
        if (snapshot_.fate != Fate::Pending || snapshot_.generation != generation) return false;
        snapshot_.fate = Fate::Resolved;
        snapshot_.resolution = std::move(resolution);
        snapshot_.judgement = std::move(judgement);
        delivered_ = delivered;
    }
    NEUTRAL_REPORT_INFO(kLog, "Долю операції з'ясовано: покоління " + std::to_string(generation)
                        + ", факти " + code);
    return true;
}

void AcquiringOperation::PromoteUnread() {
    Snapshot s;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!asyncReply_.facts) return;
        // Знімка, про який каса не знає, тут не буває: операція з відомим результатом пройшла гейт.
        s = *asyncReply_.facts;
        s.generation = snapshot_.generation + 1;
        asyncReply_.delivers = s.generation;   // повний результат ще можна прочитати, і це теж віддасть факти
        asyncReply_.envelope.generation = s.generation;
        snapshot_ = s;
        delivered_ = false;
        asyncReply_.facts.reset();
    }
    NEUTRAL_REPORT_WARN(kLog, "Каса не прочитала результату операції: " + s.intent.method + ", сума " + s.intent.amount
                        + ", ідентифікатор запиту " + s.intent.requestId + ", покоління " + std::to_string(s.generation)
                        + ", факти " + s.resolution.factsCode);
}

AcquiringOperation::Snapshot AcquiringOperation::CopySnapshot() const {
    std::lock_guard<std::mutex> lk(m_);
    return snapshot_;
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
    outcome["factsOk"]          = s.resolution.factsOk;
    outcome["factsCode"]        = s.resolution.factsCode;
    outcome["channelConnected"] = link.channelConnected;
    outcome["linkState"]        = link.linkState;
    return outcome;
}

AcquiringOperation::Reply AcquiringOperation::DescribeOutcome(const Snapshot& s) {
    nlohmann::json outcome = OutcomeJson(s);
    Reply reply;
    if (s.fate == Fate::None) {
        reply.envelope = ResultEnvelope::Ok();
    } else {
        reply.envelope = ResultEnvelope::Fail("UNKNOWN_OUTCOME", UnknownText(s));
        reply.delivers = s.Known() ? s.generation : 0;
        reply.envelope.generation = s.generation;
        reply.envelope.judgement = s.judgement;
    }
    reply.envelope.payload["outcome"] = std::move(outcome);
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
    return !s.Known()             ? "Зв'язок із терміналом обірвався під час операції; доля невідома"
           : s.resolution.factsOk ? "Операція завершилась; звірте її факти, перш ніж повторювати"
                                  : "Операція завершилась без однозначної відповіді; перевірте її, перш ніж повторювати";
}

std::string AcquiringOperation::SafeGateText(const Snapshot& s, const GateTextFn& gateText) {
    std::string text;
    try {
        text = gateText(s.intent, s.Known());
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_WARN(kLog, std::string("Текст для касира недоступний: ") + e.what());
    } catch (...) {
        NEUTRAL_REPORT_WARN(kLog, "Текст для касира недоступний");
    }
    if (!text.empty()) return text;
    return "Доля попередньої карткової операції потребує перевірки; "
           "перевірте операцію на терміналі, перш ніж повторювати";
}

void AcquiringOperation::MarkDelivered(std::uint64_t generation) const {
    if (generation == 0) return;
    std::lock_guard<std::mutex> lk(m_);
    if (snapshot_.fate == Fate::Resolved && snapshot_.generation == generation) delivered_ = true;
}
