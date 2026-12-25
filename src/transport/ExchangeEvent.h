#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "IFramer.h"
#include "Transport.h"

/**
 * @file ExchangeEvent.h
 * @brief Подія обміну сесії з пристроєм. Про журнал і протокол не знає.
 *
 * Порядок між потоками читати за моментом: події різних потоків ідуть до обробника незалежно.
 */

/// Коли подія сталась, а не коли її віддано обробнику.
struct ExchangeMoment {
    std::chrono::steady_clock::time_point steady;
    std::chrono::system_clock::time_point wall;

    static ExchangeMoment Now() { return { std::chrono::steady_clock::now(), std::chrono::system_clock::now() }; }
};

enum class ExchangeKind { Connect, Close, Tx, Rx };

/// Що означає rx. Frame - кадр пристрою, рівно один на кожен кадр. Closed, Timeout, Error - кінець запиту без кадру.
/// Incomplete і Bad - байти, що кадром не стали; до запиту не належать.
enum class ExchangeRxState { Frame, Incomplete, Closed, Timeout, Error, Bad };

struct ExchangeEvent {
    ExchangeKind   kind = ExchangeKind::Rx;
    ExchangeMoment at;

    // tx, rx
    std::uint64_t request = 0;   ///< номер запиту в сесії; 0 - події запит не належить
    bool          poll = false;  ///< запит - опитування (IFrameClassifier::IsPoll)
    const std::vector<uint8_t>* data = nullptr;   ///< тіло без обрамлення: tx і rx Frame; чинне лише під час виклику

    // rx
    ExchangeRxState state = ExchangeRxState::Frame;
    int             code = 0;                              ///< Error: код ОС, -1 - причини немає
    FrameDropReason reason = FrameDropReason::Garbage;     ///< Bad
    std::size_t     bytes = 0;                             ///< Bad, Incomplete: скільки байтів відкинуто, з обрамленням

    // connect
    std::chrono::milliseconds duration{ 0 };   ///< від початку спроби
    TransportFailure          failure;         ///< kind None - успіх

    // close
    bool byPeer = false;   ///< false - закрила сесія
};

using ExchangeHandler = std::function<void(const ExchangeEvent&)>;
