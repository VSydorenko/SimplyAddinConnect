#include "../../core/pch.h"
#include "EcrSsiJsonDriver.h"
#include "SsiMoney.h"
#include "SsiReceipt.h"
#include "../../helpers/ServiceTools.h"

#include <algorithm>
#include <cstdio>
#include <random>
#include <thread>

/**
 * @file EcrSsiJsonDriver.cpp
 * @brief Хід фінансової команди SSI JSON і з'ясування її долі (спека SSI §5.3.4, §5.3.5).
 */

namespace {
constexpr const char* kLog = "EcrSsiJsonDriver";
constexpr const char* kIdle = "S00";

using Ms = std::chrono::milliseconds;

std::string NewUid() {
    std::random_device random;   // у MSVC - криптостійке джерело ОС
    unsigned part[4];
    for (unsigned& p : part) p = random();
    char text[37];
    std::snprintf(text, sizeof(text), "%08x-%04x-4%03x-%04x-%04x%08x", part[0], part[1] >> 16, part[1] & 0xFFFu,
                  0x8000u | (part[2] >> 18), part[2] & 0xFFFFu, part[3]);
    return text;
}

bool IsUsableUid(const std::string& id) {
    if (id.empty() || id.size() > 36) return false;
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-';
    });
}

std::string Field(const AcquiringIntent& intent, const char* key) { return intent.fields.value(key, std::string{}); }

/// Сума intent ("1.00") у вигляді для дроту; порожньо - сума непридатна.
std::string WireAmount(const AcquiringIntent& intent) {
    double value = 0.0;
    std::string wire;
    return TryMoneyFromString(intent.amount, value) && TrySsiAmountToWire(value, wire) ? wire : std::string{};
}

/// reversal - автоскасування (CancelByReceipt): RRN оплати термінал міг не назвати.
std::optional<ResultEnvelope> RefuseInput(const AcquiringIntent& intent, bool reversal) {
    if (intent.method == "Void") {
        if (Field(intent, "invoiceNumber").empty())
            return ResultEnvelope::Fail("BAD_INPUT", "Для скасування потрібен номер чека оплати");
        if (!reversal && Field(intent, "rrn").empty())
            return ResultEnvelope::Fail("BAD_INPUT", "Немає RRN вихідної оплати, звірити скасування нічим. Оформіть повернення");
        return std::nullopt;
    }
    if (WireAmount(intent).empty()) return ResultEnvelope::Fail("BAD_INPUT", "Некоректна сума операції");
    if (intent.method == "Refund" && Field(intent, "approvalCode").empty())
        return ResultEnvelope::Fail("BAD_INPUT", "Для повернення потрібен код авторизації оплати");
    return std::nullopt;
}

nlohmann::ordered_json CommandParams(const AcquiringIntent& intent) {
    nlohmann::ordered_json params;
    if (intent.method == "Void") {
        params["invoiceNum"] = Field(intent, "invoiceNumber");
    } else {
        params["transAmount"] = WireAmount(intent);
        params["transCurrency"] = "980";
    }
    if (intent.method == "Refund") params["authCode"] = Field(intent, "approvalCode");
    params["merchantId"] = Field(intent, "merchantId");
    params["transactionUid"] = Field(intent, "transactionUid");
    return params;
}

ResultEnvelope NotConnected() {
    return ResultEnvelope::Fail("NOT_CONNECTED", "Немає зв'язку з терміналом. Команду не надіслано");
}

bool Succeeded(const SsiAskResult& reply) {
    return reply.status == SsiAskStatus::Answer && !reply.response.error;
}

ResultEnvelope BadReply() {
    return ResultEnvelope::Fail("BAD_RESPONSE", "Незрозуміла відповідь термінала");
}

/// Невдача запиту звичайної команди; помилка термінала - ті самі категорії, що на фінансову команду (§5.3.7).
ResultEnvelope PlainFailure(const SsiAskResult& reply) {
    SsiAckVerdict verdict = SsiClassifyAck(reply);
    if (verdict.ack == SsiAck::Rejected) return std::move(verdict.envelope);
    if (reply.status == SsiAskStatus::NoAnswer)
        return ResultEnvelope::Fail("TIMEOUT", "Термінал не відповів на запит");
    if (verdict.ack != SsiAck::Duplicate) return BadReply();
    // E22 на команді без номера операції протокол не передбачає: це звичайна відмова термінала.
    ResultEnvelope refused = ResultEnvelope::Fail("TERMINAL_ERROR", "Термінал не прийняв команду");
    refused.deviceCode = reply.response.errorCode;
    return refused;
}

