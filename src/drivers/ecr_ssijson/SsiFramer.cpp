#include "../../core/pch.h"
#include "SsiFramer.h"
#include "../../helpers/ServiceTools.h"

#include <algorithm>
#include <utility>

/**
 * @file SsiFramer.cpp
 * @brief Реалізація кадрувальника SSI ECR JSON (спека SSI §5.0.1, §5.2.1).
 */

namespace {
const uint8_t kHeader[] = { 0x02, 0x66, 0x01 };
constexpr std::size_t kHeaderSize = sizeof(kHeader);
constexpr std::size_t kPrefixSize = kHeaderSize + 2;   // заголовок + довжина

uint8_t Lrc(const uint8_t* data, std::size_t size) {
    uint8_t x = 0;
    for (std::size_t i = 0; i < size; ++i) x ^= data[i];
    return x;
}
} // namespace

void SsiFramer::Feed(const std::vector<uint8_t>& chunk,
                     std::vector<std::vector<uint8_t>>& out) {
    std::lock_guard<std::mutex> lock(framerMutex_);
    dropped_.clear();
    buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());

    std::size_t pos = 0;   // скільки байтів буфера вже спожито
    for (;;) {
        const auto found = std::search(buffer_.begin() + pos, buffer_.end(),
                                       kHeader, kHeader + kHeaderSize);
        if (found == buffer_.end()) {
            // Хвіст, що є початком заголовка, лишається до наступного чанка.
            std::size_t keep = (std::min)(buffer_.size() - pos, kHeaderSize - 1);   // дужки - проти макроса min
            while (keep > 0 && !std::equal(buffer_.end() - keep, buffer_.end(), kHeader)) --keep;
            skipped_ += buffer_.size() - pos - keep;
            Drop(FrameDropReason::Garbage, pos, buffer_.size() - keep);
            pos = buffer_.size() - keep;
            break;
        }

        const std::size_t start = static_cast<std::size_t>(found - buffer_.begin());
        skipped_ += start - pos;
        Drop(FrameDropReason::Garbage, pos, start);
        pos = start;

        const std::size_t available = buffer_.size() - pos;
        if (available < kPrefixSize) break;
        const std::size_t length =
            (static_cast<std::size_t>(buffer_[pos + 3]) << 8) | buffer_[pos + 4];
        const std::size_t total = kPrefixSize + length + 1;
        if (available < total) break;

        if (Lrc(buffer_.data() + pos + kPrefixSize, length) != buffer_[pos + total - 1]) {
            ++badLrc_;
            Drop(FrameDropReason::Lrc, pos, pos + total);
            // Довжині битого кадру не віримо: пошук наступного заголовка - з наступного байта.
            ++pos;
            ++skipped_;
            continue;
        }

        out.emplace_back(buffer_.begin() + pos + kPrefixSize,
                         buffer_.begin() + pos + kPrefixSize + length);
        pos += total;
    }

    buffer_.erase(buffer_.begin(), buffer_.begin() + pos);
    reported_ -= (std::min)(reported_, pos);
}

void SsiFramer::Drop(FrameDropReason reason, std::size_t from, std::size_t to) {
    from = (std::max)(from, reported_);
    if (from >= to) return;
    dropped_.push_back({ reason, to - from });
    reported_ = to;
}

std::vector<uint8_t> SsiFramer::Wrap(const std::vector<uint8_t>& payload, FrameOptions) {
    if (payload.size() > kMaxDataBytes) {
        NEUTRAL_REPORT_ERROR("SsiFramer",
            "Дані кадру завеликі: " + std::to_string(payload.size()) + " байтів");
        return {};
    }
    std::vector<uint8_t> frame;
    frame.reserve(kPrefixSize + payload.size() + 1);
    frame.insert(frame.end(), kHeader, kHeader + kHeaderSize);
    frame.push_back(static_cast<uint8_t>(payload.size() >> 8));
    frame.push_back(static_cast<uint8_t>(payload.size() & 0xFF));
    frame.insert(frame.end(), payload.begin(), payload.end());
    frame.push_back(Lrc(payload.data(), payload.size()));
    return frame;
}

std::size_t SsiFramer::Reset() {
    std::lock_guard<std::mutex> lock(framerMutex_);
    const std::size_t unfinished = buffer_.size() - reported_;
    buffer_.clear();
    reported_ = 0;
    return unfinished;
}

std::vector<FrameDrop> SsiFramer::TakeDropped() {
    std::lock_guard<std::mutex> lock(framerMutex_);
    return std::exchange(dropped_, {});
}

std::size_t SsiFramer::SkippedBytes() const {
    std::lock_guard<std::mutex> lock(framerMutex_);
    return skipped_;
}

std::size_t SsiFramer::BadLrcCount() const {
    std::lock_guard<std::mutex> lock(framerMutex_);
    return badLrc_;
}
