#include "TerminalEmulator.h"

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {
// Одноразовий запис кадрів (ECR_WIRE_TRANSCRIPT=<файл>) - спільний на процес.
struct WireFile {
    std::mutex mutex;
    FILE* file = nullptr;
    std::string scenario, written, lastPoll;
    WireFile() {
        if (const char* path = std::getenv("ECR_WIRE_TRANSCRIPT")) fopen_s(&file, path, "wb");
    }
    ~WireFile() { if (file) std::fclose(file); }
};
WireFile& Wire() { static WireFile wire; return wire; }
}

void TerminalEmulator::SetScenario(const std::string& name) {
    WireFile& w = Wire();
    std::lock_guard<std::mutex> lk(w.mutex);
    w.scenario = name;
    w.lastPoll.clear();
}

// Поспіль однакові getLastStatMsgCode згортаються: їх кількість задає час, а не код.
void TerminalEmulator::WriteTranscript(int connection, const std::string& bytes) {
    WireFile& w = Wire();
    std::lock_guard<std::mutex> lk(w.mutex);
    if (!w.file) return;
    std::string line = "c" + std::to_string(connection) + " ";
    for (const char ch : bytes) {
        if (ch == 0) line += "\\0";
        else line += ch;
    }
    if (line.find("\"getLastStatMsgCode\"") != std::string::npos) {
        if (line == w.lastPoll) return;
        w.lastPoll = line;
    } else {
        w.lastPoll.clear();
    }
    if (w.written != w.scenario) {
        w.written = w.scenario;
        std::fprintf(w.file, "== %s\n", w.scenario.c_str());
    }
    std::fprintf(w.file, "%s\n", line.c_str());
    std::fflush(w.file);
}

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
        const int connectionNo = ++connections_;
        { std::lock_guard<std::mutex> lk(sendMutex_); current_ = &connection; }
        std::string buffer;
        std::string leading;                       // 0x00 перед кадром - частина байтів на дроті
        char tmp[4096];
        for (;;) {
            const int n = connection.Read(tmp, static_cast<int>(sizeof(tmp)), 1000);
            if (n < 0) break;                     // клієнт закрив (dc еталонної схеми) або обрив
            for (int i = 0; i < n; ++i) {
                if (tmp[i] != 0) { buffer.push_back(tmp[i]); continue; }
                if (buffer.empty()) { leading.push_back('\0'); continue; }
                const std::string wire = leading + buffer + '\0';
                WriteTranscript(connectionNo, wire);
                if (observer_) observer_(connectionNo, wire);
                workers.emplace_back([this, &connection, frame = buffer] { HandleFrame(connection, frame); });
                buffer.clear();
                leading.clear();
            }
        }
        { std::lock_guard<std::mutex> lk(sendMutex_); current_ = nullptr; }
        connection.Close();                       // клієнт бачить обрив, не чекаючи на responder-и
    }
    for (auto& worker : workers) worker.join();
}

bool TerminalEmulator::SendLate(const std::string& response) {
    Log("SEND (пізня відповідь) " + response);
    std::lock_guard<std::mutex> lk(sendMutex_);
    return current_ && current_->Send(response + '\0');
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
