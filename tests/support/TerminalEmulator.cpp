#include "TerminalEmulator.h"

#include <thread>
#include <vector>

bool TerminalEmulator::Start(int port) {
    return server_.Start(port, [this](TestTcpConnection& connection) { Serve(connection); });
}

// Асинхронна обробка: на КОЖЕН повний кадр - окремий worker-потік (responder може блокувати),
// тож повільна primary-операція не зупиняє читання наступних кадрів (poller, interrupt).
// Worker-и тримають connection, тому обробник чекає на них перед поверненням.
void TerminalEmulator::Serve(TestTcpConnection& connection) {
    std::vector<std::thread> workers;
    {
        std::lock_guard<std::mutex> turn(serveMutex_);
        std::string buffer;
        char tmp[4096];
        for (;;) {
            const int n = connection.Read(tmp, static_cast<int>(sizeof(tmp)), 1000);
            if (n < 0) break;                     // клієнт закрив (dc еталонної схеми) або обрив
            for (int i = 0; i < n; ++i) {
                if (tmp[i] != 0) { buffer.push_back(tmp[i]); continue; }
                if (!buffer.empty())
                    workers.emplace_back([this, &connection, frame = buffer] { HandleFrame(connection, frame); });
                buffer.clear();
            }
        }
        connection.Close();                       // клієнт бачить обрив, не чекаючи на responder-и
    }
    for (auto& worker : workers) worker.join();
}

void TerminalEmulator::Log(const std::string& line) {
    if (!log_) return;
    std::lock_guard<std::mutex> lk(logMutex_);
    log_(line);
}

void TerminalEmulator::HandleFrame(TestTcpConnection& connection, const std::string& frame) {
    auto j = nlohmann::json::parse(frame, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { Log("RECV (невалідний JSON): " + frame); return; }
    std::string method = j.value("method", std::string{});
    Log("RECV [" + method + "] " + frame);
    auto it = handlers_.find(method);
    if (it == handlers_.end()) { Log("  -> нема сценарію для [" + method + "], мовчимо"); return; }

    std::string resp = it->second(j);
    if (resp.empty()) { Log("  -> responder без відповіді"); return; }
    Log("SEND " + resp);
    resp.push_back('\0');                                  // термінатор кадру
    std::lock_guard<std::mutex> lk(sendMutex_);
    connection.Send(resp);
    if (dropAfterResponse_.exchange(false)) connection.Close();   // FIN ПІСЛЯ вже відправлених байтів
}
