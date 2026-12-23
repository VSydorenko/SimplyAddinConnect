#pragma once
// Суми на дроті SSI - рядок копійок без роздільників ("100" = 1,00 грн), спека SSI §5.2.2.
#include "../../platform/MoneyFormat.h"

#include <cmath>
#include <cstddef>
#include <string>

/// Найбільша сума - 99 999 999,99: межа наша, суми каси більші не бувають.
constexpr long long kSsiMaxKopecks = 9999999999LL;

/// double -> рядок копійок. false (BAD_INPUT): не число, сума <= 0 після округлення чи понад межу.
inline bool TrySsiAmountToWire(double amount, std::string& out) {
    // Груба перевірка до llround: за межами long long його результат не визначений.
    if (!std::isfinite(amount) || amount <= 0.0 || amount > 1e9) return false;
    const long long kopecks = std::llround(amount * 100.0);
    if (kopecks <= 0 || kopecks > kSsiMaxKopecks) return false;
    out = std::to_string(kopecks);
    return true;
}

/// Рядок копійок -> "1.00" (крапка, два знаки). false: порожньо, не лише цифри чи задовгий рядок.
inline bool TrySsiAmountFromWire(const std::string& wire, std::string& out) {
    constexpr std::size_t kMaxDigits = 15;
    if (wire.empty() || wire.size() > kMaxDigits) return false;
    long long kopecks = 0;
    for (const char c : wire) {
        if (c < '0' || c > '9') return false;
        kopecks = kopecks * 10 + (c - '0');
    }
    out = MoneyToString(static_cast<double>(kopecks) / 100.0);
    return true;
}