/// Рядкове поле об'єкта; порожньо, якщо немає чи не рядок.
std::string Text(const nlohmann::ordered_json& object, const char* key) {
    if (!object.is_object()) return {};
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

/// Команда звірки закриває зміну: після її відправки без повтору, лише «невідомо». Від причини лишаються коди.
ResultEnvelope ZReportUnknown(ResultEnvelope cause) {
    cause.description = "Результат звірки невідомий, перевірте на терміналі";
    return cause;
}

/// Новий звіт з помилкою: команду прийнято, а звіту немає.
ResultEnvelope ReportFailed(const SsiResponse& report) {
    ResultEnvelope failed = ResultEnvelope::Fail("TERMINAL_ERROR", report.errorDescription.empty()
        ? std::string("Термінал не сформував звіт") : report.errorDescription);
    failed.deviceCode = report.errorCode.empty() ? Text(report.params, "responseCode") : report.errorCode;
    return failed;
}

bool SameReport(const SsiResponse& a, const SsiResponse& b) {
    return a.error == b.error && a.errorCode == b.errorCode && a.params == b.params;
}

/// Стан, у якому термінал приймає звіт і віддає готовий. S06 «потрібен Z-звіт»: звірка його знімає, а X-звітом
/// касир звіряє невідому долю, доки звірка її чекає. Чи приймає термінал звіти в S06 - (unverified).
bool ReadyForReport(const std::string& status) { return status == kIdle || status == "S06"; }
} // namespace

EcrSsiJsonDriver::EcrSsiJsonDriver(EcrSsiTimings timings)
    : timings_(timings), link_(timings.link),
      op_(*this, AcquiringLimits{ Ms(timings.inquireMs) }) {}

EcrSsiJsonDriver::~EcrSsiJsonDriver() { Close(); }

// ---- зв'язок ----

std::string EcrSsiJsonDriver::TargetKeyOf(const std::string& host, int port) {
    std::string target = "tcp://" + host + ":" + std::to_string(port);
    std::transform(target.begin(), target.end(), target.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return target;
}

ResultEnvelope EcrSsiJsonDriver::Open(const std::string& host, int port) {
    const std::string target = TargetKeyOf(host, port);
    bool answered = false;
    op_.Close([&] {
        CloseLink();   // до зміни цілі: сесію старої адреси закрито для її операцій
        if (target != target_) SetTarget(target);
        answered = link_.Open(host, port) && link_.Ask("PingDevice").status == SsiAskStatus::Answer;
    });
    if (!answered) return ResultEnvelope::Fail("NOT_CONNECTED", "Термінал не відповідає: " + target);
    return ResultEnvelope::Ok();
}

void EcrSsiJsonDriver::Close() { op_.Close([this] { CloseLink(); }); }

bool EcrSsiJsonDriver::HasSomethingToClose() const { return link_.IsChannelOpen() || op_.Busy(); }

void EcrSsiJsonDriver::CloseLink() {
    link_.Close();
    NoteCommandSession();
}

void EcrSsiJsonDriver::SetTarget(const std::string& target) {
    // Непридатні відповіді по різні боки паузи не доводять, що вони сталі.
    for (auto& known : trails_) known.second.unusableSince.reset();
    lastStatus_ = -1;
    std::lock_guard<std::mutex> lock(targetMutex_);
    target_ = target;
}

bool EcrSsiJsonDriver::IsElsewhere(std::uint64_t generation) const {
    std::lock_guard<std::mutex> lock(targetMutex_);
    const auto known = trails_.find(generation);
    return known != trails_.end() && known->second.target != target_;
}

bool EcrSsiJsonDriver::IsReady() const { return link_.LastAnswered(); }
void EcrSsiJsonDriver::SetTrace(bool on) { link_.SetTrace(on); }
int EcrSsiJsonDriver::LastStatus() const { return lastStatus_; }

void EcrSsiJsonDriver::SetMerchant(const std::string& merchantId) {
    std::lock_guard<std::mutex> lock(merchantMutex_);
    merchant_ = merchantId;
}

std::string EcrSsiJsonDriver::Merchant() const {
    std::lock_guard<std::mutex> lock(merchantMutex_);
    return merchant_;
}

// ---- команди ----

AcquiringIntent EcrSsiJsonDriver::MakeIntent(const char* method, double amount, const OriginalRef& orig) const {
    AcquiringIntent intent;
    intent.method = method;
    std::string wire;
    // Непридатна сума лишається порожньою: відмовить Perform, коли ідентифікатор уже спожито.
    if (TrySsiAmountToWire(amount, wire)) TrySsiAmountFromWire(wire, intent.amount);
    intent.fields = { { "rrn", orig.rrn }, { "approvalCode", orig.approvalCode },
                      { "invoiceNumber", orig.invoiceNumber }, { "transactionUid", "" },
                      { "merchantId", Merchant() }, { "merchantIndex", "" } };
    return intent;
}

void EcrSsiJsonDriver::SetRequestId(const std::string& id, bool repeated) { op_.SetRequestId(id, repeated); }

AcquiringReply EcrSsiJsonDriver::Purchase(double amount) { return op_.Run(MakeIntent("Purchase", amount)); }

AcquiringReply EcrSsiJsonDriver::Refund(double amount, const OriginalRef& orig) {
    return op_.Run(MakeIntent("Refund", amount, orig));
}

AcquiringReply EcrSsiJsonDriver::Void(double amount, const OriginalRef& orig) {
    // До входу в клас: ідентифікатор мусить дістатись відкатному Refund.
    if (orig.invoiceNumber.empty()) return AcquiringUnsupported("Скасування без номера чека");
    AcquiringIntent intent = MakeIntent("Void", amount, orig);
    // Порожня сума - ознака автоскасування, і її не звіряють: суму поза межами протоколу назвати однаково треба.
    if (intent.amount.empty()) intent.amount = MoneyToString(amount);
    return op_.Run(std::move(intent));
}

AcquiringReply EcrSsiJsonDriver::CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn) {
    OriginalRef orig;
    orig.invoiceNumber = invoiceNumber;
    orig.rrn = rrn;   // на дріт не йде: ним звіряють, яку операцію скасував термінал
    AcquiringIntent intent = MakeIntent("Void", 0.0, orig);
    intent.fields["transactionUid"] = NewUid();   // готовий номер каже Perform не брати ідентифікатора каси
    return op_.Run(std::move(intent));
}

