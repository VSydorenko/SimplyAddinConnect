#include "../core/pch.h"
#include "AcquiringMemory.h"
#include <utility>

namespace {
/// Рядок зі знімка payload.outcome; порожньо - знімка чи поля немає.
std::string OutcomeText(const AcquiringReply& reply, const nlohmann::json::json_pointer& path) {
    if (!reply.payload.contains(path) || !reply.payload.at(path).is_string()) return {};
    return reply.payload.at(path).get<std::string>();
}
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

AcquiringMemory::Ptr AcquiringMemory::Open(std::string requestId, std::string operation, long long requested) {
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
