#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// Основа тестового TCP-сервера, що вдає зовнішній пристрій (лише тести): приймає з'єднання на
// 127.0.0.1, рве їх за командою й чисто зупиняється. Жодного байта даних не читає сама - кадр,
// стани й відповіді належать емулятору. Коду з src/ не бере: інакше емулятор перевіряв би його ним же.

/// Одне прийняте з'єднання. Живе, доки працює його обробник; в інші потоки за межі обробника не віддавати.
class TestTcpConnection {
public:
    /// > 0 - прочитано байтів; 0 - тайм-аут; -1 - з'єднання закрито (ким завгодно).
    int Read(char* buffer, int size, int timeoutMs);
    /// Надіслати все. Потокобезпечно; false - з'єднання вже не приймає.
    bool Send(const std::string& bytes);
    /// Обірвати (shutdown). Сокет закриває сервер, коли обробник повернувся.
    void Close();

private:
    friend class TestTcpServer;
    struct State;
    explicit TestTcpConnection(State& state) : state_(state) {}
    State& state_;
};

/// Порт, на якому ніхто не слухає. Зайнятий bind без listen, доки живий об'єкт: connect на нього відмовляє,
/// а інший сокет, слухач зокрема, його не отримає (#137).
class DeadPort {
public:
    DeadPort();
    ~DeadPort();
    DeadPort(const DeadPort&) = delete;
    DeadPort& operator=(const DeadPort&) = delete;
    int Port() const { return port_; }         // 0 - зайняти не вдалося

private:
    std::uintptr_t socket_;
    int port_ = 0;
};

class TestTcpServer {
public:
    /// Викликається у власному потоці на кожне з'єднання; повернення закриває з'єднання.
    using Handler = std::function<void(TestTcpConnection&)>;

    TestTcpServer();
    ~TestTcpServer();
    TestTcpServer(const TestTcpServer&) = delete;
    TestTcpServer& operator=(const TestTcpServer&) = delete;

    bool Start(int port, Handler handler);     // port 0 - вільний; SO_REUSEADDR свідомо не ставиться
    int Port() const;
    void Stop();                               // рве з'єднання й чекає на всі обробники
    bool SetOnline(bool on);                   // false: не слухати й розірвати; true: той самий порт
    void DropAll();                            // лише shutdown, без очікування - можна кликати під своїм замком
    int Connections() const;                   // прийнято від старту

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
