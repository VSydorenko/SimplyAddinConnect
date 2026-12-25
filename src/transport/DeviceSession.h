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
#include "ExchangeEvent.h"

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
 * Виняток один - обробник обміну (SetExchangeHandler): він на потоці події, але теж ніколи під m_ чи framerMutex_.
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
    /// Обмін із пристроєм. Кличеться на потоці, де подія сталась (викликач, reader, супервізор), можливо одночасно з
    /// кількох; винятки глушаться. Обробник мусить бути швидким: він стоїть перед Send і між кадрами. Запитів, Start,
    /// Stop і транспорту з нього не кликати. Після Stop може прийти лише кінець запиту, який Stop перервав.
    void SetExchangeHandler(ExchangeHandler);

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

    // Віддати подію обробнику обміну. Кликати поза m_ і framerMutex_; винятків назовні немає.
    void Emit(const ExchangeEvent& event) const noexcept;
    // Байти, які викинув Reset кадрувальника; 0 - події немає.
    void EmitIncomplete(std::size_t bytes) const noexcept;
    // Спроба з'єднання: початок і підсумок. Підсумок на спробу один - хто приніс його першим: стан транспорту
    // приходить з іншого потоку й може запізнитись за межу очікування.
    void BeginConnect();
    void EndConnect(TransportFailure failure);

    // Стан однієї доріжки запиту.
    struct Pending {
        bool active = false;                 ///< запит зарезервував доріжку
        bool done = false;                   ///< результат уже виставлено (одним джерелом)
        std::vector<uint8_t> payload;        ///< payload для матчингу класифікатором
        std::uint64_t epoch = 0;             ///< генерація на момент резервації (stale-guard)
        std::uint64_t number = 0;            ///< номер запиту в сесії, від 1
        bool poll = false;                   ///< опитування; рахується, лише коли є обробник обміну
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
    std::uint64_t lastRequest_ = 0;   ///< номер останнього запиту
    bool connectPending_ = false;     ///< спроба з'єднання триває, її підсумку ще не віддано
    std::chrono::steady_clock::time_point connectStarted_{};
    bool closingByUs_ = false;        ///< супервізор вирішив закрити саме це з'єднання; нове з'єднання знімає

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
    ExchangeHandler exchangeHandler_;   ///< після Start незмінний, тож читається без замка

    bool started_ = false;
};
