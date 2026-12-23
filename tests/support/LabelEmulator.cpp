#include "LabelEmulator.h"

bool LabelEmulator::Start(int port) {
    return server_.Start(port, [this](TestTcpConnection& connection) { Serve(connection); });
}

std::string LabelEmulator::LastZpl() const {
    std::lock_guard<std::mutex> lk(bufMutex_);
    return buffer_;
}

void LabelEmulator::Serve(TestTcpConnection& connection) {
    std::lock_guard<std::mutex> turn(serveMutex_);
    char tmp[4096];
    for (;;) {
        const int n = connection.Read(tmp, static_cast<int>(sizeof(tmp)), 1000);
        if (n < 0) return;
        std::lock_guard<std::mutex> lk(bufMutex_);
        buffer_.append(tmp, static_cast<size_t>(n));
    }
}
