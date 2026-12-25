#pragma once

#include "../../transport/IFrameClassifier.h"

/// Класифікатор SSI: лише primary-доріжка. Будь-який кадр при активному запиті - PrimaryResponse,
/// без запиту - Unsolicited. Перевірку method робить драйвер: "unknown" - легальна відповідь на будь-який запит.
class SsiClassifier : public IFrameClassifier {
public:
    Classification Classify(const PendingView& pending,
                            const std::vector<uint8_t>& frame) override;
    bool IsPoll(const std::vector<uint8_t>& payload) const override;   ///< GetStatus
};
