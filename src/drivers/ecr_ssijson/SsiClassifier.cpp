#include "../../core/pch.h"
#include "SsiClassifier.h"
#include "../../helpers/ServiceTools.h"

Classification SsiClassifier::Classify(const PendingView& pending,
                                       const std::vector<uint8_t>& frame) {
    // reason значущий лише для Reject-класів.
    if (pending.primary) return { FrameClass::PrimaryResponse, RejectReason::Busy };
    // Вміст кадру не логується: у ньому бувають дані операції.
    NEUTRAL_REPORT_WARN("SsiClassifier",
        "Кадр без активного запиту відкинуто, байтів даних: " + std::to_string(frame.size()));
    return { FrameClass::Unsolicited, RejectReason::Busy };
}