std::optional<AcquiringReply> EcrSsiJsonDriver::InquireOutcomeOf(std::uint64_t generation) {
    std::optional<AcquiringReply> reply = op_.InquireOf(generation);
    // Вердикт винесено ще на обриві, про теперішній термінал він не знає.
    if (reply && reply->judgement.verdict == AcquiringVerdict::Pending && IsElsewhere(generation)) {
        reply->description = "Операція на іншому терміналі; її результат з'ясовується лише за підключення до нього";
        reply->judgement.description = reply->description;
    }
    return reply;
}

// ---- порт: провести команду ----

std::string EcrSsiJsonDriver::TargetKey() { return target_; }

AcquiringOutcome EcrSsiJsonDriver::Perform(AcquiringIntent& intent, AcquiringContext& ctx) {
    active_ = Trail{};
    active_.target = target_;
    const bool ownUid = !Field(intent, "transactionUid").empty();
    if (ownUid) intent.requestId.clear();
    if (auto refusal = RefuseInput(intent, ownUid)) return AcquiringOutcome::Known(std::move(*refusal));

    const Clock::time_point started = Clock::now();
    Watch watch{ ctx, started + Ms(timings_.operationMs), started + Ms(timings_.offlineMs) };
    const std::string status = AskStatus(watch);
    if (status.empty()) return AcquiringOutcome::Known(NotConnected());
    if (status != kIdle) {
        ResultEnvelope busy = ResultEnvelope::Fail("DEVICE_BUSY", "Термінал зайнятий іншою операцією (стан " + status + ")");
        return AcquiringOutcome::Known(std::move(busy));
    }

    if (!ownUid) {
        const bool usable = IsUsableUid(intent.requestId);
        if (!usable && !intent.requestId.empty())
            NEUTRAL_REPORT_WARN(kLog, "Ідентифікатор запиту каси непридатний як номер операції, згенеровано новий");
        intent.fields["transactionUid"] = usable ? intent.requestId : NewUid();
    }
    const nlohmann::ordered_json params = CommandParams(intent);

    NoteCommandSession();   // нова сесія приховала б закриття тієї, якою пішла попередня команда
    const bool connected = link_.EnsureSession();
    const int left = watch.LeftMs();
    // Зупинка до відправки - звичайна відмова: інакше Close чекав би операцію, яку можна було не починати.
    if (!connected || left <= 0 || ctx.StopRequested()) return AcquiringOutcome::Known(NotConnected());

    NEUTRAL_REPORT_INFO(kLog, "Команда " + intent.method + ", сума " + intent.amount + ", номер операції " + Field(intent, "transactionUid"));
    NoteNewCommand();
    active_.sessionAlive = true;
    active_.matureAt = Clock::now() + Ms(timings_.maturityMs);
    ctx.OnWire();
    const SsiAskResult reply = link_.Send(intent.method, params, left);
    // Відправка - десь до цієї миті; помилка в пізній бік безпечна.
    active_.matureAt = Clock::now() + Ms(timings_.maturityMs);
    NoteCommandSession();
    watch.answered = reply.status != SsiAskStatus::NoAnswer;
    if (watch.answered) watch.silentUntil = Clock::now() + Ms(timings_.offlineMs);

    SsiAckVerdict verdict = SsiClassifyAck(reply);
    active_.ack = verdict.ack;
    if (verdict.ack == SsiAck::Rejected) return AcquiringOutcome::Refused(std::move(verdict.envelope));
    if (verdict.ack == SsiAck::Accepted && intent.method != "Purchase")
        NEUTRAL_REPORT_INFO(kLog, "Прикладіть картку покупця до термінала");
    return Await(intent, watch);
}

