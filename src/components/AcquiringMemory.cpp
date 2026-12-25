#include "../core/pch.h"
#include "AcquiringMemory.h"
#include "../drivers/AcquiringOperation.h"
#include "../platform/MoneyFormat.h"
#include <algorithm>
#include <utility>

void AcquiringSettleReversal(AcquiringJudgement& payment, AcquiringVerdict reversal, const std::string& driverText) {
    if (reversal == AcquiringVerdict::Pending) {
        if (payment.reversal != AcquiringReversal::Pending) {   // саме завершення команди
            payment.reversalPaymentText = payment.description;
            payment.reversalDriverText = driverText;
        }
        payment.verdict = AcquiringVerdict::Pending;
        payment.reversal = AcquiringReversal::Pending;
        payment.description = payment.reversalPaymentText;
        if (driverText != payment.reversalDriverText) payment.description += ". " + driverText;
        return;
    }
    const std::string what = "Банк провів оплату на " + AcquiringAmountsText(payment);
    if (reversal == AcquiringVerdict::Approved) {
        AcquiringJudgement settled;   // rejected полів результату не має; що саме скасовано - у diagnostic
        settled.verdict = AcquiringVerdict::Rejected;
        settled.reversal = AcquiringReversal::Done;
        settled.operation = payment.operation;
        settled.requested = payment.requested;
        settled.diagnostic = payment.diagnostic;
        const std::string amount = payment.amount ? MoneyToString(static_cast<double>(*payment.amount) / 100.0) : std::string();
        settled.diagnostic["reversed"] = { { "amount", amount },
                                           { "invoiceNumber", payment.invoiceNumber }, { "rrn", payment.rrn } };
        settled.description = what + ", операцію скасовано. Оберіть інший спосіб оплати";
        payment = std::move(settled);
        return;
    }
    payment.verdict = AcquiringVerdict::Review;
    payment.reversal = AcquiringReversal::None;
    payment.description = what + ", скасування не підтверджено (чек " + payment.invoiceNumber
        + "). Розберіть операцію вручну, НЕ повторюйте оплату карткою";
}

void AcquiringRecord::Observe(const AcquiringReply& reply) {
    // Виняток адаптера покоління не має: про операцію він не каже нічого.
    if (judgement.verdict != AcquiringVerdict::Pending || reply.generation == 0 || reply.generation != generation) return;
    if (judgement.reversal == AcquiringReversal::Pending)
        AcquiringSettleReversal(judgement, reply.judgement.verdict, reply.judgement.description);
    else
        judgement = reply.judgement;
}

AcquiringMemory::Ptr AcquiringMemory::Find(const std::string& requestId) const {
    for (const Ptr& record : records_)
        if (!requestId.empty() && record->requestId == requestId) return record;
    return nullptr;
}

AcquiringMemory::Ptr AcquiringMemory::Open(std::string requestId, std::string operation, std::optional<long long> requested) {
    auto record = std::make_shared<AcquiringRecord>();
    record->requestId = std::move(requestId);
    record->operation = std::move(operation);
    record->requested = requested;
    if (record->requestId.empty()) return record;

    records_.erase(std::remove(records_.begin(), records_.end(), Find(record->requestId)), records_.end());
    if (records_.size() >= AcquiringOperation::kRemembered) {
        const auto known = std::find_if(records_.begin(), records_.end(),
            [](const Ptr& old) { return old->judgement.verdict != AcquiringVerdict::Pending; });
        records_.erase(known == records_.end() ? records_.begin() : known);
    }
    records_.push_back(record);
    return record;
}
