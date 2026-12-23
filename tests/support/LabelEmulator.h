#pragma once
#include <mutex>
#include <string>
#include "TestTcpServer.h"

// Простий TCP-емулятор-захоплювач ZPL (лише тести).
// Накопичує СИРИЙ вхідний потік у буфер (без 0x00-кадрування — принтер приймає
// ZPL суцільним потоком). З'єднання обслуговує по одному, як принтер.
// API дзеркалить TerminalEmulator у частині Start/Stop/Port, але простіший:
// нема responder-ів, лише LastZpl() повертає накопичене.
class LabelEmulator {
public:
    ~LabelEmulator() { Stop(); }

    bool Start() { return Start(0); }
    bool Start(int port);                 // port==0 -> ефемерний
    int Port() const { return server_.Port(); }
    void Stop() { server_.Stop(); }

    // Повертає накопичений вхідний буфер (усі байти, прийняті від клієнта).
    std::string LastZpl() const;

private:
    void Serve(TestTcpConnection& connection);

    std::mutex serveMutex_;               // черга з'єднань: байти двох клієнтів не перемішуються
    mutable std::mutex bufMutex_;
    std::string buffer_;                  // накопичений сирий потік
    TestTcpServer server_;                // останнім: руйнується першим, доки живі поля обробника
};
