#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "RequestTypes.h"
#include "IFramer.h"
#include "IFrameClassifier.h"
#include "Transport.h"

/**
 * @file DeviceSession.h
 * @brief Сесія запит/відповідь над байтовим транспортом.
 *
 * Єдиний власник байтового потоку: reader → framer → classifier →
 * {primary|service|reject|unsolicited}; дві доріжки RequestPrimary/RequestService;
 * user-колбеки лише на dispatcher-потоці; супервізор реконекту; desync-логіка.
 * Інваріанти — docs/architecture/device-core.md §5.6.
 *
 * Потокове правило (наскрізне): усі user-колбеки — ЛИШЕ на dispatcher-потоці,
 * ніколи під m_, ніколи на reader/caller/supervisor-потоці. m_ тримати коротко,
 * ніколи під Send/Close/user-колбеком.
 */

/// Конфіг сесії з живими дефолтами. timeoutMs<0 у запиті → відповідний дефолт.
struct SessionConfig {
    int  primaryTimeoutMs   = 30000;   ///< дефолт таймауту primary, коли Request timeout не заданий
    int  serviceTimeoutMs   = 5000;    ///< дефолт таймауту service
    bool autoReconnect      = true;
    int  reconnectDelayMs   = 1000;
    int  reconnectMaxDelayMs = 15000;
    int  reconnectMaxTries  = 0;       ///< 0 = без обмеження
    int  connectDeadlineMs  = 10000;   ///< очікування state(true) як успіху конекту
    std::size_t maxBufferedBytes = 1u << 20;
};

class DeviceSession {
public:
    DeviceSession(std::unique_ptr<ITransport> transport,
                  std::unique_ptr<IFramer> framer,
                  std::unique_ptr<IFrameClassifier> classifier,
                  SessionConfig cfg = {});
    ~DeviceSession();

    DeviceSession(const DeviceSession&) = delete;
    DeviceSession& operator=(const DeviceSession&) = delete;

    /// Підписати транспортні колбеки, підняти dispatcher, відкрити транспорт.
    /// true — з'єднання встановлено (state(true) у межах connectDeadlineMs).
    bool Start();

    /// Безпечна зупинка з БУДЬ-ЯКОГО потоку, у т.ч. dispatcher. Ідемпотентна.
    void Stop();

    bool IsConnected() const;

    /// timeoutMs<0 → cfg.primaryTimeoutMs / cfg.serviceTimeoutMs.
    RequestResult RequestPrimary(const std::vector<uint8_t>& payload,
                                 int timeoutMs = -1, FrameOptions opts = {});
    RequestResult RequestService(const std::vector<uint8_t>& payload,
                                 int timeoutMs = -1, FrameOptions opts = {});

    /// Драйвер знімає desync ПІСЛЯ протокольного відновлення транзакції.
    void MarkSynchronized();
    bool IsDesynchronized() const;

    // Setters — ЛИШЕ до Start() (уникнення гонки з dispatcher); після Start — no-op+WARN.
    void SetUnsolicitedHandler(std::function<void(std::vector<uint8_t>)>);
    void SetConnectionStateHandler(std::function<void(bool)>);
    void SetWireTraceHandler(std::function<void(bool /*sendAttempt*/, std::vector<uint8_t>)>);

private:
    // Внутрішні колбеки транспорту (не user-код).
    void OnBytes(const std::vector<uint8_t>&);
    void OnTransportState(bool);
    void OnTransportError(const std::string&, int);
    // Супервізор реконекту.
    void ReconnectLoop();
    // Dispatcher-потік user-подій.
    void DispatchLoop();

    // Спільна реалізація обох доріжок запиту.
    struct Pending;
    RequestResult DoRequest(Pending& pending, bool isPrimary,
                            const std::vector<uint8_t>& payload,
                            int timeoutMs, FrameOptions opts);

    // Завершити активні (незавершені) pending заданим статусом. Викликати ПІД m_.
    void FinishPendingLocked(RequestStatus status);

    // Поставити user-подію в чергу dispatcher-потоку.
    void Enqueue(std::function<void()> fn);
    // Wire-trace (sendAttempt/incoming) у чергу dispatcher-а (FIFO).
    void EnqueueWireTrace(bool sendAttempt, std::vector<uint8_t> bytes);

    // Стан однієї доріжки запиту.
    struct Pending {
        bool active = false;                 ///< запит зарезервував доріжку
        bool done = false;                   ///< результат уже виставлено (одним джерелом)
        std::vector<uint8_t> payload;        ///< payload для матчингу класифікатором
        std::uint64_t epoch = 0;             ///< генерація на момент резервації (stale-guard)
        bool lateSwallowed = false;          ///< за життя цього service карантин проковтнув кадр
        RequestResult result{};              ///< зібраний результат
    };

    std::unique_ptr<ITransport> transport_;
    std::unique_ptr<IFramer> framer_;
    std::unique_ptr<IFrameClassifier> classifier_;
    SessionConfig cfg_;

    mutable std::mutex m_;                    ///< pending/стан; коротко, ніколи під Send/Close/колбек
    std::condition_variable cv_;              ///< сигнал завершення запиту / зміни стану
    std::mutex framerMutex_;                  ///< серіалізація Feed/Wrap/Reset між потоками

    Pending pendingPrimary_;
    Pending pendingService_;

    bool connected_ = false;
    bool stopping_ = false;
    bool desynchronized_ = false;
    bool reconnectRequested_ = false;
    bool reconnectGaveUp_ = false;    ///< латч: реконект вичерпав reconnectMaxTries
    bool desiredUp_ = false;          ///< сесія хоче бути на зв'язку (Start..Stop)
    bool expectedClose_ = false;      ///< супервізор навмисне Close (не трактувати як обрив)
    // Карантин таймаутнутого service (device-core.md §5.6 п. 5): скільки пізніх кадрів ще ковтати, доки й у якій
    // генерації. Відповіді й відмови рахуються окремо: ціна помилки в них різна.
    struct Quarantine {
        int count = 0;
        std::chrono::steady_clock::time_point deadline{};
        std::uint64_t epoch = 0;
    };
    void AddQuarantineLocked(Quarantine& q);    ///< борг +1, вікно - один serviceTimeoutMs від зараз
    bool TakeQuarantineLocked(Quarantine& q);   ///< true - кадр належить боргу, проковтнути
    Quarantine lateResponses_;
    Quarantine lateRejects_;
    std::uint64_t epoch_ = 0;         ///< генерація з'єднання (guard проти stale-кадрів)

    std::condition_variable supervisorCv_;   ///< будильник супервізора реконекту (під m_)

    // Dispatcher-потік і його черга.
    std::thread dispatcher_;
    std::mutex dispatchMutex_;
    std::condition_variable dispatchCv_;
    std::deque<std::function<void()>> dispatchQueue_;
    bool dispatchStop_ = false;

    // Супервізор реконекту.
    std::thread supervisor_;

    // User-колбеки (встановлюються до Start).
    std::function<void(std::vector<uint8_t>)> unsolicitedHandler_;
    std::function<void(bool)> stateHandler_;
    std::function<void(bool, std::vector<uint8_t>)> wireTraceHandler_;

    bool started_ = false;
};
