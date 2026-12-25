#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "../transport/ExchangeEvent.h"
#include "ExchangeJournal.h"
#include "HidingRules.h"

/// Поля подій обміну, однакові в принтера й терміналів.
namespace ExchangeFields {

/// addr за правилом рушія (інакше позначка) і port, коли він є.
Hiding::Json Address(const Hiding::Rule& rule, const std::string& address, std::optional<int> port = std::nullopt);
/// address, ms, error; failure == nullptr - успіх.
Hiding::Json Connect(Hiding::Json address, std::chrono::milliseconds duration, const TransportFailure* failure);

} // namespace ExchangeFields

/// Обмін термінала в журналі: подія DeviceSession -> поля, приховані таблицею протоколу. Один на драйвер і переживає його
/// сесії: оголошувати раніше за них. Іншого шляху від тіла кадру до журналу немає.
class TerminalExchange {
public:
    /// Що про протокол треба знати журналу.
    struct Protocol {
        const Hiding::Table& frames;                              ///< правила кадрів, статична таблиця
        std::string (*requestMethod)(const std::vector<uint8_t>& payload);   ///< метод запиту; не розібрано - порожньо
        bool hasLrc = false;                                      ///< кадр має контрольну суму: bad дістає lrcOk
    };

    TerminalExchange(unsigned object, const Protocol& protocol) : journal_(object), protocol_(protocol) {}

    /// Обробник для нової сесії з цією адресою (ExchangeFields::Address); об'єкт мусить пережити сесію.
    ExchangeHandler ForSession(Hiding::Json address);
    /// Дописати чергу: Отключить, після закриття сесії й поза замками, на яких чекає операція.
    void Flush() noexcept { journal_.Flush(); }

private:
    struct Session;

    ExchangeJournal       journal_;
    const Protocol        protocol_;
    std::atomic<uint64_t> sessions_{ 0 };
};