AcquiringOutcome EcrSsiJsonDriver::Await(const AcquiringIntent& intent, Watch& watch) {
    const bool duplicate = active_.ack == SsiAck::Duplicate;   // операція вже була: спокою не чекаємо
    std::optional<SsiResponse> reserve;
    int pause = duplicate ? 0 : timings_.firstPollMs;
    for (;;) {
        Pause(watch, watch.answered ? pause : timings_.reconnectMs);
        if (watch.Stopped() || watch.LeftMs() <= 0) break;
        pause = timings_.pollMs;

        if (!duplicate) {
            const std::string status = AskStatus(watch);
            if (status.empty()) continue;
            if (status != kIdle) {
                active_.leftIdle = true;
                continue;
            }
        }
        const Finding found = Search(intent, active_, watch);
        if (found.kind != Finding::Kind::Unknown) return Conclude(intent, found, watch);
        if (found.record) reserve = found.record;
    }

    if (reserve) {
        NEUTRAL_REPORT_WARN(kLog, "GetLastResult не відповів; результат - схвалений запис за номером операції, без чека");
        return SsiOutcomeOf(intent, *reserve, active_.ack, {});
    }
    if (watch.Stopped()) return AcquiringOutcome::Unknown("STOPPED");
    const bool silent = !watch.answered || Clock::now() >= watch.silentUntil;
    return AcquiringOutcome::Unknown(silent ? "DISCONNECTED" : "TIMEOUT");
}

AcquiringOutcome EcrSsiJsonDriver::Conclude(const AcquiringIntent& intent, const Finding& found, Watch& watch) {
    switch (found.kind) {
    case Finding::Kind::Record:
        return SsiOutcomeOf(intent, *found.record, active_.ack, found.receiptIsOwn ? OwnReceipt(watch) : std::string{});
    case Finding::Kind::UidTaken:
        return SsiUidTakenOutcome();
    case Finding::Kind::Code:
        return AcquiringOutcome::Unknown({}, SsiCodeResolution(found.code));
    default:   // NotFound
        return AcquiringOutcome::Unknown({}, SsiNotFoundResolution());
    }
}

/// Збій чека результату не псує: він уже відомий.
std::string EcrSsiJsonDriver::OwnReceipt(Watch& watch) {
    try {
        const SsiAskResult reply = Request(watch, "GetLastReceipt");
        if (reply.status == SsiAskStatus::Answer && !reply.response.error) {
            const auto receipt = reply.response.params.find("receipt");
            if (receipt != reply.response.params.end() && receipt->is_string())
                return SsiReceiptToText(receipt->get<std::string>());
        }
        NEUTRAL_REPORT_WARN(kLog, "Чек операції не прочитано");
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_WARN(kLog, std::string("Чек операції не прочитано: ") + e.what());
    }
    return {};
}

// ---- порт: з'ясувати долю ----

