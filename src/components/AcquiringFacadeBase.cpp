#include "../core/pch.h"
#include "AcquiringFacadeBase.h"
#include "../helpers/ServiceTools.h"
#include "../platform/MoneyFormat.h"
#include "../drivers/AcquiringFields.h"
#include "../drivers/AcquiringReference.h"
#include <cmath>
#include <utility>

namespace {
/// Відмова фасаду до дроту. Відповідь без вердикту - review, тож rejected треба назвати явно.
AcquiringReply Refused(ResultEnvelope envelope) {
    AcquiringReply reply = std::move(envelope);
    reply.judgement.verdict = AcquiringVerdict::Rejected;
    reply.judgement.description = reply.description;
    return reply;
}

double Hryvnias(long long kopecks) { return static_cast<double>(kopecks) / 100.0; }

const char* VerdictName(AcquiringVerdict verdict) {
    switch (verdict) {
        case AcquiringVerdict::Approved: return "approved";
        case AcquiringVerdict::Rejected: return "rejected";
        case AcquiringVerdict::Pending:  return "pending";
        default:                         return "review";
    }
}

/// Підсумок операції без previous (спека стандарту §5.2.2). У журнал не писати: тут reference і текст чека.
nlohmann::json SummaryJson(const AcquiringRecord& record, const std::string& protocol) {
    if (record.repeatRefusal)
        return { { "status", "error" }, { "requestId", record.requestId }, { "description", *record.repeatRefusal } };

    const auto money = [](const std::optional<long long>& kopecks) {
        return kopecks ? nlohmann::json(Hryvnias(*kopecks)) : nlohmann::json(nullptr);
    };
    const AcquiringJudgement& j = record.judgement;
    nlohmann::json diagnostic = j.diagnostic.is_object() ? j.diagnostic : nlohmann::json::object();
    if (!record.category.empty()) {
        diagnostic["category"] = record.category;
        diagnostic["code"] = record.number;
    }
    if (!record.reason.empty()) diagnostic["reason"] = record.reason;
    // Поки доля невідома, повертати нема чого; відмовлена й скасована оплата теж.
    const bool refundable = record.operation == "sale"
        && (j.verdict == AcquiringVerdict::Approved || j.verdict == AcquiringVerdict::Review);
    return {
        { "status", "found" },
        { "requestId", record.requestId },
        { "verdict", VerdictName(j.verdict) },
        { "cashierMayConfirm", j.cashierMayConfirm && j.verdict == AcquiringVerdict::Review },
        { "description", j.description },
        { "operation", record.operation },
        { "requestedAmount", money(record.requested) },
        { "amount", money(j.amount) },
        { "rrn", j.rrn },
        { "approvalCode", j.approvalCode },
        { "invoiceNumber", j.invoiceNumber },
        { "pan", j.pan },
        { "dateTime", j.dateTime },
        { "terminalId", j.terminalId },
        { "merchantId", j.merchantId },
        { "receiptText", j.receiptText },
        { "reference", refundable ? AcquiringEncodeReference(protocol, j.reference) : std::string() },
        { "diagnostic", std::move(diagnostic) }
    };
}

constexpr const char* kOperatorAdvice = "перевірте операцію на терміналі, не повторюйте";
}

AcquiringFacadeBase::AcquiringFacadeBase() = default;

AcquiringFacadeBase::~AcquiringFacadeBase() {
    if (driver_) driver_->Close();
}

IAcquiringDriver& AcquiringFacadeBase::Driver() const {
    if (!driver_) driver_ = MakeDriver();
    return *driver_;
}

ResultEnvelope AcquiringFacadeBase::Unsupported(const std::string& method) {
    return AcquiringUnsupported(method);
}

// ---------------------------- операції ----------------------------

// Конверт 22/23/24 (docs/architecture/bpo-contract.md §4.3): source bank, deviceCode - код відповіді, з якої все
// почалося; результат скасування - у тексті й у машинному полі cancelCode.
// Машинні поля кладуться в payload, звідки їх бере BpoFacadeBase::SetErrorFromEnv.
ResultEnvelope AcquiringFacadeBase::PartialEnvelope(const char* category, const std::string& text,
                                                    const AcquiringReply& answer, double amount,
                                                    const std::string& cancelCode) {
    std::string requested = PayloadStr(answer, "requestedAmount");
    if (requested.empty()) requested = MoneyToString(amount);
    ResultEnvelope env = ResultEnvelope::Fail(category, text);
    env.source = "bank";
    env.deviceCode = answer.deviceCode;
    env.payload = nlohmann::json{
        {"invoiceNumber",   AcquiringTrim(PayloadStr(answer, "invoiceNumber"))},
        {"rrn",             PayloadStr(answer, "rrn")},
        {"approvedAmount",  ActualAmount(answer)},
        {"requestedAmount", requested},
        {"cancelCode",      cancelCode}};
    return env;
}

/// Нерозібрана сума - словами термінала, і раніше за payload: число JSON PayloadStr округлив би (100.504 -> "100.50").
/// approvedAmount - сума в PARTIAL_APPROVED; за інших успіхів вона з вердикту.
std::string AcquiringFacadeBase::ActualAmount(const AcquiringReply& answer) {
    if (!answer.judgement.amountText.empty()) return answer.judgement.amountText;
    const std::string approved = PayloadStr(answer, "approvedAmount");
    if (!approved.empty()) return approved;
    if (answer.judgement.amount) return MoneyToString(Hryvnias(*answer.judgement.amount));
    return PayloadStr(answer, "amount");
}

/// Відповідь складеної команди: конверт новий, а вердикт і поля - самої оплати чи повернення (review).
static AcquiringReply Composed(const AcquiringReply& payment, ResultEnvelope envelope) {
    AcquiringReply reply = std::move(envelope);
    reply.judgement = payment.judgement;
    reply.judgement.description = reply.description;
    return reply;
}

