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
    int Connections() const { return server_.Connections(); }   ///< прийнято від старту

    /// Надіслати кадр (JSON без термінатора) у теперішнє з'єднання без запиту: пізня відповідь термінала на команду,
    /// яку він отримав раніше, можливо ще в попередньому з'єднанні. false - з'єднання немає.
    bool SendLate(const std::string& response);

    /// Закрити з'єднання ОДРАЗУ після відправки наступної відповіді: «термінал відповів
    /// і зник». Без цього сценарій «Ping-відповідь + негайний обрив» недетермінований.
    void DropAfterNextResponse() { dropAfterResponse_.store(true); }

    /// Спостерігач кадрів клієнта: байти як на дроті (з провідними й кінцевим 0x00) у порядку читання;
    /// connection - номер прийнятого з'єднання від 1 (межі сесій драйвера). Кличеться з потоку читання ДО responder-а; ставити ДО Start().
    using FrameObserver = std::function<void(int connection, const std::string& bytes)>;
    void SetFrameObserver(FrameObserver observer) { observer_ = std::move(observer); }

    /// Назва сценарію для одноразового запису кадрів усіх емуляторів процесу у файл зі змінної
    /// середовища ECR_WIRE_TRANSCRIPT. Без змінної - нічого не робить.
    static void SetScenario(const std::string& name);

private:
    void Serve(TestTcpConnection& connection);
    void HandleFrame(TestTcpConnection& connection, const std::string& frame);
    void Log(const std::string& line);
    static void WriteTranscript(int connection, const std::string& bytes);

    std::map<std::string, Responder> handlers_;
    std::mutex serveMutex_;      ///< черга з'єднань: наступне читається, коли попереднє скінчило читати
    std::mutex sendMutex_;       ///< відповідь і обрив по ній - неподільні щодо інших worker-ів

    Logger log_;                 ///< опційний логер обміну (nullptr → не логуємо)
    std::mutex logMutex_;        ///< серіалізація рядків логу з конкурентних worker-ів

    FrameObserver observer_;
    int connections_ = 0;        ///< номер прийнятого з'єднання (під serveMutex_)
    TestTcpConnection* current_ = nullptr;   ///< з'єднання, яке зараз читають (під sendMutex_)

    std::atomic<bool> dropAfterResponse_{ false };
    TestTcpServer server_;       ///< останнім: руйнується першим, доки живі поля обробника
};