std::optional<AcquiringResolution> EcrSsiJsonDriver::TryResolve(const AcquiringQuery& query,
                                                                const AcquiringContext& ctx) {
    // Про операцію знає лише її термінал: на інший не йде нічого, навіть з'єднання.
    if (!query.sameTarget || ctx.StopRequested()) return std::nullopt;

    auto known = trails_.find(query.generation);
    if (known == trails_.end()) {   // стану немає - дозрілість рахуємо від цієї миті
        Trail fresh;
        fresh.target = target_;
        fresh.latest = false;
        fresh.matureAt = Clock::now() + Ms(timings_.maturityMs);
        std::lock_guard<std::mutex> lock(targetMutex_);
        known = trails_.emplace(query.generation, std::move(fresh)).first;
    }
    Trail& trail = known->second;
    const Clock::time_point deadline = Clock::now() + query.limit;
    Watch watch{ ctx, deadline, deadline, /*breakable=*/true, /*single=*/true };
    NoteCommandSession();
    if (!link_.EnsureSession(watch.LeftMs())) return std::nullopt;

    const std::string status = AskStatus(watch);
    if (status.empty()) return std::nullopt;
    if (status != kIdle) {
        if (trail.latest) trail.leftIdle = true;
        return std::nullopt;
    }

    std::optional<AcquiringResolution> resolution;
    const Finding found = Search(query.intent, trail, watch);
    if (found.record) {
        if (found.kind == Finding::Kind::Unknown)
            NEUTRAL_REPORT_WARN(kLog, "GetLastResult не відповів; факти - зі схваленого запису за номером операції");
        resolution = SsiResolutionOf(query.intent, *found.record, trail.ack);
    } else if (found.kind == Finding::Kind::Code) {
        resolution = SsiCodeResolution(found.code);
    } else if (found.kind == Finding::Kind::NotFound
               || found.kind == Finding::Kind::UidTaken) {   // команду не прийнято: операції з нашим номером і методом немає
        resolution = SsiNotFoundResolution();
    }
    if (resolution) {
        std::lock_guard<std::mutex> lock(targetMutex_);
        trails_.erase(known);
    }
    return resolution;
}

void EcrSsiJsonDriver::OnPending(std::uint64_t generation, const AcquiringIntent&) {
    std::lock_guard<std::mutex> lock(targetMutex_);
    trails_.insert_or_assign(generation, active_);
    // Витіснення клас не називає. Тут лише «очікує», тож зайва - найстарша, і саме її він уже забув.
    if (trails_.size() > AcquiringOperation::kRemembered) trails_.erase(trails_.begin());
}

EcrSsiJsonDriver::Finding EcrSsiJsonDriver::Search(const AcquiringIntent& intent, Trail& trail, Watch& watch) {
    const SsiAskResult byUid = Request(watch, "GetResultByUid", { { "transactionUid", Field(intent, "transactionUid") } });
    const SsiAskResult last = Request(watch, "GetLastResult");
    const SsiSearchVerdict verdict = SsiJudgeSearch(intent, byUid, last, trail.ack);
    const Clock::time_point now = Clock::now();

    // Відлік - за вердиктом пари: інакше придатна відповідь одного запиту скидала б його щоразу.
    if (verdict.kind != SsiLookup::NoAnswer && verdict.kind != SsiLookup::Unusable) trail.unusableSince.reset();
    else if (!verdict.code.empty() && !trail.unusableSince) trail.unusableSince = now;
    // E22 доводить, що операція вже була, тож почнеться пізніше нічому.
    const bool mature = trail.ack == SsiAck::Duplicate || trail.leftIdle || now >= trail.matureAt;
    const bool steady = trail.unusableSince && now - *trail.unusableSince >= Ms(timings_.unusableMs);

    Finding found;
    found.record = verdict.record;
    found.receiptIsOwn = verdict.receiptIsOwn;
    found.code = verdict.code;
    switch (verdict.kind) {
    case SsiLookup::Own:
        if (verdict.conflicting)
            NEUTRAL_REPORT_WARN(kLog, "Записи термінала суперечать: один схвалений, другий ні; діє схвалений");
        if (mature || SsiIsSuccess(*verdict.record)) found.kind = Finding::Kind::Record;
        break;
    case SsiLookup::UidTaken:
        found.kind = Finding::Kind::UidTaken;
        break;
    case SsiLookup::None:
        if (mature) found.kind = Finding::Kind::NotFound;
        break;
    case SsiLookup::Unusable:
        if (!mature || !steady) break;
        found.kind = verdict.record ? Finding::Kind::Record : Finding::Kind::Code;
        NEUTRAL_REPORT_WARN(kLog, "Термінал стало дає непридатну відповідь на пошук, код " + verdict.code
                            + (verdict.record ? "; діє власний несхвалений запис" : ""));
        break;
    case SsiLookup::NoAnswer:
        return found;   // record - схвалений запис про запас
    }
    if (found.kind == Finding::Kind::Unknown) found.record.reset();   // незрілий неуспіх - ще не результат
    return found;
}

// ---- запити ----

