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

std::optional<ResultEnvelope> RefuseInput(const AcquiringIntent& intent) {
    if (intent.method == "Void") {
        if (Field(intent, "invoiceNumber").empty())
            return ResultEnvelope::Fail("BAD_INPUT", "Для скасування потрібен номер чека оплати");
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
} // namespace

EcrSsiJsonDriver::EcrSsiJsonDriver(EcrSsiTimings timings)
    : timings_(timings), link_(timings.link),
      op_(*this, AcquiringLimits{ Ms(timings.gateMs), Ms(timings.inquireMs) }) {}

EcrSsiJsonDriver::~EcrSsiJsonDriver() = default;

// ---- зв'язок ----

ResultEnvelope EcrSsiJsonDriver::Open(const std::string& host, int port) {
    std::string target = "tcp://" + host + ":" + std::to_string(port);
    std::transform(target.begin(), target.end(), target.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    bool answered = false;
    op_.Close([&] {
        CloseLink();
        // Непридатні відповіді рахуємо на одному терміналі: інший свого відліку ще не почав.
        if (target != target_) trail_.unusableSince.reset();
        target_ = target;
        answered = link_.Open(host, port) && link_.Ask("PingDevice").status == SsiAskStatus::Answer;
    });
    if (!answered) return ResultEnvelope::Fail("NOT_CONNECTED", "Термінал не відповідає: " + target);
    return ResultEnvelope::Ok();
}

void EcrSsiJsonDriver::Close() {
    op_.Close([this] { CloseLink(); });
}

void EcrSsiJsonDriver::CloseLink() {
    link_.Close();
    NoteCommandSession();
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

void EcrSsiJsonDriver::SetRequestId(const std::string& id) { op_.SetRequestId(id); }

ResultEnvelope EcrSsiJsonDriver::Purchase(double amount) { return op_.Run(MakeIntent("Purchase", amount)); }

ResultEnvelope EcrSsiJsonDriver::Refund(double amount, const OriginalRef& orig) {
    return op_.Run(MakeIntent("Refund", amount, orig));
}

ResultEnvelope EcrSsiJsonDriver::Void(double amount, const OriginalRef& orig) {
    // До входу в клас: ідентифікатор мусить дістатись відкатному Refund.
    if (orig.invoiceNumber.empty()) return AcquiringUnsupported("Скасування без номера чека");
    return op_.Run(MakeIntent("Void", amount, orig));
}

ResultEnvelope EcrSsiJsonDriver::CancelByReceipt(const std::string& invoiceNumber) {
    OriginalRef orig;
    orig.invoiceNumber = invoiceNumber;
    AcquiringIntent intent = MakeIntent("Void", 0.0, orig);
    intent.fields["transactionUid"] = NewUid();   // готовий номер каже Perform не брати ідентифікатора каси
    return op_.Run(std::move(intent));
}

bool EcrSsiJsonDriver::StartPurchase(double amount) { return op_.Start(MakeIntent("Purchase", amount)); }

bool EcrSsiJsonDriver::StartRefund(double amount, const OriginalRef& orig) {
    return op_.Start(MakeIntent("Refund", amount, orig));
}

void EcrSsiJsonDriver::CancelOperation() { op_.Cancel(); }
JobState EcrSsiJsonDriver::OperationState() const { return op_.State(); }
bool EcrSsiJsonDriver::TryGetOperationResult(ResultEnvelope& out) const { return op_.TryGetResult(out); }
ResultEnvelope EcrSsiJsonDriver::InquireLastOutcome() { return op_.Inquire(); }

// ---- порт: провести команду ----

std::string EcrSsiJsonDriver::TargetKey() { return target_; }

AcquiringOutcome EcrSsiJsonDriver::Perform(AcquiringIntent& intent, AcquiringContext& ctx) {
    trail_ = Trail{};
    const bool ownUid = !Field(intent, "transactionUid").empty();
    if (ownUid) intent.requestId.clear();
    if (auto refusal = RefuseInput(intent)) return AcquiringOutcome::Known(std::move(*refusal));

    const Clock::time_point started = Clock::now();
    Watch watch{ ctx, started + Ms(timings_.operationMs), started + Ms(timings_.offlineMs) };
    const std::string status = AskStatus(watch);
    if (status.empty()) return AcquiringOutcome::Known(NotConnected());
    if (status != kIdle) {
        ResultEnvelope busy = ResultEnvelope::Fail("DEVICE_BUSY", "Термінал зайнятий іншою операцією (стан " + status + ")");
        busy.source = "terminal";
        return AcquiringOutcome::Known(std::move(busy));
    }

    if (!ownUid) {
        const bool usable = IsUsableUid(intent.requestId);
        if (!usable && !intent.requestId.empty())
            NEUTRAL_REPORT_WARN(kLog, "Ідентифікатор запиту каси непридатний як номер операції, згенеровано новий");
        intent.fields["transactionUid"] = usable ? intent.requestId : NewUid();
    }
    trail_.uid = Field(intent, "transactionUid");
    const nlohmann::ordered_json params = CommandParams(intent);

    const bool connected = link_.EnsureSession();
    const int left = watch.LeftMs();
    // Зупинка до відправки - звичайна відмова: інакше Close чекав би операцію, яку можна було не починати.
    if (!connected || left <= 0 || ctx.StopRequested()) return AcquiringOutcome::Known(NotConnected());

    NEUTRAL_REPORT_INFO(kLog, "Команда " + intent.method + ", сума " + intent.amount + ", номер операції " + trail_.uid);
    trail_.sessionAlive = true;
    trail_.matureAt = Clock::now() + Ms(timings_.maturityMs);
    ctx.OnWire();
    const SsiAskResult reply = link_.Send(intent.method, params, left);
    // Відправка - десь до цієї миті; помилка в пізній бік безпечна.
    trail_.matureAt = Clock::now() + Ms(timings_.maturityMs);
    NoteCommandSession();
    watch.answered = reply.status != SsiAskStatus::NoAnswer;
    if (watch.answered) watch.silentUntil = Clock::now() + Ms(timings_.offlineMs);

    SsiAckVerdict verdict = SsiClassifyAck(reply);
    trail_.ack = verdict.ack;
    if (verdict.ack == SsiAck::Rejected) return AcquiringOutcome::Known(std::move(verdict.envelope));
    if (verdict.ack == SsiAck::Accepted && intent.method != "Purchase")
        NEUTRAL_REPORT_INFO(kLog, "Прикладіть картку покупця до термінала");
    return Await(intent, watch);
}

AcquiringOutcome EcrSsiJsonDriver::Await(const AcquiringIntent& intent, Watch& watch) {
    const bool duplicate = trail_.ack == SsiAck::Duplicate;   // операція вже була: спокою не чекаємо
    std::optional<SsiResponse> reserve;
    bool interrupted = false;
    int pause = duplicate ? 0 : timings_.firstPollMs;
    for (;;) {
        Pause(watch, watch.answered ? pause : timings_.reconnectMs);
        if (watch.Stopped() || watch.LeftMs() <= 0) break;
        pause = timings_.pollMs;

        if (!duplicate) {
            const std::string status = AskStatus(watch);
            if (status.empty()) continue;
            if (status != kIdle) {
                trail_.leftIdle = true;
                if (!interrupted && watch.ctx.CancelRequested() && SsiCanInterrupt(status))
                    interrupted = Request(watch, "Interrupt").status != SsiAskStatus::NoAnswer;
                continue;
            }
        }
        const Finding found = Search(intent, watch);
        if (found.kind != Finding::Kind::Unknown) return Conclude(intent, found, watch);
        if (found.record) reserve = found.record;
    }

    if (reserve) {
        NEUTRAL_REPORT_WARN(kLog, "GetLastResult не відповів; результат - схвалений запис за номером операції, без чека");
        return SsiOutcomeOf(intent, *reserve, trail_.ack, {});
    }
    if (watch.Stopped()) return AcquiringOutcome::Unknown("STOPPED");
    const bool silent = !watch.answered || Clock::now() >= watch.silentUntil;
    return AcquiringOutcome::Unknown(silent ? "DISCONNECTED" : "TIMEOUT");
}

AcquiringOutcome EcrSsiJsonDriver::Conclude(const AcquiringIntent& intent, const Finding& found, Watch& watch) {
    switch (found.kind) {
    case Finding::Kind::Record:
        return SsiOutcomeOf(intent, *found.record, trail_.ack, found.receiptIsOwn ? OwnReceipt(watch) : std::string{});
    case Finding::Kind::UidTaken:
        return SsiUidTakenOutcome();
    case Finding::Kind::Code:
        return AcquiringOutcome::Unknown({}, SsiCodeResolution(found.code));
    default:   // NotFound; ціль та сама: слот тримає ця операція
        return AcquiringOutcome::Unknown({}, SsiNotFoundResolution(/*sameTarget=*/true));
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
    const std::string uid = Field(query.intent, "transactionUid");
    if (trail_.uid != uid) {   // стан чужої операції не застосовуємо: дозрілість рахуємо заново
        trail_ = Trail{};
        trail_.uid = uid;
        trail_.matureAt = Clock::now() + Ms(timings_.maturityMs);
    }
    if (ctx.StopRequested()) return std::nullopt;

    const Clock::time_point started = Clock::now();
    NoteCommandSession();
    if (!link_.EnsureSession()) return std::nullopt;
    // Ліміт - на запити; гейт обмежує ще й усе разом зі з'єднанням, для Inquire ця межа недосяжна.
    const Clock::time_point deadline = (std::min)(Clock::now() + query.limit, started + Ms(timings_.gateMs));
    Watch watch{ ctx, deadline, deadline, /*single=*/true };

    const std::string status = AskStatus(watch);
    if (status.empty()) return std::nullopt;
    if (status != kIdle) {
        if (query.sameTarget) trail_.leftIdle = true;   // стан іншого термінала про нашу команду не каже нічого
        return std::nullopt;
    }

    const Finding found = Search(query.intent, watch);
    if (found.record) {
        if (found.kind == Finding::Kind::Unknown)
            NEUTRAL_REPORT_WARN(kLog, "GetLastResult не відповів; факти - зі схваленого запису за номером операції");
        return SsiResolutionOf(query.intent, *found.record, trail_.ack);
    }
    switch (found.kind) {
    case Finding::Kind::Code:
        return SsiCodeResolution(found.code);
    case Finding::Kind::NotFound:
    case Finding::Kind::UidTaken:   // команду не прийнято: операції з нашим номером і методом немає
        return SsiNotFoundResolution(query.sameTarget);
    default:
        return std::nullopt;
    }
}

EcrSsiJsonDriver::Finding EcrSsiJsonDriver::Search(const AcquiringIntent& intent, Watch& watch) {
    const SsiAskResult byUid = Request(watch, "GetResultByUid", { { "transactionUid", trail_.uid } });
    const SsiAskResult last = Request(watch, "GetLastResult");
    const SsiSearchVerdict verdict = SsiJudgeSearch(intent, byUid, last, trail_.ack);
    const Clock::time_point now = Clock::now();

    // Відлік - за вердиктом пари: інакше придатна відповідь одного запиту скидала б його щоразу.
    if (verdict.kind != SsiLookup::NoAnswer && verdict.kind != SsiLookup::Unusable) trail_.unusableSince.reset();
    else if (!verdict.code.empty() && !trail_.unusableSince) trail_.unusableSince = now;
    // E22 доводить, що операція вже була, тож почнеться пізніше нічому.
    const bool mature = trail_.ack == SsiAck::Duplicate || trail_.leftIdle || now >= trail_.matureAt;
    const bool steady = trail_.unusableSince && now - *trail_.unusableSince >= Ms(timings_.unusableMs);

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
    if (watch.single && !link_.IsChannelOpen()) return {};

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
    const std::string& status = reply.response.status;
    if (status.size() == 3 && status[0] == 'S' && status[1] == '0' && status[2] >= '0' && status[2] <= '9')
        lastStatus_ = status[2] - '0';
    return status;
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
    if (!trail_.sessionAlive || link_.IsChannelOpen()) return;
    trail_.sessionAlive = false;
    const Clock::time_point now = Clock::now();
    if (now < trail_.matureAt) trail_.matureAt = now + Ms(timings_.maturityMs);
}

AcquiringLinkInfo EcrSsiJsonDriver::Describe(const AcquiringIntent&, const AcquiringResolution* resolution) {
    AcquiringLinkInfo info;
    info.channelConnected = link_.IsChannelOpen();
    info.linkState = link_.IsClosed() ? "disconnected" : link_.LastAnswered() ? "ready" : "connecting";
    if (resolution && resolution->facts.is_object())
        info.merchantCheck = resolution->facts.value("merchant", std::string{}) == Merchant() ? "match" : "mismatch";
    return info;
}

std::string EcrSsiJsonDriver::GateText(const AcquiringIntent& intent, const AcquiringResolution* resolution) {
    return SsiGateText(intent, resolution);
}
