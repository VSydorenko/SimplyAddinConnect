#pragma once

#include "../../transport/IFramer.h"
#include <cstddef>
#include <mutex>

/**
 * @file SsiFramer.h
 * @brief Кадрувальник SSI ECR JSON: 02 66 01, довжина (2 байти, старший першим), дані, LRC.
 *
 * Feed віддає лише дані кадру - без заголовка, довжини й LRC. Байти перед заголовком і кадри з хибним LRC
 * відкидаються з лічильниками. Буфер обмежений одним незавершеним кадром (не більше kMaxDataBytes + 6),
 * тому окремого ліміту SetMaxBufferedBytes не потрібно: він міг би лише розрізати дійсний кадр.
 */
class SsiFramer : public IFramer {
public:
    static constexpr std::size_t kMaxDataBytes = 0xFFFF;

    void Feed(const std::vector<uint8_t>& chunk,
              std::vector<std::vector<uint8_t>>& out) override;

    /// Даних понад kMaxDataBytes не приймає: повертає порожній вектор (викликач віддає BAD_INPUT).
    std::vector<uint8_t> Wrap(const std::vector<uint8_t>& payload,
                              FrameOptions opts = {}) override;

    void Reset() override;

    std::size_t SkippedBytes() const;   ///< відкинуто байтів поза кадрами (зокрема з битих кадрів)
    std::size_t BadLrcCount() const;    ///< кадрів із хибним LRC

private:
    mutable std::mutex   framerMutex_;
    std::vector<uint8_t> buffer_;
    std::size_t          skipped_ = 0;
    std::size_t          badLrc_ = 0;
};