int EcrSsiJsonDriver::Watch::LeftMs() const {
    const auto left = std::chrono::duration_cast<Ms>((std::min)(deadline, silentUntil) - Clock::now()).count();
    return static_cast<int>((std::max)(left, decltype(left){ 0 }));
}

SsiAskResult EcrSsiJsonDriver::Request(Watch& watch, const std::string& method, const nlohmann::ordered_json& params) {
    const int left = watch.LeftMs();
    if (left <= 0 || watch.Stopped()) return {};
    NoteCommandSession();
    // Непридатна відповідь теж закриває сесію, але термінал живий: решту пари треба дочитати, інакше сталий
    // збій не став би доведеним ніколи, а схвалений запис - прочитаним.
    if (watch.single && !link_.IsChannelOpen() && !watch.answered) return {};

    const Clock::time_point started = Clock::now();
    SsiAskResult reply = link_.Ask(method, params, left);
    NoteCommandSession();
    if (reply.status != SsiAskStatus::NoAnswer) {
        watch.answered = true;
        if (!watch.single) watch.silentUntil = Clock::now() + Ms(timings_.offlineMs);
    } else if (Clock::now() - started < Ms(left)) {
        watch.answered = false;   // запит, обрізаний нашим лімітом, про зв'язок нічого не каже
    }
    return reply;
}

std::string EcrSsiJsonDriver::AskStatus(Watch& watch) {
    const SsiAskResult reply = Request(watch, "GetStatus");
    if (reply.status != SsiAskStatus::Answer || reply.response.error) return {};
    NoteStatus(reply.response.status);
    return reply.response.status;
}

void EcrSsiJsonDriver::NoteStatus(const std::string& status) {
    if (status.size() == 3 && status[0] == 'S' && status[1] == '0' && status[2] >= '0' && status[2] <= '9')
        lastStatus_ = status[2] - '0';
}

void EcrSsiJsonDriver::Pause(const Watch& watch, int ms) const {
    const Clock::time_point until = Clock::now() + Ms((std::min)(ms, watch.LeftMs()));
    while (Clock::now() < until && !watch.Stopped()) {
        const auto left = std::chrono::duration_cast<std::chrono::microseconds>(until - Clock::now());
        std::this_thread::sleep_for((std::clamp)(left, std::chrono::microseconds(0), std::chrono::microseconds(50000)));
    }
}

/// Стара сесія могла ще везти команду, тож дозрілість рахуємо від її закриття. Уже дозріле не «молодшає».
void EcrSsiJsonDriver::NoteCommandSession() {
    if (link_.IsChannelOpen()) return;
    const Clock::time_point now = Clock::now();
    const auto closed = [&](Trail& trail) {
        if (!trail.sessionAlive) return;
        trail.sessionAlive = false;
        if (now < trail.matureAt) trail.matureAt = now + Ms(timings_.maturityMs);
    };
    closed(active_);
    for (auto& known : trails_) closed(known.second);
}

void EcrSsiJsonDriver::NoteNewCommand() {
    for (auto& known : trails_)
        if (known.second.target == target_) known.second.latest = false;
}

AcquiringJudgement EcrSsiJsonDriver::Judge(const AcquiringEvidence& evidence) {
    AcquiringJudgement judgement = SsiJudgementOf(evidence);
    judgement.diagnostic["merchantCheck"] = Describe(evidence.intent, evidence.resolution).merchantCheck;
    return judgement;
}

AcquiringLinkInfo EcrSsiJsonDriver::Describe(const AcquiringIntent& intent, const AcquiringResolution* resolution) {
    AcquiringLinkInfo info;
    info.channelConnected = link_.IsChannelOpen();
    info.linkState = link_.IsClosed() ? "disconnected" : link_.LastAnswered() ? "ready" : "connecting";
    if (resolution && resolution->facts.is_object())
        info.merchantCheck = resolution->facts.value("merchant", std::string{}) == Field(intent, "merchantId") ? "match" : "mismatch";
    return info;
}

// ---- звичайні команди ----

ResultEnvelope EcrSsiJsonDriver::Probe() {
    return op_.RunPlain([this](const AcquiringContext&) -> ResultEnvelope {
        SsiResponse response;
        if (auto failure = AskPlain("PingDevice", response)) return *failure;
        if (auto failure = AskPlain("GetStatus", response)) return *failure;
        if (response.status.empty()) return BadReply();
        NoteStatus(response.status);
        ResultEnvelope env = ResultEnvelope::Ok();
        env.description = "на зв'язку, стан " + response.status;
        return env;
    });
}

