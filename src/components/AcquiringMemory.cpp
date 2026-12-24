#include "../core/pch.h"
#include "AcquiringMemory.h"
#include "../platform/MoneyFormat.h"
#include <utility>

namespace {
/// Рядок зі знімка payload.outcome; порожньо - знімка чи поля немає.
std::string OutcomeText(const AcquiringReply& reply, const nlohmann::json::json_pointer& path) {
    if (!reply.payload.contains(path) || !reply.payload.at(path).is_string()) return {};
    return reply.payload.at(path).get<std::string>();
}
}

void AcquiringSettleReversal(AcquiringJudgement& payment, AcquiringVerdict reversal, const std::string& factsCode) {
    if (reversal == AcquiringVerdict::Pending) {
        payment.verdict = AcquiringVerdict::Pending;
        payment.reversal = AcquiringReversal::Pending;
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
    payment.cashierMayConfirm = false;
    payment.reversal = AcquiringReversal::None;
    // Оплата - на попередньому терміналі; на підключеному зараз оператор її не знайде.
    const bool targetChanged = factsCode == "TARGET_CHANGED";
    if (targetChanged) payment.diagnostic["factsCode"] = factsCode;
    payment.description = what + (targetChanged ? ", касу перемкнено на інший термінал, і" : ",")
        + " скасування не підтверджено (чек " + payment.invoiceNumber + "). Розберіть операцію "
        + (targetChanged ? "на ПОПЕРЕДНЬОМУ терміналі" : "вручну") + ", НЕ повторюйте оплату карткою";
}

std::string AcquiringOutcomeReason(const AcquiringReply& reply) {
    return OutcomeText(reply, nlohmann::json::json_pointer("/outcome/reason"));
}

AcquiringMemory::Ptr AcquiringMemory::Find(const std::string& requestId) const {
    if (requestId.empty()) return nullptr;
    for (const Ptr& record : { last_, unresolved_ })
        if (record && record->requestId == requestId) return record;
    return nullptr;
}

AcquiringMemory::Ptr AcquiringMemory::Open(std::string requestId, std::string operation, std::optional<long long> requested) {
    if (!requestId.empty() && unresolved_ && unresolved_->requestId == requestId) unresolved_.reset();
    auto record = std::make_shared<AcquiringRecord>();
    record->requestId = std::move(requestId);
    record->operation = std::move(operation);
    record->requested = requested;
    last_ = record;
    return record;
}

void AcquiringMemory::Close(const Ptr& record) {
    const AcquiringVerdict verdict = record->judgement.verdict;
    if (verdict == AcquiringVerdict::Pending || verdict == AcquiringVerdict::Review) unresolved_ = record;
}

void AcquiringMemory::Observe(const AcquiringReply& reply) {
    const Ptr record = FindGeneration(reply.generation);
    if (!record || record->judgement.verdict != AcquiringVerdict::Pending) return;
    if (record->judgement.reversal == AcquiringReversal::Pending)
        AcquiringSettleReversal(record->judgement, reply.judgement.verdict,
                                OutcomeText(reply, nlohmann::json::json_pointer("/outcome/factsCode")));
    else
        record->judgement = reply.judgement;
}

AcquiringMemory::Ptr AcquiringMemory::HolderOf(const AcquiringReply& held) const {
    if (Ptr known = FindGeneration(held.generation)) return known;
    auto record = std::make_shared<AcquiringRecord>();
    record->requestId = OutcomeText(held, nlohmann::json::json_pointer("/outcome/intent/requestId"));
    record->operation = held.judgement.operation;
    record->requested = held.judgement.requested;
    record->judgement = held.judgement;
    record->generation = held.generation;
    record->reason = AcquiringOutcomeReason(held);
    return record;
}

AcquiringMemory::Ptr AcquiringMemory::FindGeneration(std::uint64_t generation) const {
    if (generation == 0) return nullptr;
    for (const Ptr& record : { last_, unresolved_ }) {
        if (!record) continue;
        if (record->generation == generation) return record;
        if (record->previous && record->previous->generation == generation) return record->previous;
    }
    return nullptr;
}
