#include "../core/pch.h"
#include "DeviceExchange.h"

#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <utility>

using Hiding::Json;

namespace {

/// Причина невдалого connect у журналі.
std::string ConnectError(const TransportFailure& failure) {
    switch (failure.kind) {
    case TransportFailureKind::Timeout:   return "timeout";
    case TransportFailureKind::Refused:   return "refused";
    case TransportFailureKind::Address:   return "address";
    case TransportFailureKind::Cancelled: return "cancelled";
    case TransportFailureKind::None:      return "error:-1";   // транспорт причини не назвав
    default:                              return "error:" + std::to_string(failure.code);
    }
}

const char* DropReason(FrameDropReason reason) {
    switch (reason) {
    case FrameDropReason::Lrc:      return "lrc";
    case FrameDropReason::Overflow: return "overflow";
    default:                        return "garbage";
    }
}

/// FNV-1a 64 із випадковою сіллю процесу: лише щоб порівняти два кадри в пам'яті, у файл не йде.
uint64_t FrameHash(const std::vector<uint8_t>& frame) {
    static const uint64_t salt = [] {
        std::random_device random;
        return static_cast<uint64_t>(random()) << 32 | random();
    }();
    uint64_t hash = salt;
    for (const uint8_t byte : frame) hash = (hash ^ byte) * 0x100000001b3ull;
    return hash;
}

} // namespace

Json ExchangeFields::Address(const Hiding::Rule& rule, const std::string& address, std::optional<int> port) {
    Json fields{ { "addr", Hiding::Allows(rule, address) ? Json(address) : Hiding::Marker(address) } };
    if (port) fields["port"] = *port;
    return fields;
}

Json ExchangeFields::Connect(Json address, std::chrono::milliseconds duration, const TransportFailure* failure) {
    address["ms"] = duration.count();
    address["error"] = failure ? Json(ConnectError(*failure)) : Json();
    return address;
}

/// Стан однієї сесії; живе в її обробнику.
struct TerminalExchange::Session {
    Session(ExchangeJournal& journal, const Protocol& protocol, uint64_t number, Json address)
        : journal(journal), protocol(protocol), number(number), address(std::move(address)) {}

    void On(const ExchangeEvent& event) {
        const Journal::Moment at{ event.at.steady, event.at.wall };
        switch (event.kind) {
        case ExchangeKind::Connect:
            journal.PutConnect(at, [&] {
                const bool failed = event.failure.kind != TransportFailureKind::None;
                return ExchangeFields::Connect(address, event.duration, failed ? &event.failure : nullptr);
            });
            break;
        case ExchangeKind::Close:
            journal.Put("close", at, [&] { return Json{ { "by", event.byPeer ? "peer" : "component" } }; });
            break;
        case ExchangeKind::Tx: {
            const auto fields = [&] {
                const std::string method = protocol.requestMethod(*event.data);
                Remember(event.request, method);
                return Body(Json::object(), method, *event.data);
            };
            if (event.poll) journal.PutPoll({ number, event.request }, at, fields);
            else journal.Put("tx", at, fields);
            break;
        }
        case ExchangeKind::Rx: {
            if (event.poll && event.state == ExchangeRxState::Frame)
                journal.PutPollAnswer({ number, event.request }, at, [&] {
                    return ExchangeJournal::PollAnswer{ Received(event), FrameHash(*event.data) };
                });
            else journal.Put("rx", at, [&] { return Received(event); });
            break;
        }
        }
    }

private:
    Json Received(const ExchangeEvent& event) {
        const std::string method = Take(event.request);
        switch (event.state) {
        case ExchangeRxState::Frame:   return Body({ { "state", "frame" } }, method, *event.data);
        case ExchangeRxState::Closed:  return { { "state", "closed" } };
        case ExchangeRxState::Timeout: return { { "state", "timeout" } };
        case ExchangeRxState::Error:   return { { "state", "error:" + std::to_string(event.code) } };
        case ExchangeRxState::Incomplete: return { { "state", "incomplete" }, { "bytes", event.bytes } };
        default: break;
        }
        Json bad{ { "state", "bad" }, { "reason", DropReason(event.reason) }, { "bytes", event.bytes } };
        if (protocol.hasLrc) bad["lrcOk"] = event.reason != FrameDropReason::Lrc;
        return bad;
    }

    /// Єдине місце, де тіло кадру стає полем журналу.
    Json Body(Json fields, const std::string& method, const std::vector<uint8_t>& data) const {
        fields["len"] = data.size();
        fields["json"] = Hiding::Hide(protocol.frames, method, Hiding::Place::Frame, std::string(data.begin(), data.end()));
        return fields;
    }

    void Remember(uint64_t request, const std::string& method) {
        // Одночасно живих запитів два. Свого rx не дістає запит, який відхилив спільний кадр, тож старі прибираємо самі.
        constexpr size_t kMaxRequests = 8;
        std::lock_guard<std::mutex> lock(mutex);
        methods[request] = method;
        while (methods.size() > kMaxRequests) methods.erase(methods.begin());
    }

    /// Метод запиту; кадр без запиту чи tx, якого журнал не бачив, - порожньо.
    std::string Take(uint64_t request) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = methods.find(request);
        if (found == methods.end()) return {};
        std::string method = std::move(found->second);
        methods.erase(found);
        return method;
    }

    ExchangeJournal& journal;
    const Protocol& protocol;
    const uint64_t number;
    const Json address;

    std::mutex mutex;                          // лише methods
    std::map<uint64_t, std::string> methods;   // номер запиту -> його метод: rx приходить з іншого потоку
};

ExchangeHandler TerminalExchange::ForSession(Json address) {
    auto session = std::make_shared<Session>(journal_, protocol_, ++sessions_, std::move(address));
    return [session](const ExchangeEvent& event) { session->On(event); };
}
