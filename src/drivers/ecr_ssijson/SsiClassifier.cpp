#include "../../core/pch.h"
#include "SsiClassifier.h"
#include "SsiCodec.h"

Classification SsiClassifier::Classify(const PendingView& pending,
                                       const std::vector<uint8_t>&) {
    // reason значущий лише для Reject-класів.
    if (pending.primary) return { FrameClass::PrimaryResponse, RejectReason::Busy };
    return { FrameClass::Unsolicited, RejectReason::Busy };
}

bool SsiClassifier::IsPoll(const std::vector<uint8_t>& payload) const {
    return SsiCodec::RequestMethod(payload) == "GetStatus";
}