ResultEnvelope EcrSsiJsonDriver::TerminalIdentity() {
    return op_.RunPlain([this](const AcquiringContext&) -> ResultEnvelope {
        SsiResponse info;
        if (auto failure = AskPlain("GetTerminalInfo", info)) return *failure;
        std::string serial = Text(info.params, "terminalSerialNumber");   // Android, виміряно
        if (serial.empty()) serial = Text(info.params, "pos_sn");         // Linux (unverified)
        const auto app = info.params.find("currentApp");
        const std::string version = app != info.params.end() ? Text(*app, "versionName") : std::string{};
        return ResultEnvelope::Ok({ { "serialNumber", serial }, { "version", version } });
    });
}

ResultEnvelope EcrSsiJsonDriver::MerchantList() {
    return op_.RunPlain([this](const AcquiringContext&) -> ResultEnvelope {
        SsiResponse response;
        if (auto failure = AskPlain("GetMerchantListDetailed", response)) return *failure;
        const auto list = response.params.find("merchantList");
        if (list == response.params.end() || !list->is_array()) return BadReply();
        nlohmann::json merchants = nlohmann::json::array();
        for (const auto& item : *list) {
            const std::string id = Text(item, "merchantId");
            if (id.empty()) continue;   // без номера мерчанта обрати нічого
            merchants.push_back({ { "merchantId", id }, { "terminalId", Text(item, "terminalId") },
                                  { "merchantName", Text(item, "merchantName") } });
        }
        return ResultEnvelope::Ok({ { "merchants", std::move(merchants) } });
    });
}

ResultEnvelope EcrSsiJsonDriver::Audit() {
    return op_.RunPlain([this](const AcquiringContext& ctx) { return RunAudit(ctx); });
}

/// Чи знаходить термінал операцію за номером після Z-звіту - (unverified). Звірка під невідомою долею однаково йде:
/// чи робити її, вирішує 1С.
AcquiringReply EcrSsiJsonDriver::DayTotals() {
    return op_.RunPlain([this](const AcquiringContext& ctx) { return RunZReport(ctx); });
}

ResultEnvelope EcrSsiJsonDriver::RunAudit(const AcquiringContext& ctx) {
    const ReportRun run = RunReport(ctx, "XReport", timings_.reportMs);
    if (run.failure) return *run.failure;
    if (!run.changed && ctx.StopRequested())
        return ResultEnvelope::Fail("TIMEOUT", "Очікування X-звіту перервано закриттям пристрою");
    if (!run.report) return ResultEnvelope::Fail("TIMEOUT", "X-звіт надіслано, але підсумки не отримано");
    const std::string text = SsiReportTotalsText(*run.report);
    if (text.empty()) return ResultEnvelope::Fail("BAD_RESPONSE", "Термінал не дав підсумків X-звіту");
    if (!run.changed)
        NEUTRAL_REPORT_WARN(kLog, "Відповідь GetLastReport за відведений час не змінилась, підсумки - як є");
    return ResultEnvelope::Ok({ { "receipt", text } });
}

// (unverified) увесь шлях звірки: ZReport у польовому записі не викликався; перевіряється на живому
// терміналі (§5.3.9, B9).
ResultEnvelope EcrSsiJsonDriver::RunZReport(const AcquiringContext& ctx) {
    // Звірка йде в банк, тож звіту чекаємо стільки, скільки фінансову команду.
    const ReportRun run = RunReport(ctx, "ZReport", timings_.operationMs);
    if (run.failure) return run.maybeSent ? ZReportUnknown(*run.failure) : *run.failure;
    if (!run.changed) return ZReportUnknown(ResultEnvelope::Fail("TIMEOUT", ""));   // старий звіт - не доказ звірки

    std::string text;
    const std::optional<SsiAskResult> slip = SendPlain("GetLastReportReceipt");
    if (slip && Succeeded(*slip)) text = SsiReceiptToText(Text(slip->response.params, "receipt"));
    if (text.empty()) text = SsiReportTotalsText(*run.report);
    if (text.empty()) return ZReportUnknown(BadReply());
    return ResultEnvelope::Ok({ { "receipt", text } });
}

