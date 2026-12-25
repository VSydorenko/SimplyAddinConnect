#include "../core/pch.h"
#include "AcquiringReference.h"
#include "AcquiringFields.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace {
using Requisites = AcquiringJudgement::Reference;

constexpr std::size_t kMaxLength = 255;
constexpr const char* kPrefix = "SA";
constexpr const char* kVersion = "1";
constexpr const char* kHex = "0123456789ABCDEF";

struct Key { char name; std::string Requisites::* field; };
constexpr Key kKeys[] = { { 'r', &Requisites::rrn }, { 'a', &Requisites::approvalCode },
                          { 'i', &Requisites::invoiceNumber }, { 't', &Requisites::terminalId } };
constexpr char kAmountKey = 's';
constexpr std::size_t kMaxAmountDigits = 18;   // більше не вміщає long long

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

/// Явні діапазони, а не isalnum: той залежить від локалі процесу 1С.
bool IsPlain(char c) {
    return IsDigit(c) || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-';
}

/// Власна, бо рядок із x86 мусить читатись на x64 і навпаки через роки.
std::string Checksum(const std::string& text) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const char c : text) {
        crc ^= static_cast<unsigned char>(c);
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    crc = ~crc;
    std::string hex;
    for (int shift = 28; shift >= 0; shift -= 4) hex += kHex[(crc >> shift) & 0xFu];
    return hex;
}

std::string Escape(const std::string& value) {
    std::string out;
    for (const char c : value) {
        if (IsPlain(c)) { out += c; continue; }
        const auto byte = static_cast<unsigned char>(c);
        out += '%';
        out += kHex[byte >> 4];
        out += kHex[byte & 0xF];
    }
    return out;
}

int HexDigit(char c) { return IsDigit(c) ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

std::optional<std::string> Unescape(const std::string& text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (IsPlain(text[i])) { out += text[i]; continue; }
        if (text[i] != '%' || i + 2 >= text.size()) return std::nullopt;
        const int high = HexDigit(text[i + 1]), low = HexDigit(text[i + 2]);
        if (high < 0 || low < 0) return std::nullopt;
        out += static_cast<char>(high * 16 + low);
        i += 2;
    }
    return out;
}

/// Копійки: додатне ціле без провідного нуля.
std::optional<long long> ReadAmount(const std::string& text) {
    if (text.empty() || text.size() > kMaxAmountDigits || text[0] == '0'
        || text.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return std::stoll(text);
}

/// Одна пара; false - ключ невідомий чи повторений, значення порожнє чи зламане.
bool ReadPair(const std::string& pair, Requisites& requisites) {
    if (pair.size() < 3 || pair[1] != '=') return false;
    if (pair[0] == kAmountKey) {
        if (requisites.amount) return false;
        requisites.amount = ReadAmount(pair.substr(2));
        return requisites.amount.has_value();
    }
    for (const Key& key : kKeys) {
        if (pair[0] != key.name) continue;
        std::string& field = requisites.*key.field;
        std::optional<std::string> value = Unescape(pair.substr(2));
        if (!field.empty() || !value) return false;
        field = std::move(*value);
        return true;
    }
    return false;
}
} // namespace

std::string AcquiringEncodeReference(const std::string& protocol, const Requisites& requisites) {
    std::string pairs;
    for (const Key& key : kKeys) {
        const std::string& value = requisites.*key.field;
        if (AcquiringTrim(value).empty()) continue;
        pairs += std::string(".") + key.name + "=" + Escape(value);
    }
    if (pairs.empty()) return {};
    if (requisites.amount && *requisites.amount > 0)
        pairs += std::string(".") + kAmountKey + "=" + std::to_string(*requisites.amount);
    std::string text = std::string(kPrefix) + kVersion + "." + protocol + pairs;
    text += "." + Checksum(text);
    return text.size() > kMaxLength ? std::string() : text;
}

AcquiringDecodedReference AcquiringDecodeReference(const std::string& raw) {
    AcquiringDecodedReference damaged, result;
    const std::string text = AcquiringTrim(raw);
    if (text.empty()) {
        result.status = AcquiringDecodedReference::Status::Empty;
        return result;
    }

    const std::size_t last = text.rfind('.');
    if (last == std::string::npos) return damaged;
    const std::string body = text.substr(0, last);
    if (text.substr(last + 1) != Checksum(body)) return damaged;

    // Версія - раніше за решту: будови новішого рядка ця компонента не знає.
    const std::string prefix = kPrefix;
    const std::size_t dot = body.find('.');
    if (dot == std::string::npos || body.compare(0, prefix.size(), prefix) != 0) return damaged;
    const std::string version = body.substr(prefix.size(), dot - prefix.size());
    if (version.empty() || version[0] == '0' || version.find_first_not_of("0123456789") != std::string::npos) return damaged;
    if (version != kVersion) {
        result.status = AcquiringDecodedReference::Status::NewerVersion;
        return result;
    }

    std::size_t from = dot + 1;
    std::size_t to = body.find('.', from);
    if (to == std::string::npos || to == from) return damaged;   // протоколу чи жодної пари немає
    result.protocol = body.substr(from, to - from);
    if (result.protocol.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != std::string::npos) return damaged;
    while (to != std::string::npos) {
        from = to + 1;
        to = body.find('.', from);
        if (!ReadPair(body.substr(from, to == std::string::npos ? to : to - from), result.requisites)) return damaged;
    }
    result.status = AcquiringDecodedReference::Status::Usable;
    return result;
}
