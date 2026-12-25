#include "../../core/pch.h"
#include "SsiLink.h"
#include "SsiClassifier.h"
#include "SsiFramer.h"
#include "SsiOutcome.h"
#include "../../transport/DeviceSession.h"
#include "../../transport/Transport_TCP.h"
#include "../../helpers/ServiceTools.h"

#include <algorithm>
#include <thread>

/**
 * @file SsiLink.cpp
 * @brief Реалізація зв'язку з терміналом SSI (спека SSI §5.3.1, §5.3.2).
 */

SsiLink::SsiLink(SsiLinkTimings timings) : timings_(timings) {}

SsiLink::~SsiLink() { Close(); }

bool SsiLink::Open(const std::string& host, int port) {
    Close();
    host_ = host;
    port_ = port;
    closed_ = false;
    return EnsureSession();
}

void SsiLink::Close() {
    closed_ = true;
    Drop(/*abortive=*/false);
    answered_ = false;
}

bool SsiLink::EnsureSession(int limitMs) {
    if (closed_) return false;
    if (session_) {
        if (session_->IsConnected() &&
            Clock::now() - lastActivity_ <= std::chrono::milliseconds(timings_.idleMs))
            return true;
        Drop(/*abortive=*/false);
    }
    const int connectMs = (std::min)(timings_.connectMs, limitMs);
    if (connectMs <= 0) return false;

    auto transport = std::make_unique<TransportTCP>(host_, port_, connectMs);
    TransportTCP* const raw = transport.get();
    SessionConfig config;
    config.autoReconnect = false;   // перевідкриває лише EnsureSession, до відправки
    config.primaryTimeoutMs = timings_.replyMs;
    config.connectDeadlineMs = connectMs;
    auto session = std::make_unique<DeviceSession>(std::move(transport), std::make_unique<SsiFramer>(),
                                                   std::make_unique<SsiClassifier>(), config);
    if (!session->Start()) {
        answered_ = false;
        return false;   // деструктор зупиняє потоки невдалої сесії
    }

    lastActivity_ = Clock::now();
    std::lock_guard<std::mutex> lock(sessionMutex_);
    session_ = std::move(session);
    transport_ = raw;
    return true;
}

SsiAskResult SsiLink::Send(const std::string& method, const nlohmann::ordered_json& params, int limitMs) {
    SsiAskResult result;
    const std::vector<uint8_t> payload = SsiCodec::Request(method, params);
    // Перевіряємо самі: порожній кадр від Wrap сесія надіслала б і чекала б відповіді до тайм-ауту.
    if (payload.size() > SsiFramer::kMaxDataBytes) {
        NEUTRAL_REPORT_ERROR("SsiLink", "Запит " + method + " не вміщується в кадр, байтів: " +
                             std::to_string(payload.size()));
        result.status = SsiAskStatus::TooLarge;
        return result;
    }
    if (limitMs <= 0) return result;
    if (!session_) {
        answered_ = false;
        return result;
    }

    // Пауза теж витрачає ліміт викликача.
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(limitMs);
    std::this_thread::sleep_until((std::min)(lastReply_ + std::chrono::milliseconds(timings_.pauseMs), deadline));
    // Угору: відповідь, що вийшла раніше за ліміт, викликач прочитав би як обрив.
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
    const int timeout = static_cast<int>((std::min)(static_cast<long long>(timings_.replyMs), static_cast<long long>(left)));
    if (timeout <= 0) return result;
    if (trace_) {
        NEUTRAL_REPORT_INFO("SsiLink", "Запит: " + SsiMaskForLog({ payload.begin(), payload.end() }));
    }

    const RequestResult reply = session_->RequestPrimary(payload, timeout);
    lastActivity_ = Clock::now();

    if (reply.status == RequestStatus::Response) {
        lastReply_ = lastActivity_;
        SsiResponse response = SsiCodec::Parse(reply.frame);
        if (trace_) {
            NEUTRAL_REPORT_INFO("SsiLink", "Відповідь: " + (response.valid
                ? SsiMaskForLog(response.raw)
                : "не розібрано, байтів " + std::to_string(reply.frame.size())));
        }
        // "unknown" - помилка кадру: нею термінал відповідає на будь-який запит.
        if (response.valid && (response.method == method || response.method == "unknown")) {
            result.status = SsiAskStatus::Answer;
            result.response = std::move(response);
        } else {
            NEUTRAL_REPORT_WARN("SsiLink", "Непридатна відповідь на " + method);
            result.status = SsiAskStatus::BadResponse;
        }
    } else {
        NEUTRAL_REPORT_WARN("SsiLink", "Немає відповіді на " + method);
    }

    answered_ = result.status == SsiAskStatus::Answer;
    // Без придатної відповіді сесію не лишаємо: пізній кадр потрапив би в наступний запит.
    if (!answered_) Drop(/*abortive=*/true);
    return result;
}

SsiAskResult SsiLink::Ask(const std::string& method, const nlohmann::ordered_json& params, int limitMs) {
    if (limitMs <= 0) return {};
    const Clock::time_point started = Clock::now();
    EnsureSession(limitMs);   // не вдалося - Send віддасть "немає відповіді"
    // З'єднання теж витрачає ліміт викликача; залишок не додатний - Send нічого не надішле.
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    return Send(method, params, limitMs - static_cast<int>(spent.count()));
}

void SsiLink::Drop(bool abortive) {
    std::unique_ptr<DeviceSession> dead;
    {
        std::lock_guard<std::mutex> lock(sessionMutex_);
        dead = std::move(session_);
    }
    if (!dead) return;
    // Звичайне закриття лишило б ОС право дослати команду зі старого сокета.
    if (abortive) transport_->SetAbortiveClose(true);
    transport_ = nullptr;
    dead->Stop();   // поза замком: чекає потоки сесії
}

bool SsiLink::IsChannelOpen() const {
    std::lock_guard<std::mutex> lock(sessionMutex_);
    return session_ && session_->IsConnected();
}

bool SsiLink::LastAnswered() const { return answered_; }

bool SsiLink::IsClosed() const { return closed_; }

void SsiLink::SetTrace(bool on) { trace_ = on; }
