#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>
#include "TestTcpServer.h"

// Протокол-обізнаний емулятор термінала ПриватБанк (лише тести).
// З'єднання на localhost обслуговує по одному: ріже вхід по 0x00, парсить method,
// викликає зареєстрований responder і шле його відповідь кадром із 0x00.
// TCP-частина (прийом, обрив, зупинка) - TestTcpServer.
class TerminalEmulator {
public:
    using Responder = std::function<std::string(const nlohmann::json& request)>;

    ~TerminalEmulator() { Stop(); }
    bool Start() { return Start(0); }
    bool Start(int port);
    int Port() const { return server_.Port(); }
    void Stop() { server_.Stop(); }   // чекає й на responder-и, що ще працюють

    /// Зареєструвати відповідь на кадр із заданим method (responder повертає JSON-рядок).
    void OnRequest(std::string method, Responder responder) { handlers_[std::move(method)] = std::move(responder); }

    /// Логер обміну (RECV/SEND). Опційно: standalone-емулятор друкує в консоль, тести — не ставлять.
    using Logger = std::function<void(const std::string&)>;
    void SetLog(Logger log) { log_ = std::move(log); }

    /// Розірвати активне з'єднання з боку «термінала» (моделювання обриву). Наступний
    /// accept емулятор робить сам - реконект драйвера обслуговується без додаткових дій.
    void DropConnection() { server_.DropAll(); }

    /// Закрити з'єднання ОДРАЗУ після відправки наступної відповіді: «термінал відповів
    /// і зник». Без цього сценарій «Ping-відповідь + негайний обрив» недетермінований.
    void DropAfterNextResponse() { dropAfterResponse_.store(true); }

private:
    void Serve(TestTcpConnection& connection);
    void HandleFrame(TestTcpConnection& connection, const std::string& frame);
    void Log(const std::string& line);

    std::map<std::string, Responder> handlers_;
    std::mutex serveMutex_;      ///< черга з'єднань: наступне читається, коли попереднє скінчило читати
    std::mutex sendMutex_;       ///< відповідь і обрив по ній - неподільні щодо інших worker-ів

    Logger log_;                 ///< опційний логер обміну (nullptr → не логуємо)
    std::mutex logMutex_;        ///< серіалізація рядків логу з конкурентних worker-ів

    std::atomic<bool> dropAfterResponse_{ false };
    TestTcpServer server_;       ///< останнім: руйнується першим, доки живі поля обробника
};
