#pragma once

#include <vector>
#include <cstdint>
#include <cstddef>

/**
 * @file IFramer.h
 * @brief Інтерфейс кадрувальника байтового потоку.
 *
 * Feed — stateful накопичення + нарізка вхідного потоку на кадри.
 * Wrap — обгортання payload у кадр для відправки.
 * Reset — скидання внутрішнього буфера (при реконекті).
 * TakeDropped — звіт про відкинуте: сам кадрувальник у журнал не пише, бо працює під замком сесії.
 */

/// Опції обгортання кадру (per-request, лише для Wrap).
struct FrameOptions {
    bool leadingDelimiter = false;   ///< додати провідний роздільник (PingDevice-хендшейк)
};

/// Чому байти не стали кадром.
enum class FrameDropReason {
    Lrc,        ///< контрольна сума кадру хибна
    Garbage,    ///< байти поза кадрами
    Overflow    ///< накопичене без кінця кадру перевищило ліміт
};

struct FrameDrop {
    FrameDropReason reason;
    std::size_t     bytes;   ///< разом з обрамленням; той самий байт двічі не рахується
};

class IFramer {
public:
    virtual ~IFramer() = default;

    /// Згодувати вхідний чанк; готові кадри дописуються в out.
    virtual void Feed(const std::vector<uint8_t>& chunk,
                      std::vector<std::vector<uint8_t>>& out) = 0;

    /// Обгорнути payload у кадр для відправки.
    virtual std::vector<uint8_t> Wrap(const std::vector<uint8_t>& payload,
                                      FrameOptions opts = {}) = 0;

    /// Скинути внутрішній буфер. Повертає, скільки байтів незавершеного кадру викинуто.
    virtual std::size_t Reset() = 0;

    /// Забрати відкинуте останнім Feed. Наступний Feed починає новий звіт, тож незабраний не росте.
    virtual std::vector<FrameDrop> TakeDropped() { return {}; }

    /// Оновити ліміт буфера кадрувальника. За замовчуванням — no-op,
    /// щоб кадрувальники без ліміту лишалися сумісними; DeviceSession під'єднує
    /// SessionConfig::maxBufferedBytes у конструкторі.
    virtual void SetMaxBufferedBytes(std::size_t /*maxBufferedBytes*/) {}
};