AcquiringReply AcquiringFacadeBase::CancelPartialApproval(const AcquiringReply& payment, double amount) {
    const std::string invoice = AcquiringTrim(PayloadStr(payment, "invoiceNumber"));
    const std::string what = "Банк провів оплату на " + AcquiringAmountsText(payment.judgement);

    // Одна спроба скасування за команду: повторного CancelByReceipt тут немає за побудовою.
    // Порожній номер чека - скасувати нема за чим, на дріт не йдемо (рядок 23 таксономії).
    AcquiringReply cancel;
    if (invoice.empty()) {
        cancel = ResultEnvelope::Fail("BAD_INPUT", "Термінал не повернув номера чека оплати");
    } else {
        try { cancel = Driver().CancelByReceipt(invoice, PayloadStr(payment, "rrn")); }
        catch (const std::exception& e) {
            // Виняток міг вилетіти вже після дроту - доля скасування невідома (рядок 24).
            cancel = ResultEnvelope::Fail("EXCEPTION", e.what());
        }
        memory_.Observe(cancel);
    }
    // Чим скінчилось скасування: у підсумок оплати за всіх чисел 22-24.
    const auto note = [&cancel](AcquiringReply& reply) {
        reply.judgement.diagnostic["cancelCode"] = cancel.code;
        const std::string reason = AcquiringOutcomeReason(cancel);
        if (!reason.empty()) reply.judgement.diagnostic["reason"] = reason;
    };

    if (cancel.ok && cancel.code == "OK") {
        AcquiringReply reply = Composed(payment, PartialEnvelope("PARTIAL_REVERSED",
            what + ", операцію скасовано. Оберіть інший спосіб оплати", payment, amount, cancel.code));
        AcquiringSettleReversal(reply.judgement, AcquiringVerdict::Approved);
        reply.judgement.description = reply.description;
        note(reply);
        return reply;
    }

    // Рядок 23: термінал ОДНОЗНАЧНО відмовив у скасуванні або скасування неможливе до дроту.
    // BANK_DECLINED з protocolViolation (відмова при error:false) однозначним не є - рядок 24.
    const bool declinedClean = cancel.code == "BANK_DECLINED"
        && !(cancel.payload.is_object() && cancel.payload.value("protocolViolation", false));
    const bool notReversed = declinedClean || cancel.code == "CANCELLED_ON_TERMINAL"
        || cancel.code == "BAD_INPUT" || cancel.code == "UNSUPPORTED";
    if (notReversed) {
        const std::string why = cancel.deviceCode.empty() ? cancel.code : cancel.deviceCode;
        const bool silent = invoice.empty() && !payment.judgement.amount && payment.judgement.amountText.empty();
        const std::string text = silent
            ? what + ", номера чека немає. Перевірте операцію на терміналі, НЕ повторюйте оплату карткою. "
                     "Термінал має надсилати касі повні дані, це налаштовує банк"
            : what + ", скасувати не вдалося (чек " + invoice + ", код " + why
                + "). Розберіть операцію вручну, НЕ повторюйте оплату карткою";
        REPORT_ERROR(text);
        AcquiringReply reply = Composed(payment, PartialEnvelope("PARTIAL_NOT_REVERSED", text, payment, amount, cancel.code));
        note(reply);
        return reply;
    }

    // Рядок 24: відповіді немає або вона не виключає, що скасування пройшло.
    const std::string text = what + ", результат скасування невідомий (чек " + invoice
        + "). Перевірте останній чек на терміналі, НЕ повторюйте оплату карткою";
    REPORT_ERROR(text + " (результат скасування: " + cancel.code + ")");
    AcquiringReply reply = Composed(payment, PartialEnvelope("PARTIAL_REVERSAL_UNKNOWN", text, payment, amount, cancel.code));
    // Скасування йде без ідентифікатора каси, тож зв'язати його знімок з оплатою можна лише зараз. Під гейтом знімок
    // чужий: про наше скасування він не каже нічого.
    if (cancel.generation != 0 && !cancel.marks.heldByGate) {
        reply.generation = cancel.generation;
        AcquiringSettleReversal(reply.judgement, cancel.judgement.verdict);
    }
    note(reply);
    return reply;
}

AcquiringReply AcquiringFacadeBase::NotReversible(const AcquiringReply& answer, double amount) {
    const bool cancel = answer.judgement.operation == "void";   // що пішло на дріт: скасування поверненням тут - refund
    const std::string invoice = AcquiringTrim(PayloadStr(answer, "invoiceNumber"));
    const std::string text = (cancel ? "Скасовано " : "Повернено ") + AcquiringAmountsText(answer.judgement)
        + (invoice.empty() ? std::string{} : " (чек " + invoice + ")") + ", розберіть вручну, НЕ повторюйте "
        + (cancel ? "скасування" : "повернення");
    REPORT_ERROR(text);
    return Composed(answer, PartialEnvelope("PARTIAL_NOT_REVERSED", text, answer, amount, std::string()));
}

