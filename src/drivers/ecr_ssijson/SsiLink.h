#pragma once
// Зв'язок з терміналом SSI: сесія на запит, паузи, тайм-аути, абортивне закриття, обмін у журналі.
// Про гроші не знає. Правила - docs/specs/2026-12-18-ssi-json-acquiring-design.md §5.3.1, §5.3.2, ADR-0015.
#include <atomic>
#include <chrono>
#include <climits>
#include <memory>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>
#include "../../platform/DeviceExchange.h"
#include "SsiCodec.h"

class DeviceSession;
class TransportTCP;

/// Числа часу в мілісекундах. Тести скорочують усі разом, зберігаючи співвідношення.
struct SsiLinkTimings {
    int connectMs = 3000;   ///< одна спроба з'єднання
    int replyMs = 20000;    ///< очікування відповіді
    int pauseMs = 250;      ///< від відповіді до наступного запиту, зокрема в новій сесії
    int idleMs = 20000;     ///< сесію без запитів довше цього замінює нова
};

enum class SsiAskStatus {
    Answer,       ///< розібрана відповідь, зокрема з method "unknown"
    NoAnswer,     ///< тайм-аут, обрив, збій відправки, немає сесії, вичерпано ліміт викликача
    BadResponse,  ///< відповідь не розібрано або вона на чужий method
    TooLarge      ///< запит не вміщується в кадр: нічого не надіслано, сесія не чіпається
};

struct SsiAskResult {
    SsiAskStatus status = SsiAskStatus::NoAnswer;
    SsiResponse  response;   ///< valid лише за Answer
};

/**
 * @brief З'єднання з терміналом SSI на вимогу, без фонового утримання.
 * @details Open, Close, EnsureSession, Send і Ask кличе один потік (власник слота операції).
 *          IsChannelOpen і LastAnswered - з будь-якого потоку: вони не чекають запиту.
 *          Після запиту без відповіді чи з непридатною відповіддю сесія закривається скиданням.
 */
class SsiLink {
public:
    static constexpr int kNoLimit = INT_MAX;

    /// journalObject - номер об'єкта компоненти в журналі; 0 - події обміну нічиї.
    explicit SsiLink(SsiLinkTimings timings = {}, unsigned journalObject = 0);
    ~SsiLink();
    SsiLink(const SsiLink&) = delete;
    SsiLink& operator=(const SsiLink&) = delete;

    /// Замінити ціль і відкрити сесію (одна спроба). Після невдачі EnsureSession спробує ще.
    bool Open(const std::string& host, int port);
    /// Закрити сесію; до наступного Open вона не відкривається.
    void Close();
    /// Дописати журнал обміну. Окремо від Close: ним починає й Open, а кличуть його зі слотом операції.
    void FlushExchange() noexcept { exchange_.Flush(); }

    /// Жива й не застаріла сесія лишається, інакше - одна спроба відкрити нову. Нічого не надсилає.
    /// limitMs - залишок ліміту викликача: з'єднуватись не довше; не додатний - нової не відкривати.
    bool EnsureSession(int limitMs = kNoLimit);
    /// Запит наявною сесією; сам її не відкриває, тож команда не піде двічі.
    /// limitMs - залишок ліміту викликача: чекати не довше разом із паузою; вичерпано - нічого не надсилати.
    SsiAskResult Send(const std::string& method, const nlohmann::ordered_json& params = nullptr,
                      int limitMs = kNoLimit);
    /// EnsureSession + Send у межах одного limitMs: перевідкриває лише до відправки.
    SsiAskResult Ask(const std::string& method, const nlohmann::ordered_json& params = nullptr,
                     int limitMs = kNoLimit);

    bool IsChannelOpen() const;   ///< канал відкрито зараз
    bool LastAnswered() const;    ///< останній запит дістав відповідь

private:
    using Clock = std::chrono::steady_clock;

    void Drop(bool abortive);

    const SsiLinkTimings timings_;
    TerminalExchange exchange_;                ///< раніше за сесію: останні події пише вже після неї
    std::string host_;
    int port_ = 0;

    mutable std::mutex sessionMutex_;          ///< лише покажчик на сесію; не тримати під Start/Request/Stop
    std::unique_ptr<DeviceSession> session_;
    TransportTCP* transport_ = nullptr;        ///< транспорт session_, живе разом із нею

    Clock::time_point lastActivity_{};         ///< відкриття сесії чи кінець запиту - для простою
    Clock::time_point lastReply_{};            ///< остання відповідь - для паузи

    std::atomic<bool> closed_{ true };
    std::atomic<bool> answered_{ false };
};
