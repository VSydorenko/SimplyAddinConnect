#include "../core/pch.h"
#include "NullTerminatedFramer.h"

#include <utility>

/**
 * @file NullTerminatedFramer.cpp
 * @brief Реалізація кадрувальника з термінатором 0x00.
 */

NullTerminatedFramer::NullTerminatedFramer(std::size_t maxBufferedBytes)
    : max_(maxBufferedBytes) {
}

void NullTerminatedFramer::Feed(const std::vector<uint8_t>& chunk,
                                std::vector<std::vector<uint8_t>>& out) {
    std::lock_guard<std::mutex> lock(framerMutex_);
    dropped_.clear();
    buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());

    std::size_t start = 0;
    for (std::size_t i = 0; i < buffer_.size(); ++i) {
        if (buffer_[i] == 0x00) {
            // Кадр — байти [start, i); термінатор відкидається.
            if (i > start) {
                out.emplace_back(buffer_.begin() + start,
                                 buffer_.begin() + i);
            }
            // Порожні кадри (провідний/подвійний 0x00) пропускаємо.
            start = i + 1;
        }
    }

    // Прибрати спожите; лишок (незавершений кадр) переноситься на наступний Feed.
    if (start > 0) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + start);
    }

    // Переповнення: буфер без термінатора понад ліміт → скидання (не «отруєний»).
    if (buffer_.size() > max_) {
        dropped_.push_back({ FrameDropReason::Overflow, buffer_.size() });
        buffer_.clear();
    }
}

std::vector<uint8_t> NullTerminatedFramer::Wrap(const std::vector<uint8_t>& payload,
                                                FrameOptions opts) {
    std::lock_guard<std::mutex> lock(framerMutex_);
    std::vector<uint8_t> frame;
    frame.reserve(payload.size() + (opts.leadingDelimiter ? 2 : 1));
    if (opts.leadingDelimiter) {
        frame.push_back(0x00);
    }
    frame.insert(frame.end(), payload.begin(), payload.end());
    frame.push_back(0x00);
    return frame;
}

std::size_t NullTerminatedFramer::Reset() {
    std::lock_guard<std::mutex> lock(framerMutex_);
    const std::size_t unfinished = buffer_.size();
    buffer_.clear();
    return unfinished;
}

std::vector<FrameDrop> NullTerminatedFramer::TakeDropped() {
    std::lock_guard<std::mutex> lock(framerMutex_);
    return std::exchange(dropped_, {});
}

void NullTerminatedFramer::SetMaxBufferedBytes(std::size_t maxBufferedBytes) {
    std::lock_guard<std::mutex> lock(framerMutex_);
    max_ = maxBufferedBytes;
}
