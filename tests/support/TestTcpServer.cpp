// pch НЕ підключаємо (правило tests/).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "TestTcpServer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

struct TestTcpConnection::State {
    SOCKET socket = INVALID_SOCKET;
    std::mutex sendMutex;
    std::atomic<bool> dropped{ false };

    // Прапор обов'язковий: на Windows власний shutdown не будить select - без нього обробник
    // чекав би, доки другий бік сам не закриє сокет.
    void Drop() {
        dropped = true;
        shutdown(socket, SD_BOTH);
    }
};

int TestTcpConnection::Read(char* buffer, int size, int timeoutMs) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (state_.dropped) return -1;
        const auto left = std::chrono::duration_cast<std::chrono::microseconds>(until - std::chrono::steady_clock::now());
        fd_set set;
        FD_ZERO(&set);
        FD_SET(state_.socket, &set);
        timeval wait{ 0, static_cast<long>(std::max<long long>(0, std::min<long long>(left.count(), 10000))) };
        const int ready = select(0, &set, nullptr, nullptr, &wait);
        if (ready < 0) return -1;
        if (ready > 0) {
            const int n = recv(state_.socket, buffer, size, 0);
            return n > 0 ? n : -1;
        }
        if (std::chrono::steady_clock::now() >= until) return state_.dropped ? -1 : 0;
    }
}

bool TestTcpConnection::Send(const std::string& bytes) {
    std::lock_guard<std::mutex> lock(state_.sendMutex);
    for (size_t sent = 0; sent < bytes.size();) {
        const int n = send(state_.socket, bytes.data() + sent, static_cast<int>(bytes.size() - sent), 0);
        if (n <= 0) return false;
        sent += n;
    }
    return true;
}

void TestTcpConnection::Close() { state_.Drop(); }

DeadPort::DeadPort() {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    socket_ = s;
    // Саме 0.0.0.0 і SO_EXCLUSIVEADDRUSE: поруч із bind на 127.0.0.1 чужий слухач на 0.0.0.0 того самого
    // порту піднімається, і з'єднання на 127.0.0.1 вдається.
    const BOOL exclusive = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    int size = sizeof(address);
    if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0
        && getsockname(s, reinterpret_cast<sockaddr*>(&address), &size) == 0)
        port_ = ntohs(address.sin_port);
}

DeadPort::~DeadPort() {
    closesocket(static_cast<SOCKET>(socket_));
    WSACleanup();
}

struct TestTcpServer::Impl {
    mutable std::mutex mutex;
    Handler handler;
    SOCKET listener = INVALID_SOCKET;
    std::set<std::shared_ptr<TestTcpConnection::State>> clients;
    std::vector<std::thread> threads;
    std::thread acceptThread;
    bool running = false;
    bool wsa = false;
    int port = 0;
    int connections = 0;

    bool Listen() {
        const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<u_short>(port));
        u_long nonBlocking = 1;
        if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(s, SOMAXCONN) != 0
            || ioctlsocket(s, FIONBIO, &nonBlocking) != 0) {
            closesocket(s);
            return false;
        }
        int size = sizeof(address);
        getsockname(s, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        listener = s;
        return true;
    }

    void CloseListener() {
        if (listener != INVALID_SOCKET) closesocket(listener);
        listener = INVALID_SOCKET;
    }

    void DropAll() {
        for (const auto& client : clients) client->Drop();
    }

    void Run(const std::shared_ptr<TestTcpConnection::State>& state) {
        TestTcpConnection connection(*state);
        handler(connection);
        std::lock_guard<std::mutex> lock(mutex);
        clients.erase(state);          // після цього DropAll сокет не чіпає - можна закривати
        shutdown(state->socket, SD_BOTH);
        closesocket(state->socket);
    }

    // Під замком: забрати з черги всіх, чий connect() уже завершився.
    void AcceptPending() {
        while (listener != INVALID_SOCKET) {
            const SOCKET s = accept(listener, nullptr, nullptr);
            if (s == INVALID_SOCKET) return;
            u_long blocking = 0;                    // прийнятий сокет успадковує неблокувальний режим
            ioctlsocket(s, FIONBIO, &blocking);
            auto state = std::make_shared<TestTcpConnection::State>();
            state->socket = s;
            clients.insert(state);
            ++connections;
            threads.emplace_back([this, state] { Run(state); });
        }
    }

    void Accept() {
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!running) return;
                AcceptPending();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
};

TestTcpServer::TestTcpServer() : impl_(std::make_unique<Impl>()) {}
TestTcpServer::~TestTcpServer() { Stop(); }

bool TestTcpServer::Start(int port, Handler handler) {
    WSADATA data;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->running) return false;
    if (!impl_->wsa) impl_->wsa = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    impl_->port = port;
    impl_->handler = std::move(handler);
    if (!impl_->wsa || !impl_->Listen()) return false;
    impl_->running = true;
    impl_->acceptThread = std::thread([this] { impl_->Accept(); });
    return true;
}

void TestTcpServer::Stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->running = false;
        impl_->CloseListener();
        impl_->DropAll();
    }
    if (impl_->acceptThread.joinable()) impl_->acceptThread.join();
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        threads.swap(impl_->threads);
    }
    for (auto& thread : threads) thread.join();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->wsa) WSACleanup();
    impl_->wsa = false;
}

int TestTcpServer::Port() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->port;
}

bool TestTcpServer::SetOnline(bool on) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!on) {
        impl_->AcceptPending();
        impl_->CloseListener();
        impl_->DropAll();
        return true;
    }
    return impl_->listener != INVALID_SOCKET || (impl_->running && impl_->Listen());
}

void TestTcpServer::DropAll() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // Клієнт, якому connect() уже вдався, для тесту з'єднаний - обрив мусить зачепити і його.
    if (impl_->running) impl_->AcceptPending();
    impl_->DropAll();
}

int TestTcpServer::Connections() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->connections;
}