EcrSsiJsonDriver::ReportRun EcrSsiJsonDriver::RunReport(const AcquiringContext& ctx, const char* method, int limitMs) {
    ReportRun run;
    run.failure = RefuseReport();
    if (run.failure) return run;
    // Помилка до команди придатна для порівняння, лише коли стала: повторилась. Стала інакше закрила б звіти
    // назавжди, а після тимчасової старий звіт здався б новим, і звірка - успішною.
    std::optional<SsiAskResult> before = SendPlain("GetLastReport");
    std::string firstError;
    if (before && before->response.error) {
        firstError = before->response.errorCode;
        before = SendPlain("GetLastReport");
    }
    if (!before || before->status == SsiAskStatus::NoAnswer) {
        run.failure = NotConnected();
        return run;
    }
    const bool steadyError = before->response.error && before->response.errorCode == firstError && firstError != "E06";
    if (!Succeeded(*before) && !steadyError) {   // порівнювати нового звіту не буде з чим
        run.failure = PlainFailure(*before);
        return run;
    }

    NoteCommandSession();
    const bool connected = link_.EnsureSession();
    NoteNewCommand();   // зайнятий стан під час звіту не доводить, що стартувала попередня оплата
    // Пристрій закривають: команду, яку можна не починати, не шлемо.
    const std::optional<SsiAskResult> sent =
        connected && !ctx.StopRequested() ? SendPlain(method, ReportParams()) : std::nullopt;
    if (!sent) {
        run.failure = NotConnected();
        return run;
    }
    if (!Succeeded(*sent)) {
        run.failure = PlainFailure(*sent);
        run.maybeSent = sent->status == SsiAskStatus::NoAnswer || sent->status == SsiAskStatus::BadResponse;
        return run;
    }
    AwaitReport(ctx, method, limitMs, before->response, run);
    return run;
}

/// Термінал лишається в S00 (виміряно на XReport), тож готовність звіту - лише зміна відповіді GetLastReport.
void EcrSsiJsonDriver::AwaitReport(const AcquiringContext& ctx, const char* method, int limitMs,
                                   const SsiResponse& before, ReportRun& run) {
    const Clock::time_point started = Clock::now();
    Watch watch{ ctx, started + Ms(limitMs), started + Ms(timings_.offlineMs), /*breakable=*/true };
    for (int pause = timings_.firstPollMs;; pause = timings_.pollMs) {
        Pause(watch, pause);
        if (watch.Stopped() || watch.LeftMs() <= 0) return;
        if (!ReadyForReport(AskStatus(watch))) continue;
        const SsiAskResult reply = Request(watch, "GetLastReport");
        // E06 - термінал знову зайнятий і звіту не показав: це ще не новий звіт.
        if (reply.status != SsiAskStatus::Answer || reply.response.errorCode == "E06") continue;

        // Звіт іншого типу зробила інша каса чи сам термінал. Типу немає - досить зміни (unverified).
        const std::string type = Text(reply.response.params, "originalTrnName");
        const bool otherType = !type.empty() && type != method;
        run.report.reset();
        if (!otherType && !reply.response.error) run.report = reply.response.params;
        if (otherType || SameReport(reply.response, before)) continue;
        run.changed = true;
        if (reply.response.error) {
            run.failure = ReportFailed(reply.response);
            run.maybeSent = true;
        }
        return;
    }
}

std::optional<ResultEnvelope> EcrSsiJsonDriver::RefuseReport() {
    const std::optional<SsiAskResult> reply = SendPlain("GetStatus");
    if (!reply || reply->status != SsiAskStatus::Answer) return NotConnected();
    if (reply->response.error) return PlainFailure(*reply);
    const std::string& status = reply->response.status;
    if (status.empty()) return NotConnected();
    NoteStatus(status);
    if (ReadyForReport(status)) return std::nullopt;
    ResultEnvelope busy = ResultEnvelope::Fail("DEVICE_BUSY", "Термінал зайнятий іншою операцією (стан " + status + ")");
    return busy;
}

nlohmann::ordered_json EcrSsiJsonDriver::ReportParams() const {
    return { { "merchantId", Merchant() }, { "isDetailReport", true } };
}

std::optional<SsiAskResult> EcrSsiJsonDriver::SendPlain(const std::string& method, const nlohmann::ordered_json& params) {
    // Сесію, якою пішла ще не з'ясована фінансова команда, звичайна може замінити: її закриття не пропускаємо.
    NoteCommandSession();
    if (!link_.EnsureSession()) return std::nullopt;
    SsiAskResult reply = link_.Send(method, params);
    NoteCommandSession();
    return reply;
}

std::optional<ResultEnvelope> EcrSsiJsonDriver::AskPlain(const std::string& method, SsiResponse& response) {
    std::optional<SsiAskResult> reply = SendPlain(method);
    if (!reply) return NotConnected();
    if (!Succeeded(*reply)) return PlainFailure(*reply);
    response = std::move(reply->response);
    return std::nullopt;
}
