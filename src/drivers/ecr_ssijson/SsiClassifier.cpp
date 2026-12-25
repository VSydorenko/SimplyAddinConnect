#include "../../core/pch.h"
#include "SsiClassifier.h"

#include <nlohmann/json.hpp>

Classification SsiClassifier::Classify(const PendingView& pending,
                                       const std::vector<uint8_t>&) {
    // reason значущий лише для Reject-класів.
    if (pending.primary) return { FrameClass::PrimaryResponse, RejectReason::Busy };
    return { FrameClass::Unsolicited, RejectReason::Busy };
}

bool SsiClassifier::IsPoll(const std::vector<uint8_t>& payload) const {
    // Не SsiCodec::Parse: той розбирає відповідь і вимагає поля error, якого запит не має.
    const auto j = nlohmann::json::parse(payload.begin(), payload.end(), nullptr, /*allow_exceptions=*/false);
    if (!j.is_object()) return false;
    const auto method = j.find("method");
    return method != j.end() && *method == "GetStatus";
}
