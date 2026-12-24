#include "../core/pch.h"
#include "AcquiringJudgement.h"
#include "AcquiringFields.h"
#include "../platform/MoneyFormat.h"

namespace {
std::string Money(long long kopecks) { return MoneyToString(static_cast<double>(kopecks) / 100.0); }

/// Сума словами термінала; порожньо - не названо. Число JSON - як прийшло: округлене, воно збіглося б із запитаною.
std::string NamedAmount(const AcquiringReply& reply) {
    if (!reply.judgement.amount && reply.judgement.amountText.empty()) return {};
    for (const char* key : { "approvedAmount", "amount" }) {
        const auto it = reply.payload.find(key);
        if (it == reply.payload.end() || it->is_null()) continue;
        return it->is_string() ? it->get<std::string>()
                               : it->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }
    return {};
}
}

std::string AcquiringAmountsText(const AcquiringJudgement& judgement) {
    // Рівна сума серед незбігів - лише часткове схвалення (0010): «100.50 замість 100.50» касиру нічого не пояснило б.
    if (judgement.amount && judgement.amount == judgement.requested)
        return Money(*judgement.amount) + " (банк повідомив про часткове схвалення, хоч назвав повну суму)";
    return (judgement.amount ? Money(*judgement.amount)
            : judgement.amountText.empty() ? std::string("не названу терміналом суму")
                                           : "нерозпізнану суму («" + judgement.amountText + "»)")
        + " замість " + (judgement.requested ? Money(*judgement.requested) : std::string("запитаної"));
}

bool AcquiringChargedOtherAmount(const AcquiringReply& reply) {
    return !reply.marks.heldByGate && reply.judgement.otherAmountConfirmed;
}

ResultEnvelope AcquiringOutwardEnvelope(const AcquiringReply& reply) {
    ResultEnvelope out = reply;
    if (!AcquiringChargedOtherAmount(reply)) return out;

    const AcquiringJudgement& j = reply.judgement;
    const bool refund = j.operation == "refund", cancel = j.operation == "void";
    const std::string invoice = AcquiringTrim(j.invoiceNumber);
    out.ok = false;
    out.code = "PARTIAL_APPROVED";
    out.description = (refund ? "Повернено " : cancel ? "Скасовано " : "Банк провів оплату на ") + AcquiringAmountsText(j)
        + (invoice.empty() ? std::string{} : " (чек " + invoice + ")") + ". Розберіть операцію вручну, "
        + (refund ? "НЕ повторюйте повернення" : cancel ? "НЕ повторюйте скасування" : "НЕ повторюйте оплату карткою");
    if (!out.payload.is_object()) out.payload = nlohmann::json::object();
    out.payload["approvedAmount"] = NamedAmount(reply);
    if (!out.payload.contains("requestedAmount"))
        out.payload["requestedAmount"] = j.requested ? Money(*j.requested) : std::string{};
    return out;
}
