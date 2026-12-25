#include "../core/pch.h"
#include "AcquiringFields.h"
#include "../helpers/ServiceTools.h"
#include "../platform/HidingRules.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace {
constexpr const char* kLog = "AcquiringFields";

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

/// Лише цифри; pos і count - у межах рядка.
int Number(const std::string& s, std::size_t pos, std::size_t count) {
    int value = 0;
    for (std::size_t i = pos; i < pos + count; ++i) value = value * 10 + (s[i] - '0');
    return value;
}

/// Рядок тієї самої форми: '0' у зразку - цифра, решта - той самий символ.
bool HasShape(const std::string& s, const std::string& shape) {
    if (s.size() != shape.size()) return false;
    for (std::size_t i = 0; i < s.size(); ++i)
        if (shape[i] == '0' ? !IsDigit(s[i]) : s[i] != shape[i]) return false;
    return true;
}

int DaysInMonth(int year, int month) {
    if (month == 2) return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0) ? 29 : 28;
    return month == 4 || month == 6 || month == 9 || month == 11 ? 30 : 31;
}

/// У журнал - лише довжина: значення прийшло від термінала й може виявитись чим завгодно.
std::string Fit(std::string value, std::size_t limit, const char* name) {
    if (value.size() <= limit) return value;
    NEUTRAL_REPORT_WARN(kLog, std::string("Поле ") + name + " довше за " + std::to_string(limit) + " символів ("
                        + std::to_string(value.size()) + "), у підсумок не йде");
    return {};
}
}

std::string AcquiringMaskPan(const std::string& pan) {
    constexpr std::ptrdiff_t kHead = 6, kTail = 4;
    const std::ptrdiff_t digits = std::count_if(pan.begin(), pan.end(), IsDigit);
    const bool longNumber = digits > kHead + kTail;
    // Короткий номер без жодного знака маски: перші цифри разом з останніми відкрили б його цілком.
    if (!longNumber && pan.find_first_not_of("0123456789 -") != std::string::npos) return pan;

    std::string masked = pan;
    std::ptrdiff_t index = 0;
    for (char& c : masked) {
        if (!IsDigit(c)) continue;
        const bool open = (longNumber && index < kHead) || index >= digits - kTail;
        if (!open) c = '*';
        ++index;
    }
    return masked;
}

std::string AcquiringDateTime(const std::string& date, const std::string& time) {
    if ((!HasShape(date, "00/00/0000") && !HasShape(date, "00.00.0000")) || !HasShape(time, "00:00:00")) return {};
    const int day = Number(date, 0, 2), month = Number(date, 3, 2), year = Number(date, 6, 4);
    const int hour = Number(time, 0, 2), minute = Number(time, 3, 2), second = Number(time, 6, 2);
    if (year < 1 || month < 1 || month > 12 || day < 1 || day > DaysInMonth(year, month)
        || hour > 23 || minute > 59 || second > 59) return {};
    return date.substr(6, 4) + "-" + date.substr(3, 2) + "-" + date.substr(0, 2) + "T" + time;
}

std::string AcquiringRrn(std::string rrn) { return Fit(std::move(rrn), 100, "rrn"); }
std::string AcquiringInvoiceNumber(std::string number) { return Fit(std::move(number), 10, "invoiceNumber"); }

std::string AcquiringTrim(const std::string& s) {
    const auto begin = s.find_first_not_of(" \t\r\n");
    return begin == std::string::npos ? std::string() : s.substr(begin, s.find_last_not_of(" \t\r\n") - begin + 1);
}

std::string AcquiringRecordText(const std::string& amount, const std::string& invoiceNumber, std::string dateTime) {
    std::replace(dateTime.begin(), dateTime.end(), 'T', ' ');
    std::string text;
    for (const std::string& part : { amount.empty() ? amount : amount + " грн",
                                     invoiceNumber.empty() ? invoiceNumber : "чек " + invoiceNumber, dateTime })
        if (!part.empty()) text += (text.empty() ? "" : ", ") + part;
    return text;
}

std::string AcquiringPrintable(const std::string& s) {
    constexpr int kLimit = 32;
    if (Hiding::CleanDeviceText(s, s.size()).empty()) return {};   // номер картки чи доріжка: перевірка - до обрізання
    std::string out;
    int count = 0;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char lead = static_cast<unsigned char>(s[i]);
        const std::size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        const bool control = lead < 0x20 || lead == 0x7F
            || (lead == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) < 0xA0);
        if (!control) {
            if (count++ == kLimit) return out + "...";
            out += s.substr(i, length);
        }
        i += length;
    }
    return out;
}
