// pch НЕ підключаємо (правило tests/).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "TestTcpServer.h"

#include <chrono>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

struct TestTcpConnection::State {
    SOCKET socket = INVALID_SOCKET;
    std::mutex sendMutex;
};

int TestTcpConnection::Read(char* buffer, int size, int timeoutMs) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(state_.socket, &set);
    timeval wait{ timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
    const int ready = select(0, &set, nullptr, nullptr, &wait);
    if (ready == 0) return 0;
    const int n = ready > 0 ? recv(state_.socket, buffer, size, 0) : -1;
    return n > 0 ? n : -1;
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

void TestTcpConnection::Close() { shutdown(state_.socket, SD_BOTH); }

struct TestTcpServer::Impl {
    mutable std::mutex mutex;
    Handler handler;
    SOCKET listener = INVALID_SOCKET;
    std::set<SOCKET> clients;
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
        for (SOCKET s : clients) shutdown(s, SD_BOTH);
    }

    void Run(SOCKET s) {
        TestTcpConnection::State state;
        state.socket = s;
        TestTcpConnection connection(state);
        handler(connection);
        std::lock_guard<std::mutex> lock(mutex);
        clients.erase(s);
        shutdown(s, SD_BOTH);
        closesocket(s);
    }

    void Accept() {
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!running) return;
                const SOCKET s = listener == INVALID_SOCKET ? INVALID_SOCKET : accept(listener, nullptr, nullptr);
                if (s != INVALID_SOCKET) {
                    u_long blocking = 0;            // прийнятий сокет успадковує неблокувальний режим
                    ioctlsocket(s, FIONBIO, &blocking);
                    clients.insert(s);
                    ++connections;
                    threads.emplace_back([this, s] { Run(s); });
                }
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
        impl_->CloseListener();
        impl_->DropAll();
        return true;
    }
    return impl_->listener != INVALID_SOCKET || (impl_->running && impl_->Listen());
}

void TestTcpServer::DropAll() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->DropAll();
}

int TestTcpServer::Connections() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->connections;
}