AcquiringReply AcquiringFacadeBase::RunPurchase(double amount) {
    try {
        AcquiringReply env = Driver().Purchase(amount);
        // Адаптер ловить власні винятки в EXCEPTION-конверт (щоб не впасти повз
        // ResultEnvelope), але сам не реєструє помилку для 1С — це робимо тут,
        // так само, як робив REPORT_ERROR до рефакторингу на IAcquiringDriver.
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        // ⚠️ Оплату на іншу суму, хоч яким кодом її схвалено, БПО-фасад успіхом НЕ віддає: штатний БПО фактичну суму до
        // чека не доносить, і «успіх + фактична сума» дав би чек на Y при списаних X (docs/architecture/bpo-contract.md §4.3).
        // Тому - автоскасування й 22/23/24. JSON-API (НачатьОплату) нічого не скасовує: він віддає ok:false,
        // PARTIAL_APPROVED (docs/architecture/ecrprivatjson.md §6.8).
        if (AcquiringChargedOtherAmount(env)) return CancelPartialApproval(env, amount);
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка ОплатитьПлатежнойКартой: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

AcquiringReply AcquiringFacadeBase::RunRefund(double amount, const OriginalRef& orig) {
    try {
        AcquiringReply env = Driver().Refund(amount, orig);
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        // Повернення на іншу суму скасовувати не можна - 23 (docs/architecture/bpo-contract.md §4.3). Сюди ж
        // приходить відкат «Отмена» -> Refund (RunVoid), тож обидва шляхи покриті однією гілкою, а лямбди
        // ревізійних фасадів не чіпаються.
        if (AcquiringChargedOtherAmount(env)) return NotReversible(env, amount);
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка ВернутьПлатежПоПлатежнойКарте: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

AcquiringReply AcquiringFacadeBase::RunVoid(double amount, const OriginalRef& orig) {
    // Є власна операція скасування — вона й правильна.
    AcquiringReply env = Driver().Void(amount, orig);
    // ⚠️⚠️ ВІДКАТ НА ПОВЕРНЕННЯ — ТІЛЬКИ при UNSUPPORTED. Це про гроші.
    // TIMEOUT/DISCONNECTED/DESYNC/SEND_FAILED означають «НЕВІДОМО, чи виконалось»:
    // термінал МІГ скасувати операцію, а ми просто не отримали відповіді. Відкат на
    // Refund після такого зрушив би гроші ДВІЧІ. UNSUPPORTED — єдина відповідь, що
    // гарантує: команда термінала не досягла й нічого не сталося.
    // Під тестом: TestVoidFallbackOnlyOnUnsupported у ecr_privatjson_selftest.
    if (env.code != "UNSUPPORTED") return AcquiringChargedOtherAmount(env) ? NotReversible(env, amount) : env;

    if (!VoidAsRefundEnabled())
        return Refused(Unsupported("ОтменитьПлатежПоПлатежнойКарте"));
    // Скасування посилається на конкретну оплату: без RRN повернення пішло б «ні за чим».
    if (orig.rrn.empty())
        return Refused(ResultEnvelope::Fail("BAD_INPUT",
            "Скасування виконується поверненням за RRN, але СсылочныйНомер порожній"));
    REPORT_INFO("Скасування виконується поверненням (VoidAsRefund), RRN " + orig.rrn);
    return RunRefund(amount, orig);
}

// ---------------------------- вхід платіжної команди ----------------------------

bool AcquiringFacadeBase::RunPayment(const PaymentCommand& command, const FillOut& fillOut) {
    const SetterRef fromSetter = TakeOriginalRef();
    const std::string requestId = TakeRequestId();

    // Повтор не відкриває запису: інакше відмова прикрила б операцію, що могла рухати гроші, і третя команда з тим
    // самим номером пішла б на дріт (§5.2.5).
    const AcquiringMemory::Ptr known = memory_.Find(requestId);
    const bool repeated = known && known->ForbidsRepeat();
    const char* const operation = command.kind == PaymentCommand::Kind::Refund ? "refund"
                                : command.kind == PaymentCommand::Kind::Void   ? "void" : "sale";
    const std::optional<long long> requested = command.amount ? std::make_optional(std::llround(*command.amount * 100.0)) : std::nullopt;
    const AcquiringMemory::Ptr record = repeated ? nullptr : memory_.Open(requestId, operation, requested);

    AcquiringReply reply;
    try {
        reply = ConductPayment(command, fromSetter, requestId, repeated);
    } catch (const std::exception& e) {
        // Чи дійшла команда до термінала, звідси не видно: вердикт лишається review.
        REPORT_ERROR(std::string("Помилка платіжної команди: ") + e.what());
        reply = ResultEnvelope::Fail("EXCEPTION", e.what());
    } catch (...) {
        REPORT_ERROR("Помилка платіжної команди: невідомий виняток");
        reply = ResultEnvelope::Fail("EXCEPTION", "Невідомий виняток");
    }

    memory_.Observe(reply);
    ExplainHeldReversal(reply, "Нову команду не виконано", "повторіть команду");
    // Лише відмова самого класу, після гейта: повтор, зупинений раніше, про першу операцію нічого не каже.
    if (repeated && reply.marks.repeatRefused) known->repeatRefusal = reply.description;
    if (!ConcludePayment(command, reply, record)) return false;
    fillOut(reply);
    return true;
}

AcquiringReply AcquiringFacadeBase::ConductPayment(const PaymentCommand& command, const SetterRef& fromSetter,
                                                   const std::string& requestId, bool repeated) {
    using Kind = PaymentCommand::Kind;
    if (!CheckDeviceId(command.deviceId)) return RefusedByLastError();
    if (command.kind == Kind::SaleWithCash) return Refused(Unsupported("ОплатитьПлатежнойКартойCВыдачейНаличных"));
    if (!command.originalAmount) return Refused(ResultEnvelope::Fail("BAD_INPUT", "СуммаОригинальнойОперации має бути числом"));
    // Конфігурація мала б відсіяти часткове скасування ДО драйвера за прапорцем PartialCancellation, але якщо
    // виклик усе-таки дійшов (інша гілка, інша збірка) - відмовляємо явно, а не скасовуємо на іншу суму.
    if (*command.originalAmount > 0.0 && !Capabilities().partialCancellation)
        return Refused(Unsupported("Часткове скасування"));
    if (!AcceptAmount(command.amount)) return RefusedByLastError();
    // Одна перевірка для власного скасування й відкату на повернення; решту сум судить драйвер.
    if (command.kind == Kind::Void && std::llround(*command.amount * 100.0) <= 0)
        return Refused(ResultEnvelope::Fail("BAD_INPUT", "Некоректна сума операції"));
    OriginalRef orig;
    if (command.kind != Kind::Sale && !ResolveOriginalRef(command.kind, fromSetter, command.original, orig))
        return RefusedByLastError();

    const RequestIdGuard guard(Driver(), requestId, repeated);
    if (command.kind == Kind::Refund) return RunRefund(*command.amount, orig);
    if (command.kind == Kind::Void) return RunVoid(*command.amount, orig);
    return RunPurchase(*command.amount);
}

bool AcquiringFacadeBase::ConcludePayment(const PaymentCommand& command, const AcquiringReply& reply,
                                          const AcquiringMemory::Ptr& record) {
    const bool held = reply.marks.heldByGate;
    AcquiringJudgement judgement;
    if (held) {   // вердикт у відповіді - про ПОПЕРЕДНЮ операцію; сама команда на дріт не пішла
        judgement.verdict = AcquiringVerdict::Rejected;
        judgement.description = reply.description;
    } else {
        judgement = reply.judgement;
    }

    bool done = false;
    if (reply.ok && reply.code != "PARTIAL_APPROVED" && judgement.verdict != AcquiringVerdict::Approved) {
        // Гроші рухались, але це не та операція, яку просила 1С: Истина закрила б чек на запитану суму (§5.1.1 п. 6).
        if (judgement.description.empty())
            judgement.description = std::string("Термінал провів операцію, але її не підтверджено; ") + kOperatorAdvice;
        REPORT_ERROR(judgement.description);
        SetErrorFromEnv(PartialEnvelope("PARTIAL_NOT_REVERSED", judgement.description, reply, command.amount.value_or(0.0), std::string()));
    } else {
        done = MapEnvToBool(reply);
    }

    if (record) {
        if (judgement.description.empty()) {
            judgement.description = LastErrorText();
            if (judgement.verdict == AcquiringVerdict::Review)
                judgement.description += (judgement.description.empty() ? "" : "; ") + std::string(kOperatorAdvice);
        }
        if (judgement.reversal == AcquiringReversal::Pending) {
            record->reversalAmounts = AcquiringAmountsText(judgement);
            record->reversalInvoice = judgement.invoiceNumber;
        }
        record->judgement = std::move(judgement);
        record->number = LastErrorCode();
        const std::string category = CodeName(record->number);
        record->category = category.empty() ? reply.code : category;
        if (held) {
            record->previous = memory_.HolderOf(reply);
        } else {
            record->generation = reply.generation;
            record->reason = AcquiringOutcomeReason(reply);
        }
        memory_.Close(record);
    }
    return done;
}

void AcquiringFacadeBase::ExplainHeldReversal(AcquiringReply& reply, const char* notDone, const char* retry) const {
    if (!reply.marks.heldByGate) return;
    const AcquiringMemory::Ptr payment = memory_.HolderOf(reply);
    if (payment->reversalAmounts.empty()) return;
    std::string text = "Попередню оплату проведено на " + payment->reversalAmounts;
    if (payment->judgement.verdict == AcquiringVerdict::Pending)
        text += std::string(", результат скасування ще з'ясовується. ") + notDone + ", НЕ повторюйте оплату карткою";
    else if (payment->judgement.reversal == AcquiringReversal::Done)
        text += std::string(", її скасовано. ") + notDone + ", " + retry;
    else
        text += ", скасування не підтверджено (чек " + payment->reversalInvoice + "). " + notDone
            + ". Розберіть попередню операцію вручну, НЕ повторюйте оплату карткою";
    reply.description = std::move(text);
}

bool AcquiringFacadeBase::AcceptAmount(const std::optional<double>& amount) {
    const std::optional<ResultEnvelope> refused = amount ? AcquiringRefuseFraction(*amount)
        : std::make_optional(ResultEnvelope::Fail("BAD_INPUT", "Суму операції не передано числом"));
    if (refused) SetErrorFromEnv(*refused);
    return !refused;
}

AcquiringReply AcquiringFacadeBase::RefusedByLastError() const {
    return Refused(ResultEnvelope::Fail(CodeName(LastErrorCode()), LastErrorText()));
}

// ---------------------------- підсумок операції ----------------------------

std::string AcquiringFacadeBase::OperationSummary(const std::string& requestId) {
    nlohmann::json summary;
    try {
        const AcquiringMemory::Ptr record = memory_.Find(requestId);
        if (requestId.empty()) {
            summary = { { "status", "error" }, { "requestId", "" }, { "description", "Не передано ИдентификаторЗапроса" } };
        } else if (!record) {
            summary = { { "status", "unknown_request" }, { "requestId", requestId } };
        } else {
            RefreshPending(*record);
            if (record->previous) RefreshPending(*record->previous);
            const std::string protocol = Driver().ReferenceProtocol();
            summary = SummaryJson(*record, protocol);
            if (!record->repeatRefusal)
                summary["previous"] = record->previous ? SummaryJson(*record->previous, protocol) : nlohmann::json(nullptr);
        }
        return summary.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (const std::exception& e) {
        // Не REPORT_ERROR: він показав би 1С помилку, а метод її не має.
        REPORT_WARN(std::string("Підсумок операції не складено: ") + e.what());
    } catch (...) {
        REPORT_WARN("Підсумок операції не складено");
    }
    return R"({"status":"error","requestId":"","description":"Внутрішній збій компоненти, підсумку операції немає"})";
}

void AcquiringFacadeBase::RefreshPending(AcquiringRecord& record) {
    if (record.judgement.verdict != AcquiringVerdict::Pending) return;
    try {
        // Лише за поколінням: звичайний Inquire віддав би касі чужий незабраний результат і зняв би гейт.
        const std::optional<AcquiringReply> reply = Driver().InquireOutcomeOf(record.generation);
        if (reply) {
            memory_.Observe(*reply);   // виняток адаптера покоління не має, і запис лишається pending
            return;
        }
        if (record.judgement.reversal == AcquiringReversal::Pending) {
            AcquiringSettleReversal(record.judgement, AcquiringVerdict::Review);
        } else {
            record.judgement.verdict = AcquiringVerdict::Review;
            record.judgement.description = std::string("Результат операції вже не з'ясувати; ") + kOperatorAdvice;
        }
        REPORT_WARN("Знімок операції замінено іншим, долі не з'ясовано: ідентифікатор запиту " + record.requestId);
    } catch (const std::exception& e) {
        REPORT_WARN(std::string("Долю операції не з'ясовано: ") + e.what());
    }
}

// ---------------------------- значення сеттерів ----------------------------

AcquiringFacadeBase::SetterRef AcquiringFacadeBase::TakeOriginalRef() {
    return std::exchange(pendingOriginalRef_, SetterRef{});
}

std::string AcquiringFacadeBase::TakeRequestId() { return std::exchange(pendingRequestId_, std::string{}); }

std::string AcquiringFacadeBase::ReadReference(PaymentCommand::Kind kind, const SetterRef& fromSetter,
                                               OriginalRef& out) const {
    using Status = AcquiringDecodedReference::Status;
    if (fromSetter.unreadable) return "Реквізити вихідної операції передано з помилкою, операцію виконати не можна";
    const AcquiringDecodedReference decoded = AcquiringDecodeReference(fromSetter.reference);
    if (decoded.status == Status::Empty) return {};
    if (decoded.status == Status::NewerVersion)
        return "Посилання на вихідну оплату створено новішою версією компоненти. Оновіть компоненту на цій касі";
    if (decoded.status != Status::Usable)
        return "Посилання на вихідну оплату пошкоджене, за ним операцію виконати не можна";
    if (decoded.protocol != Driver().ReferenceProtocol())
        return "Вихідну оплату проведено через термінал іншого банку. Оберіть термінал, яким її проводили";

    // Номер чека діє лише на своєму терміналі: на чужому він скасував би іншу оплату. Повернення йде не за ним.
    if (kind == PaymentCommand::Kind::Void && !decoded.requisites.terminalId.empty()) {
        const std::string connected = AcquiringTrim(Capabilities().terminalId);
        if (connected.empty())
            return "Підключений термінал не назвав свого номера, і не доведено, що оплату проведено на ньому. "
                   "Оформіть повернення";
        if (connected != AcquiringTrim(decoded.requisites.terminalId))
            return "Вихідну оплату проведено на іншому терміналі. Скасуйте її на ньому або оформіть повернення";
    }
    out = { decoded.requisites.rrn, decoded.requisites.approvalCode, decoded.requisites.invoiceNumber };
    return {};
}

bool AcquiringFacadeBase::ResolveOriginalRef(PaymentCommand::Kind kind, const SetterRef& fromSetter,
                                             OriginalRef fromCommand, OriginalRef& out) {
    OriginalRef fromReference;
    std::string refusal = ReadReference(kind, fromSetter, fromReference);

    // Порівняння без крайніх пробілів: доповнений пробілами рядок 1С - не суперечність.
    const auto merge = [&](std::string OriginalRef::* field, const char* name) {
        const std::string reference = AcquiringTrim(fromReference.*field);
        const std::string setter = AcquiringTrim(fromSetter.fields.*field);
        const std::string command = AcquiringTrim(fromCommand.*field);
        const std::string& known = reference.empty() ? setter : reference;
        if (refusal.empty() && !setter.empty() && setter != known)
            refusal = std::string("Реквізити вихідної операції суперечать: ") + name + " не збігається з посиланням на оплату";
        if (refusal.empty() && !command.empty() && !known.empty() && command != known)
            refusal = std::string("Реквізити вихідної операції суперечать: ") + name
                + " команди не збігається з переданим касою";
        if (command.empty()) fromCommand.*field = known;
    };
    merge(&OriginalRef::rrn, "СсылочныйНомер");
    merge(&OriginalRef::approvalCode, "КодАвторизации");
    merge(&OriginalRef::invoiceNumber, "НомерЧека");
    if (!refusal.empty()) {
        SetErrorFromEnv(ResultEnvelope::Fail("BAD_INPUT", refusal));
        return false;
    }
    out = std::move(fromCommand);
    return true;
}

ResultEnvelope AcquiringFacadeBase::RunEmergencyVoid() {
    try {
        ResultEnvelope env = Driver().EmergencyVoid();
        // Дефолт IAcquiringDriver::EmergencyVoid() не знає імен методів 1С —
        // підміняємо опис на те ім'я, яке справді викликав користувач, щоб
        // повідомлення лишилось таким самим інформативним, як до рефакторингу.
        if (env.code == "UNSUPPORTED") return Unsupported("АварийнаяОтменаОперации");
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка АварийнаяОтменаОперации: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

AcquiringReply AcquiringFacadeBase::RunDayTotals() {
    try {
        AcquiringReply env = Driver().DayTotals();
        memory_.Observe(env);
        const std::string driverText = env.description;
        ExplainHeldReversal(env, "Звірку не виконано", "повторіть звірку");
        if (env.marks.heldByGate && env.judgement.verdict == AcquiringVerdict::Pending && env.description != driverText) {
            const std::string advice = Driver().StuckOutcomeAdvice();   // текст драйвера з цією порадою щойно замінено
            if (!advice.empty()) env.description += ". " + advice;
        }
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка ИтогиДняПоКартам: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

// ---------------------------- гачки бази ----------------------------

BpoFacadeBase::DriverInfo AcquiringFacadeBase::BuildDriverInfo() const {
    // Name/Description бере драйвер: «…ПриватБанк» і «…BPOS1» — різні рядки.
    return DriverInfo{ Driver().DriverName(), Driver().DriverDescription(), "POSTerminal" };
}

std::string AcquiringFacadeBase::BuildSettingsXml() const { return Driver().SettingsXml(); }

std::string AcquiringFacadeBase::BuildActionsXml() const {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
           "<Actions>"
           "<Action Name=\"XReport\" Caption=\"X-звіт (без вилучення)\"/>"
           "</Actions>";
}

bool AcquiringFacadeBase::AcceptEquipmentType(const std::string& value) const {
    // ⚠️ 1С передає ІМ'Я ЗНАЧЕННЯ ПЕРЕЛІКУ (ЭквайринговыйТерминал), а не англійський
    // рядок ІТС. Приймаємо обидва написання — страховка від наступної редакції (bpo-contract.md §4.1).
    return value == "ЭквайринговыйТерминал" || ToUpperAscii(value) == "POSTERMINAL";
}

bool AcquiringFacadeBase::OpenDevice(std::string& deviceIdOut) {
    const ResultEnvelope env = Driver().Open(Params());
    if (!env.ok) {
        // Відмова могла закрити й попередній канал: тоді ТестУстройства не має питати закритий драйвер.
        if (!Driver().HasSomethingToClose()) activeTarget_.clear();
        SetErrorFromEnv(env);
        return false;
    }
    activeTarget_ = Driver().TargetKey(Params());   // ціль живого каналу — її ж перевіряє ТестУстройства
    deviceIdOut = Driver().DeviceIdentity();
    return true;
}

void AcquiringFacadeBase::CloseDevice() {
    // Без умови: перевідкрити канал може й драйвер, який саме зараз його не має, і термінал лишився б зайнятим
    // для інших кас (#138). Close без сесії - no-op.
    if (driver_) driver_->Close();
}

ResultEnvelope AcquiringFacadeBase::RunOnTarget(
        const std::function<ResultEnvelope(IAcquiringDriver&)>& op, bool& openFailed) {
    openFailed = false;

    // ⚠️ Уже підключений термінал перевіряємо НА ЖИВОМУ З'ЄДНАННІ. Безумовний
    // Open() ПЕРЕПІДКЛЮЧИВ би драйвер, а фінальний Close() лишив би його
    // роз'єднаним — при заповненому ИДУстройства на фасаді. Наступна
    // ОплатитьПлатежнойКартой пройшла б CheckDeviceId, дійшла до драйвера й
    // упала з NOT_CONNECTED, доки обладнання не перепідключать вручну. Каса при
    // цьому вважає термінал підключеним, бо тест щойно сказав «на зв'язку».
    // Окрема короткоживуча сесія лишається шляхом для випадку, коли підключення
    // ще немає (форма налаштувань кличе ТестУстройства одразу після
    // УстановитьПараметр) — тоді закривати за собою правильно.
    //
    // ⚠️ Але ЛИШЕ поки параметри форми ведуть на ТУ САМУ ціль. ТестУстройства читає
    // параметри заново, і типовий сценарій діагностики — «термінал не відповідає,
    // міняю адресу й тисну тест» — перепідключення НЕ робить. Перевіряти при цьому
    // старий канал означає сказати «на зв'язку» про адресу, якої ніхто не чіпав.
    // Ціль знає лише драйвер (у нього ж і форма налаштувань), тому фасад питає її
    // ключем: сам він про tcp/COM не знає й знати не повинен.
    // Умова та сама, що на сусідньому фасаді AddinLabelPrinter::ProbeDevice
    // (там ключем цілі служить SameTarget(profile, activeProfile_)).
    const std::string target = Driver().TargetKey(Params());
    const bool reuseActive = !DeviceId().empty() && !activeTarget_.empty() && target == activeTarget_;

    // Ціль інша (або підключення ще немає) — перевіряємо ОКРЕМИМ короткоживучим
    // драйвером, активного не чіпаємо взагалі.
    //
    // ⚠️ Тимчасовий драйвер тут ОБОВ'ЯЗКОВИЙ, а не косметика: сесія протоколу
    // еквайрингу ОДНА на драйвер, і Open() на активному драйвері спершу зробив би
    // Disconnect. Живий канал загинув би через саму лише спробу перевірити іншу
    // адресу, а фінальний Close() лишив би драйвер роз'єднаним при заповненому
    // ИДУстройства — рівно та регресія, яку тестує CHECK «ТестУстройства не рве активне
    // з'єднання» в ecr_native_host. Сусідній фасад тієї
    // самої пастки не має задарма: його драйвер мультипристроєвий, і тимчасова
    // перевірка йде ОКРЕМИМ пристроєм. Тут ту саму ізоляцію дає окремий екземпляр.
    // Двох сесій до ОДНОГО термінала це не створює: гілка працює лише коли ціль інша.
    std::unique_ptr<IAcquiringDriver> temporary;
    if (!reuseActive) temporary = MakeDriver();
    IAcquiringDriver& probeDriver = reuseActive ? Driver() : *temporary;

    if (!reuseActive) {
        const ResultEnvelope opened = probeDriver.Open(Params());
        if (!opened.ok) {
            openFailed = true;
            return opened;
        }
    }

    ResultEnvelope env;
    try {
        env = op(probeDriver);
    } catch (...) {
        if (!reuseActive) probeDriver.Close();
        throw;
    }
    if (!reuseActive) probeDriver.Close();   // закриваємо ЛИШЕ власну тимчасову сесію
    return env;
}

bool AcquiringFacadeBase::ProbeDevice(std::string& resultOut, bool& demoOut) {
    demoOut = false;                       // демо-режиму драйвер не має

    std::string vendor, model;
    bool openFailed = false;
    const ResultEnvelope env = RunOnTarget([&](IAcquiringDriver& d) {
        ResultEnvelope r = d.Probe();
        vendor = d.Vendor();               // ідентичність - до Close тимчасового драйвера
        model = d.Model();
        return r;
    }, openFailed);
    if (openFailed) {
        SetErrorFromEnv(env);
        resultOut = env.description;
        return false;
    }

    // Адреса, за якою перевірявся термінал, — головне, що адміністратор бачить у
    // результаті ТестУстройства, і тепер вона відома в ОБОХ гілках: ключ цілі
    // складається з параметрів, а не з відповіді Open. Порожній лишається хіба що
    // при незаповнених параметрах — тоді порожніх дужок не малюємо.
    const std::string target = Driver().TargetKey(Params());
    const std::string where = target.empty() ? std::string() : (" (" + target + ")");
    if (!env.ok) {
        SetErrorFromEnv(env);
        resultOut = "Підключення є, але термінал відповів помилкою: " + env.code + where;
        return false;
    }
    resultOut = "Термінал на зв'язку: " + vendor + " " + model + where;
    ClearError();
    return true;
}

bool AcquiringFacadeBase::RunAction(const std::string& name) {
    if (name != "XReport") return BpoFacadeBase::RunAction(name);
    return MapEnvToBool(Driver().Audit());
}

// ======================= еквайрингові методи =======================

void AcquiringFacadeBase::RegisterAcquiringMethods() {

    // ---- Методи можливостей: різні в ru і ua, потрібні ОБИДВА ----

    // ru (ревізія >= 3004): XML із прапорцями. Прапорці невміючих операцій НЕ
    // виставляємо — конфігурація тоді відсіє їх ДО виклику драйвера (§2.3.1).
    AddFunction(u"TerminalParameters", u"ПараметрыТерминала",
        Ret([this](VH deviceId, VH out) -> bool {
            try {
                if (!CheckDeviceId(VariantToString(deviceId))) return false;
                const AcquiringCapabilities c = Capabilities();
                auto b = [](bool v) { return v ? "true" : "false"; };
                out = std::string(
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                    "<TerminalParameters "
                    "TerminalID=\"" + ServiceTools::XmlEscape(c.terminalId) + "\" "
                    "PrintSlipOnTerminal=\"" + b(c.printSlipOnTerminal) + "\" "
                    "ShortSlip=\"" + b(c.shortSlip) + "\" "
                    "CashWithdrawal=\"" + b(c.cashWithdrawal) + "\" "
                    "ElectronicCertificates=\"" + b(c.electronicCertificates) + "\" "
                    "PartialCancellation=\"" + b(c.partialCancellation) + "\" "
                    "ConsumerPresentedQR=\"" + b(c.consumerPresentedQR) + "\" "
                    "ListCardTransactions=\"" + b(c.listCardTransactions) + "\"/>");
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства", false, {} },
                                ParamSpec{ u"Parameters", u"ПараметрыТерминала", false, {} } });

    // ua: на місці ПараметрыТерминала — безпараметровий прапорець «термінал друкує
    // квитанції сам». Береться з тих самих можливостей, а не константою.
    AddFunction(u"PrintSlipOnTerminal", u"ПечатьКвитанцийНаТерминале",
        Ret([this]() -> bool { ClearError(); return Capabilities().printSlipOnTerminal; }));

    // Метод вмикає стандарт на касі: без нього розширення фінансових команд не шле. Коли піднімати число -
    // docs/integration-1c/acquiring-contract.md §2. Підключення не потребує, lastError не чіпає.
    AddFunction(u"AcquiringContractVersion", u"ВерсияКонтрактаЭквайринга",
        Ret([]() -> int { return 1; }));

    // ---- Серійний номер термінала для налаштування пристрою (не БПО; кличе розширення 1С) ----
    //
    // Ідентифікатор платіжного пристрою для чека ПРРО: розширення 1С пише його в параметри
    // пристрою кнопкою у формі налаштувань, а не тягне з кожної операції. Тому сигнатура як у
    // ТестУстройства: БЕЗ ИДУстройства і без Подключить - ціль береться з поточних
    // УстановитьПараметр, живий канал не рветься (RunOnTarget).
    // Истина + порожній СерийныйНомер = термінал відповів, але номер однозначно не виділено:
    // вгаданого значення у фіскальний чек компонента не дає; ВерсияПО - сирий рядок для показу.
    // Контракт - docs/integration-1c/ecr-privatjson.md §8, п.17.
    AddFunction(u"GetTerminalSerialNumber", u"ПолучитьСерийныйНомерТерминала",
        Ret([this](VH serialOut, VH versionOut) -> bool {
            try {
                bool openFailed = false;
                const ResultEnvelope env = RunOnTarget(
                    [](IAcquiringDriver& d) { return d.TerminalIdentity(); }, openFailed);
                if (!env.ok) { SetErrorFromEnv(env); return false; }
                serialOut = PayloadStr(env, "serialNumber");
                versionOut = PayloadStr(env, "version");
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка ПолучитьСерийныйНомерТерминала: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"SerialNumber",    u"СерийныйНомер", false, {} },
                                ParamSpec{ u"FirmwareVersion", u"ВерсияПО",      false, {} } });

    // ---- Еквайрингові методи БЕЗ гілок за ревізією (3004 і 4000 однакові) ----

    AddFunction(u"CardDayTotals", u"ИтогиДняПоКартам",
        Ret([this](VH deviceId, VH slip) -> bool {
            if (!CheckDeviceId(VariantToString(deviceId))) return false;
            const AcquiringReply env = RunDayTotals();
            if (!MapEnvToBool(env)) return false;
            slip = PayloadStr(env, "receipt");
            return true;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства",  false, {} },
                                ParamSpec{ u"SlipText", u"ТекстСлипЧека", false, {} } });

    AddFunction(u"EmergencyCancelOperation", u"АварийнаяОтменаОперации",
        Ret([this](VH deviceId) -> bool {
            if (!CheckDeviceId(VariantToString(deviceId))) return false;
            return MapEnvToBool(RunEmergencyVoid());
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства", false, {} } });

    RegisterAsyncExtensions();

    REPORT_INFO("Реєстрація еквайрингових методів БПО-фасаду завершена");
}

// ==================== асинхронне розширення поверх БПО ====================
//
// Штатний обробник БПО цих методів не знає й ніколи не покличе — він працює лише
// синхронним контрактом. Їх бере РОЗШИРЕННЯ 1С із точки розширення РМК
// (`МенеджерОборудованияРМККлиентПереопределяемый.НачатьВыполнениеОперацииНа-
// ЭквайринговомТерминале`), взявши ТОЙ САМИЙ екземпляр через
// `ПодключенноеУстройство.ОбъектДрайвера`.
//
// Чому саме тут, а не в адаптері протоколу: доступ до термінала МОНОПОЛЬНИЙ.
// Обладнання вже підключене цим об'єктом, тож другий об'єкт до того самого
// термінала не під'єднається. Один об'єкт — обидва режими.
//
// Навіщо взагалі: під час синхронного виклику драйвера клієнтський потік 1С мертвий
// (зміряно зондом — див. bpo-contract.md §4), тож живий статус можливий лише коли
// операцію веде розширення: старт → полінг стану й статусу → результат.
void AcquiringFacadeBase::RegisterAsyncExtensions() {

    AddFunction(u"StartPurchase", u"НачатьОплату",
        Ret([this](VH amount) -> bool {
            try {
                TakeOriginalRef();   // оплаті не потрібні, але до наступної команди дожити не сміють
                const std::string requestId = TakeRequestId();
                if (DeviceId().empty()) { SetError(1, "Обладнання не підключено"); return false; }
                const std::optional<double> sum = VariantToNumber(amount);
                if (!AcceptAmount(sum)) return false;
                ClearError();
                RequestIdGuard guard(Driver(), requestId, /*repeated*/false);
                const bool started = Driver().StartPurchase(*sum);
                if (started) guard.Release();
                return started;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка НачатьОплату: ") + e.what());
                return false;
            }
        }),
        // Обов'язковість НЕ на ParamSpec: порожній required-параметр ядро відбиває ще до хендлера
        // (AddInNative::ValidateParams), і значення сеттера реквізитів дожило б до чужої команди.
        std::vector<ParamSpec>{ ParamSpec{ u"Amount", u"Сумма", false, {} } });

    AddFunction(u"StartRefund", u"НачатьВозврат",
        Ret([this](VH amount, VH rrn) -> bool {
            try {
                const SetterRef fromSetter = TakeOriginalRef();
                const std::string requestId = TakeRequestId();
                if (DeviceId().empty()) { SetError(1, "Обладнання не підключено"); return false; }
                const std::optional<double> sum = VariantToNumber(amount);
                if (!AcceptAmount(sum)) return false;
                ClearError();
                OriginalRef orig;
                if (!ResolveOriginalRef(PaymentCommand::Kind::Refund, fromSetter,
                                        OriginalRef{ VariantToString(rrn), {}, {} }, orig)) return false;
                RequestIdGuard guard(Driver(), requestId, /*repeated*/false);
                const bool started = Driver().StartRefund(*sum, orig);
                if (started) guard.Release();
                return started;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка НачатьВозврат: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"Amount", u"Сумма", false, {} },   // не required - як у НачатьОплату
                                ParamSpec{ u"RRN", u"СсылочныйНомер", false, {} } });

    // 0 Idle, 1 Running, 2 Interrupting, 3 Done, 4 Error
    AddFunction(u"OperationState", u"СостояниеОперации",
        Ret([this]() -> int { return Driver().OperationState(); }));

    AddFunction(u"OperationResult", u"РезультатОперацииJSON",
        Ret([this]() -> std::string {
            AcquiringReply out;
            if (!Driver().TryGetOperationResult(out)) return std::string("{}");
            memory_.Observe(out);
            return AcquiringOutwardEnvelope(out).ToJson().dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }));

    // Онлайн-статус термінала; числа - за протоколом драйвера, -1 - ще не було. Живий ЛИШЕ під час операції; читання дешеве
    // (атомік), термінала не турбує — тож полінг розширенням безпечний.
    AddFunction(u"LastStatus", u"СтатусТерминала",
        Ret([this]() -> int { return Driver().LastStatus(); }));

    AddProcedure(u"CancelOperation", u"ПрерватьОперацию",
        MethFunction(std::function<void()>([this]() {
            try { Driver().CancelOperation(); }
            catch (const std::exception& e) {
                REPORT_ERROR(std::string("Помилка ПрерватьОперацию: ") + e.what());
            }
        })));

    // Доля перерваної операції. Читається у будь-якому стані зв'язку (драйвер із з'єднанням на запит
    // при цьому робить коротку мережеву спробу з'ясування) - саме
    // тому доступна одразу після Ложь від платіжного методу, коли потік 1С уже живий.
    // ІНВАРІАНТ (ecrprivatjson.md §7.0): НЕ чіпає lastError - ні ClearError(), ні SetError(). 1С читає
    // ПолучитьОшибку() і цей знімок у довільному порядку (integration-1c/ecr-privatjson.md §8); ClearError «за симетрією
    // з сусідами» тихо дав би 0 замість 17. Перевіряється в ecr_native_host.
    AddFunction(u"InquireLastOutcome", u"ИсходПоследнейОперацииJSON",
        Ret([this]() -> std::string {
            try {
                const AcquiringReply reply = Driver().InquireLastOutcome();
                memory_.Observe(reply);
                return reply.ToJson()
                           .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } catch (const std::exception& e) {
                REPORT_ERROR(std::string("Помилка ИсходПоследнейОперацииJSON: ") + e.what());
                return ResultEnvelope::Fail("EXCEPTION", e.what()).ToJson()
                           .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            }
        }));

    // Підсумок ОПЕРАЦІЇ за її ідентифікатором: вердикт, поля результату й операція, що зупинила команду на гейті
    // (спека стандарту §5.2.2). 1С читає його після кожної платіжної команди, зокрема після Истина. Параметр не
    // required: порожній ядро відбило б ще до хендлера, а контракт обіцяє status error.
    AddFunction(u"OperationSummaryJSON", u"ИтогОперацииJSON",
        Ret([this](VH id) -> std::string { return OperationSummary(VariantToString(id)); }),
        std::vector<ParamSpec>{ ParamSpec{ u"Id", u"ИдентификаторЗапроса", /*required*/false, {} } });

    // Кличеться ПЕРЕД штатною платіжною командою, у тій самій точці, де 1С пише намір
    // у реєстр. Рядок прозорий: не парситься, не валідується, не обрізається.
    // lastError теж НЕ чіпає: код помилки належить попередній команді, поки наступна не перепише.
    AddProcedure(u"SetRequestId", u"УстановитьИдентификаторЗапроса",
        MethFunction(std::function<void(VH)>([this](VH id) { pendingRequestId_ = VariantToString(id); })),
        std::vector<ParamSpec>{ ParamSpec{ u"Id", u"ИдентификаторЗапроса", /*required*/true, {} } });

    // Вихідні реквізити повернення й скасування (ADR-0017). Окремий канал потрібен тому, що штатний БПО
    // код авторизації у команду повернення не кладе. Ложь - JSON не прийнято, попереднє значення теж
    // скинуто: краща відмова драйвера, ніж реквізити чужої операції. lastError НЕ чіпає, як і сеттер вище.
    // Непридатне посилання (ключ reference) - Истина: відмовляє команда, бо каса, що не читає відповіді сеттера, пішла б
    // на дріт без реквізитів. З тієї ж причини після Ложь на непорожній рядок команда без реквізитів не йде. Порожній рядок
    // лише скидає.
    AddFunction(u"SetOriginalRef", u"УстановитьРеквизитыИсходнойОперации",
        Ret([this](VH json) -> bool {
            pendingOriginalRef_ = SetterRef{};
            try {
                const std::string text = VariantToString(json);
                pendingOriginalRef_.unreadable = !AcquiringTrim(text).empty();   // знімає лише прийнятий JSON, нижче
                const nlohmann::json j = nlohmann::json::parse(text);
                if (!j.is_object()) throw std::invalid_argument("очікується об'єкт JSON");
                // Лише рядки: число втратило б провідні нулі.
                auto field = [&j](const char* key) {
                    const auto it = j.find(key);
                    if (it == j.end() || it->is_null()) return std::string();
                    if (!it->is_string()) throw std::invalid_argument(std::string("поле ") + key + " має бути рядком");
                    return it->get<std::string>();
                };
                SetterRef ref;
                ref.fields = { field("rrn"), field("approvalCode"), field("invoiceNumber") };
                ref.reference = field("reference");
                pendingOriginalRef_ = std::move(ref);
                return true;
            } catch (const nlohmann::json::parse_error& e) {
                // Без e.what(): там уривок вхідного рядка, а в ньому може бути reference.
                REPORT_WARN("УстановитьРеквизитыИсходнойОперации: JSON не прийнято: помилка розбору "
                            + std::to_string(e.id) + ", позиція " + std::to_string(e.byte));
                return false;
            } catch (const std::exception& e) {
                REPORT_WARN(std::string("УстановитьРеквизитыИсходнойОперации: JSON не прийнято: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"JSON", u"РеквизитыJSON", /*required*/false, {} } });   // порожній теж мусить скинути попереднє значення
}
