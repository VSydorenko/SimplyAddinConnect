#include "../core/pch.h"
#include "HidingRules.h"
#include "JsonDepth.h"
#include <bcrypt.h>
#include <pugixml.hpp>
#include <charconv>
#include <cmath>
#include <optional>

// OBJECT-бібліотека залежностей лінкування не передає, тож системну бібліотеку називає сам файл.
#pragma comment(lib, "bcrypt.lib")

namespace Hiding {
namespace {

constexpr const char* kMark = "~";
constexpr const char* kHiddenPart = "[приховано]";
constexpr size_t kMaxDepth = 32;           // вкладення JSON і XML, та сама межа, що в кадрі термінала
constexpr size_t kMaxItems = 64;           // елементів масиву; далі - {"~":"more","n":N}
constexpr size_t kMaxFields = 256;         // полів об'єкта: дерево шукає назву перебором, тож зайві в нього не йдуть
constexpr size_t kMaxPatternText = 200;    // std::regex рекурсивний: довгий рядок переповнив би стек
constexpr size_t kMaxNumberDigits = 12;    // усіх цифр числа, з дробом разом: найкоротший номер картки має 13
constexpr size_t kMaxFraction = 6;
constexpr size_t kMinHashed = 1024;        // коротше можна перебрати за гешем
constexpr size_t kMinCard = 13, kMaxCard = 19;

bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool IsLetter(char c) { return IsUpper(c) || (c >= 'a' && c <= 'z'); }

std::string Lower(std::string text) {
    for (char& c : text) if (IsUpper(c)) c = static_cast<char>(c - 'A' + 'a');
    return text;
}

bool Contains(const std::vector<std::string>& words, const std::string& text) {
    return std::find(words.begin(), words.end(), text) != words.end();
}

bool StartsWith(std::string_view text, std::string_view head) { return text.substr(0, head.size()) == head; }

std::wstring Wide(std::string_view text) {
    const int length = static_cast<int>(text.size());
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), length, out.data(), static_cast<int>(out.size()));
    return out;
}

// ---- Довжина в символах ----

bool StartsChar(char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }
size_t CharCount(std::string_view text) { return static_cast<size_t>(std::count_if(text.begin(), text.end(), StartsChar)); }

std::string FirstChars(std::string_view text, size_t maxChars) {
    size_t chars = 0;
    for (size_t i = 0; i < text.size(); ++i)
        if (StartsChar(text[i]) && ++chars > maxChars) return std::string(text.substr(0, i));
    return std::string(text);
}

// ---- Позначка ----

const char* TypeName(const Json& value) {
    if (value.is_string()) return "str";
    if (value.is_boolean()) return "bool";
    if (value.is_number_integer()) return "int";
    if (value.is_number()) return "float";
    if (value.is_binary()) return "bytes";
    return value.is_array() ? "list" : "obj";
}

Json Mark(const Json& value, bool withLength) {
    Json mark = { { kMark, TypeName(value) } };
    if (value.is_structured()) return mark;
    if (!withLength) mark["empty"] = false;
    else if (value.is_string()) mark["len"] = CharCount(value.get_ref<const std::string&>());
    else if (value.is_binary()) mark["len"] = value.get_binary().size();
    else if (value.is_number()) mark["len"] = value.dump().size();
    return mark;
}

bool IsEmpty(const Json& value) { return value.is_null() || (value.is_string() && value.get_ref<const std::string&>().empty()); }

// ---- Base64 і геш ----

std::optional<std::vector<uint8_t>> DecodeBase64(const std::string& text) {
    std::vector<uint8_t> out;
    out.reserve(text.size() / 4 * 3);
    uint32_t bits = 0;
    size_t count = 0, padding = 0;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;     // 1С переносить рядки
        uint32_t value = 0;
        if (c == '=') ++padding;
        else if (padding) return std::nullopt;
        else if (IsUpper(c)) value = c - 'A';
        else if (IsLetter(c)) value = c - 'a' + 26;
        else if (IsDigit(c)) value = c - '0' + 52;
        else if (c == '+') value = 62;
        else if (c == '/') value = 63;
        else return std::nullopt;
        bits = bits << 6 | value;
        if (++count % 4 == 0)
            for (int shift = 16; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(bits >> shift));
    }
    if (count % 4 || padding > 2) return std::nullopt;
    out.resize(out.size() - padding);
    return out;
}

/// Порожньо - гешу немає; виклику це не заважає.
std::string Sha256(const std::vector<uint8_t>& bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t digest[32] = {};
    const bool done = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0
        && BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0
        && BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0) >= 0
        && BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!done) return {};
    std::string hex;
    for (const uint8_t byte : digest) { hex += "0123456789abcdef"[byte >> 4]; hex += "0123456789abcdef"[byte & 15]; }
    return hex;
}

Json MarkBytes(const char* type, const std::vector<uint8_t>& bytes, bool hashed) {
    Json mark = { { kMark, type }, { "len", bytes.size() } };
    if (!hashed || bytes.size() < kMinHashed) return mark;
    const std::string digest = Sha256(bytes);
    if (!digest.empty()) mark["sha256"] = digest;
    return mark;
}

// ---- Номер картки в тексті ----

struct DigitRun {
    std::string digits;
    bool linked;       // від попередньої групи відділяють лише не буквено-цифрові знаки
    bool session;      // номер сесії термінала: PAXSESSION<серійний>-<цифри>
};

/// Цифри будь-якої абетки (повноширинні, арабські) - цифрами ASCII; довжина не змінюється.
std::wstring FoldDigits(const std::wstring& text) {
    std::wstring out(text.size(), L'\0');
    const int length = static_cast<int>(text.size());
    if (length && FoldStringW(MAP_FOLDDIGITS, text.data(), length, out.data(), length) != length) return text;
    return out;
}

/// Де починаються цифри номера сесії. Шаблон той самий, що в scripts/live_run/rules_privat.py.
std::vector<size_t> SessionNumbers(const std::wstring& text) {
    static const std::wstring kHead = L"PAXSESSION";
    std::vector<size_t> starts;
    size_t end = 0;
    for (size_t at = text.find(kHead); at != std::wstring::npos; at = text.find(kHead, end)) {
        const size_t serial = at + kHead.size();
        end = serial;
        while (end < text.size() && ((text[end] >= L'A' && text[end] <= L'Z') || (text[end] >= L'0' && text[end] <= L'9'))) ++end;
        if (end > serial && end < text.size() && text[end] == L'-') starts.push_back(end + 1);
    }
    return starts;
}

/// Дата з часом разом - 14 цифр, і кожна десята така пара проходить перевірку Луна. Справжні дату й час замінено літерою:
/// вона розриває ланцюжок груп. Вигляд - той, що дають термінали й AcquiringRecordText.
std::wstring WithoutMoments(const std::wstring& text) {
    static const std::wregex kMoment(
        L"(^|[^0-9])((19|20)[0-9]{2}-(0[1-9]|1[0-2])-(0[1-9]|[12][0-9]|3[01])"
        L"|(0[1-9]|[12][0-9]|3[01])([./])(0[1-9]|1[0-2])\\7(19|20)[0-9]{2})"
        L"([ T]([01][0-9]|2[0-3]):[0-5][0-9](:[0-5][0-9])?)?(?![0-9])");
    return std::regex_replace(text, kMoment, L"$1D");
}

std::vector<DigitRun> DigitRuns(const std::wstring& text) {
    std::vector<WORD> types(text.size());
    if (!text.empty()) GetStringTypeW(CT_CTYPE1, text.data(), static_cast<int>(text.size()), types.data());
    const std::vector<size_t> sessions = SessionNumbers(text);
    std::vector<DigitRun> runs;
    bool linked = false;
    for (size_t i = 0; i < text.size();) {
        if (text[i] < L'0' || text[i] > L'9') {
            if (types[i] & (C1_ALPHA | C1_DIGIT)) linked = false;
            ++i;
            continue;
        }
        DigitRun run{ {}, linked, std::binary_search(sessions.begin(), sessions.end(), i) };
        for (; i < text.size() && text[i] >= L'0' && text[i] <= L'9'; ++i) run.digits += static_cast<char>(text[i]);
        runs.push_back(std::move(run));
        linked = true;
    }
    return runs;
}

bool PassesLuhn(const std::string& digits) {
    int sum = 0;
    for (size_t i = 0; i < digits.size(); ++i) {
        int digit = digits[digits.size() - 1 - i] - '0';
        if (i % 2) digit = digit > 4 ? digit * 2 - 9 : digit * 2;
        sum += digit;
    }
    return sum % 10 == 0;
}

/// Кожна послідовність сусідніх груп: "RRN номер-картки" разом має понад 19 цифр, а картка - лише його частина.
bool HasCard(const std::vector<DigitRun>& runs) {
    for (size_t first = 0; first < runs.size(); ++first) {
        std::string digits;
        for (size_t i = first; i < runs.size() && (i == first || runs[i].linked); ++i) {
            digits += runs[i].digits;
            if (digits.size() > kMaxCard) break;
            if (digits.size() >= kMinCard && PassesLuhn(digits)) return true;
        }
    }
    return false;
}

bool HasLongNumber(const std::vector<DigitRun>& runs) {
    return std::any_of(runs.begin(), runs.end(), [](const DigitRun& run) { return run.digits.size() > kMaxCard && !run.session; });
}

/// "%B" і цифра або цифри=цифри. Кінця доріжки не чекаємо: текст міг обірватись.
bool HasTrack(const std::wstring& text) {
    const auto isDigit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    for (size_t i = 1; i + 1 < text.size(); ++i) {
        if (!isDigit(text[i + 1])) continue;
        if (text[i - 1] == L'%' && (text[i] == L'B' || text[i] == L'b')) return true;
        if (isDigit(text[i - 1]) && text[i] == L'=') return true;
    }
    return false;
}

// ---- Вигляд значення ----

bool IsMaskedPan(const std::string& text) {
    if (text.size() < kMinCard || text.size() > kMaxCard) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        const bool mask = text[i] == '*' || text[i] == 'x' || text[i] == 'X';
        const bool open = i < 4 || i >= text.size() - 4, either = i == 4 || i == 5;     // буває 6+4 і 4+4
        if (open ? !IsDigit(text[i]) : !mask && !(either && IsDigit(text[i]))) return false;
    }
    return true;
}

/// Канонічний UUID: 8-4-4-4-12 шістнадцяткових.
bool IsUuid(std::string_view text) {
    if (text.size() != 36) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? text[i] != '-' : !std::isxdigit(static_cast<unsigned char>(text[i]))) return false;
    }
    return true;
}

/// Забирає з початку число від min до max без зайвих нулів.
bool TakeNumber(std::string_view& text, unsigned min, unsigned max) {
    unsigned number = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
    const size_t length = end - text.data();
    if (error != std::errc() || number < min || number > max || (length > 1 && text[0] == '0')) return false;
    text.remove_prefix(length);
    return true;
}

/// IPv4 з необов'язковим портом.
bool IsAddress(std::string_view text) {
    for (int i = 0; i < 4; ++i) {
        if (i && !StartsWith(text, ".")) return false;
        if (i) text.remove_prefix(1);
        if (!TakeNumber(text, 0, 255)) return false;
    }
    if (text.empty()) return true;
    if (text[0] != ':') return false;
    text.remove_prefix(1);
    return TakeNumber(text, 1, 65535) && text.empty();
}

/// UUID і адреса - до перевірки картки: їхні цифри випадково проходять Луна, а бачити їх треба завжди.
bool IsWorkNumber(const std::string& text, size_t maxLength) {
    if (text.size() > maxLength) return false;
    if (IsUuid(text) || IsAddress(text)) return true;
    for (const char c : text)
        if (!IsLetter(c) && !IsDigit(c) && std::string_view("-_.:/").find(c) == std::string_view::npos) return false;
    const std::vector<DigitRun> runs = DigitRuns(Wide(text));
    return !HasCard(runs) && !HasLongNumber(runs);
}

/// Необов'язковий мінус і до maxDigits цифр; якщо дозволено дріб, до 6 з них - після крапки чи коми.
bool IsPlainNumber(std::string_view text, size_t maxDigits, bool fraction) {
    if (StartsWith(text, "-")) text.remove_prefix(1);
    const size_t point = fraction ? text.find_first_of(".,") : std::string_view::npos;
    const bool hasPoint = point != std::string_view::npos;
    const std::string_view whole = text.substr(0, point);
    const std::string_view rest = hasPoint ? text.substr(point + 1) : std::string_view();
    return !whole.empty() && rest.empty() != hasPoint && whole.size() + rest.size() <= maxDigits && rest.size() <= kMaxFraction
        && std::all_of(whole.begin(), whole.end(), IsDigit) && std::all_of(rest.begin(), rest.end(), IsDigit);
}

/// Дійсне число, яке можна написати: без двійкового шуму (0.30000000000000004 -> 0.3) і лише коли в ньому не більше
/// ніж kMaxNumberDigits цифр. Число з 1С приходить дійсним, навіть коли воно ціле.
std::optional<double> PlainDouble(double number, bool fraction) {
    if (!(std::fabs(number) < 1e12)) return std::nullopt;
    char text[40];
    char* end = std::to_chars(text, text + sizeof(text), number, std::chars_format::fixed, static_cast<int>(kMaxFraction)).ptr;
    while (end[-1] == '0') --end;
    if (end[-1] == '.') --end;
    double plain = 0;
    std::from_chars(text, end, plain);
    if (std::fabs(plain - number) > 1e-9 + std::fabs(number) * 1e-15) return std::nullopt;
    if (!IsPlainNumber({ text, static_cast<size_t>(end - text) }, kMaxNumberDigits, fraction)) return std::nullopt;
    return plain;
}

bool IsCode(std::string_view text) {
    return text.size() >= 2 && text.size() <= 64 && IsUpper(text[0])
        && std::all_of(text.begin(), text.end(), [](char c) { return IsUpper(c) || IsDigit(c) || c == '_'; });
}

/// Назва поля від пристрою: латинські літери й щонайбільше дві цифри в кінці. Номер, ім'я кирилицею чи шлях не проходять.
bool LooksLikeName(std::string_view name) {
    if (StartsWith(name, "@") || StartsWith(name, "#")) name.remove_prefix(1);
    for (int i = 0; i < 2 && !name.empty() && IsDigit(name.back()); ++i) name.remove_suffix(1);
    return !name.empty() && name.size() <= 40 && IsLetter(name[0])
        && std::all_of(name.begin(), name.end(), [](char c) { return IsLetter(c) || c == '_'; });
}

bool IsQueueName(const std::string& text, size_t maxChars) {
    if (CharCount(text) > maxChars || text.find('@') != std::string::npos || text.find("://") != std::string::npos)
        return false;
    const std::wstring wide = Wide(text);
    std::vector<WORD> types(wide.size());
    if (!wide.empty() && !GetStringTypeW(CT_CTYPE1, wide.data(), static_cast<int>(wide.size()), types.data())) return false;
    if (std::any_of(types.begin(), types.end(), [](WORD type) { return (type & C1_CNTRL) != 0; })) return false;
    return CleanDeviceText(text, maxChars) == text;      // картка, доріжка, понад 19 цифр
}

// ---- Розбір рядка з полями ----

/// Поле, яке ще можна додати до об'єкта. Зайве не додається, але одне понад межу лишається: за ним обхід бачить,
/// що об'єкт надто великий, і пише замість нього одну позначку.
Json* FieldSlot(Json& object, const std::string& name) {
    const auto known = object.find(name);
    if (known != object.end()) return &*known;
    return object.size() > kMaxFields ? nullptr : &object[name];
}

/// Будує дерево, обмежуючи кількість полів ще під час розбору: Json::parse на великому об'єкті квадратичний.
class JsonBuilder {
public:
    using number_integer_t = Json::number_integer_t;
    using number_unsigned_t = Json::number_unsigned_t;
    using number_float_t = Json::number_float_t;
    using string_t = Json::string_t;
    using binary_t = Json::binary_t;

    Json root;

    bool null() { return Add(nullptr); }
    bool boolean(bool value) { return Add(value); }
    bool number_integer(number_integer_t value) { return Add(value); }
    bool number_unsigned(number_unsigned_t value) { return Add(value); }
    bool number_float(number_float_t value, const string_t&) { return Add(value); }
    bool string(string_t& value) { return Add(std::move(value)); }
    bool binary(binary_t&) { return false; }
    bool start_object(size_t) { return Open(Json::object()); }
    bool start_array(size_t) { return Open(Json::array()); }
    bool end_object() { open.pop_back(); return true; }
    bool end_array() { open.pop_back(); return true; }
    bool key(string_t& name) { slot = open.back() ? FieldSlot(*open.back(), name) : nullptr; return true; }
    template <typename Error> bool parse_error(size_t, const std::string&, const Error&) { return false; }

private:
    /// Куди лягло значення; nullptr - пропущено разом з усім вкладеним.
    Json* Put(Json&& value) {
        if (open.empty()) { root = std::move(value); return &root; }
        if (!open.back()) return nullptr;
        if (open.back()->is_array()) { open.back()->push_back(std::move(value)); return &open.back()->back(); }
        if (slot) *slot = std::move(value);
        return slot;
    }
    bool Add(Json&& value) { Put(std::move(value)); return true; }
    bool Open(Json&& value) { open.push_back(Put(std::move(value))); return true; }

    std::vector<Json*> open;       // відкриті об'єкти й масиви; доки вкладений відкритий, батьківський не росте
    Json* slot = nullptr;          // місце значення останнього ключа
};

std::optional<Json> ParseJson(const std::string& text) {
    if (!JsonDepthWithin(text, kMaxDepth)) return std::nullopt;
    JsonBuilder builder;
    if (!Json::sax_parse(text, &builder) || !builder.root.is_structured()) return std::nullopt;
    return std::move(builder.root);
}

/// Вузол -> {"@Атрибут": ..., "#text": ..., "Вузол": {...} або [{...}, ...]}. false - глибше за межу.
bool XmlFields(const pugi::xml_node& node, size_t depth, Json& out) {
    if (depth > kMaxDepth) return false;
    out = Json::object();
    for (const pugi::xml_attribute& attribute : node.attributes()) {
        if (out.size() > kMaxFields) return true;
        out[std::string("@") + attribute.name()] = attribute.value();
    }
    std::string text;
    for (const pugi::xml_node& child : node.children()) {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) text += child.value();
        if (child.type() != pugi::node_element) continue;
        if (out.size() > kMaxFields) return true;
        Json fields;
        if (!XmlFields(child, depth + 1, fields)) return false;
        const auto same = out.find(child.name());
        if (same == out.end()) { out[child.name()] = std::move(fields); continue; }
        if (!same->is_array()) *same = Json::array({ std::move(*same) });
        same->push_back(std::move(fields));
    }
    if (!text.empty()) out["#text"] = text;
    return true;
}

std::optional<Json> ParseXml(const std::string& text) {
    pugi::xml_document document;
    if (!document.load_buffer(text.data(), text.size(), pugi::parse_default, pugi::encoding_utf8)) return std::nullopt;
    Json fields;
    return XmlFields(document, 0, fields) ? std::optional<Json>(std::move(fields)) : std::nullopt;
}

std::optional<Json> ParsePairsText(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> pairs;
    if (!ParsePairs(text, pairs)) return std::nullopt;
    Json fields = Json::object();
    for (auto& [key, value] : pairs)
        if (Json* slot = FieldSlot(fields, key)) *slot = std::move(value);
    return fields;
}

// ---- Шлях файла ----

std::wstring ModuleFolder() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleFolder), &module);
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size())));
    return path.substr(0, path.find_last_of(L'\\') + 1);
}

std::wstring ProfileFolder() {
    std::wstring path(32768, L'\0');
    path.resize(GetEnvironmentVariableW(L"USERPROFILE", path.data(), static_cast<DWORD>(path.size())));
    return path.empty() ? path : path + L"\\";
}

bool IsInside(const std::wstring& path, const std::wstring& folder) {
    return !folder.empty() && path.size() > folder.size()
        && CompareStringOrdinal(path.data(), static_cast<int>(folder.size()), folder.data(), static_cast<int>(folder.size()), TRUE) == CSTR_EQUAL;
}

const char* PathPlace(const std::string& path) {
    std::wstring wide = Wide(path);
    if (wide.size() < 3 || wide[1] != L':' || (wide[2] != L'\\' && wide[2] != L'/')) return "given";
    std::wstring full(32768, L'\0');      // лише складання рядка: "..", "/"; до диска не звертається
    const DWORD length = GetFullPathNameW(wide.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (length == 0 || length >= full.size()) return "given";
    full.resize(length);
    if (IsInside(full, ModuleFolder())) return "module";
    return IsInside(full, ProfileFolder()) ? "profile" : "given";
}

// ---- ZPL ----

/// Параметри команди: порожні, одна велика літера або коротке число.
bool AreZplParameters(std::string_view text) {
    for (;;) {
        const size_t comma = text.find(',');
        const std::string_view one = text.substr(0, comma);
        if (!one.empty() && !(one.size() == 1 && IsUpper(one[0])) && !IsPlainNumber(one, 5, true)) return false;
        if (comma == std::string_view::npos) return true;
        text.remove_prefix(comma + 1);
    }
}

/// Частка чорного в ^GFA: "0", "<1", далі відсоток, округлений угору до кратного 5. header - "A,байтів,усього,у рядку,".
/// Порожньо - растр не шістнадцятковий або його довжина не та, що в заголовку. Точної кількості точок назовні не
/// віддавати: малюнок відтворюється з тексту етикетки, і вона підтверджувала б здогад про нього.
std::string BlackShare(std::string_view header, std::string_view raster) {
    if (!StartsWith(header, "A,")) return {};
    uint64_t numbers[3] = {};
    const char* at = header.data() + 2;
    const char* const end = header.data() + header.size();
    for (uint64_t& number : numbers) {
        const auto [next, error] = std::from_chars(at, end, number);
        if (error != std::errc() || next == end || *next != ',') return {};
        at = next + 1;
    }
    const auto [bytes, total, row] = numbers;
    if (at != end || bytes != total || total == 0 || row == 0 || total % row != 0) return {};
    if (raster.size() % 2 != 0 || raster.size() / 2 != total) return {};
    uint64_t black = 0;
    for (const char c : raster) {
        const char upper = c >= 'a' && c <= 'f' ? static_cast<char>(c - 'a' + 'A') : c;
        if (!IsDigit(upper) && !(upper >= 'A' && upper <= 'F')) return {};
        black += "0112122312232334"[IsDigit(upper) ? upper - '0' : upper - 'A' + 10] - '0';     // одиниць у цифрі
    }
    const uint64_t dots = total * 8;       // total - половина довжини рядка в пам'яті, тож без переповнення
    if (black == 0) return "0";
    if (black * 100 < dots) return "<1";
    return std::to_string((black * 20 + dots - 1) / dots * 5);
}

void AddZplCommand(Json& out, std::string_view command) {
    static const std::vector<std::string> kNumeric = {
        "^XA", "^XZ", "^PW", "^LL", "^LH", "^MD", "^PR", "^PQ", "^FO", "^FS", "^BY",
        "^BE", "^B8", "^BC", "^B3", "^BA", "^B2", "^BQ", "^BX", "^B7", "^BR" };
    const std::string name(command.substr(0, 3));
    std::string_view rest = command.substr(name.size());
    if (name == "^FD") {
        out.push_back(name);
        if (!rest.empty()) out.push_back(Mark(std::string(rest), true));
        return;
    }
    if (name == "^GF") {                  // ^GFA,байтів,усього,у рядку,<растр>
        size_t comma = 0;
        for (int i = 0; i < 4 && comma != std::string_view::npos; ++i) comma = rest.find(',', i ? comma + 1 : 0);
        if (comma != std::string_view::npos && comma <= 40 && AreZplParameters(rest.substr(0, comma))) {
            const std::string_view header = rest.substr(0, comma + 1), raster = rest.substr(comma + 1);
            const std::string black = BlackShare(header, raster);
            out.push_back(name + std::string(header));
            out.push_back(black.empty() ? Mark(std::string(raster), true)
                                        : Json{ { kMark, "raster" }, { "len", raster.size() }, { "black", black } });
            return;
        }
    }
    rest = rest.substr(0, rest.find_last_not_of(" \r\n") + 1);
    const bool escape = name == "^FH" && (rest.empty() || rest == "_" || rest == "\\");
    if (escape || (Contains(kNumeric, name) && AreZplParameters(rest))) out.push_back(name + std::string(rest));
    else out.push_back(Mark(std::string(command), true));
}

// ---- Метод ----

const MethodByArgument* FindByArgument(const Table& table, const std::string& method) {
    for (const MethodByArgument& one : table.byArgument) if (one.method == method) return &one;
    return nullptr;
}

/// Метод визначає аргумент, а відомого варіанта в ключі немає або самі аргументи (args) кажуть інше: приховано весь виклик.
bool IsClosed(const Table& table, const std::string& key, const Json* args) {
    for (const MethodByArgument& one : table.byArgument) {
        if (key == one.method) return true;
        if (!StartsWith(key, one.method + "/")) continue;
        return !Contains(one.values, key.substr(one.method.size() + 1)) || (args && MethodKey(table, one.method, *args) != key);
    }
    return false;
}

} // namespace

// ============================ обхід значення ============================

class Walker {
public:
    /// value - те, що приховуємо; для Args - самі аргументи.
    Walker(const Table& table, std::string method, Place place, const Json& value)
        : table(table), method(std::move(method)), place(place),
          closed(IsClosed(table, this->method, place == Place::Args ? &value : nullptr)) {}

    Json Parameters(const Json& values) const {
        if (!values.is_object()) return Refuse(values);
        const MethodByArgument* known = nullptr;
        if (!closed && place == Place::Args) known = FindByArgument(table, method.substr(0, method.find('/')));
        Json out = Json::object();
        for (const auto& [name, value] : values.items())
            out[name] = known && known->argument == name ? value : Scalar(name, value, &values);
        return out;
    }

    /// Значення від 1С чи пристрою до розбору: складеним воно бути не може.
    Json Scalar(const std::string& path, const Json& value, const Json* siblings) const {
        return value.is_structured() ? Refuse(value) : Field(path, value, siblings);
    }

    /// Чи пишеться скаляр таким, яким є. Одне рішення для обходу й для Allows.
    static bool ShownAsIs(const Rule& rule, const Json& value) {
        using Kind = Rule::Kind;
        const std::string text = Text(value);
        if (Contains(rule.words, text)) return true;
        switch (rule.kind) {
        case Kind::Flag:
            return value.is_boolean() || (value.is_string() && (Lower(text) == "true" || Lower(text) == "false"));
        case Kind::Integer: case Kind::Decimal:   // дійсне число обхід пише заокругленим (PlainDouble)
            return !value.is_boolean() && !value.is_number_float()
                && IsPlainNumber(text, kMaxNumberDigits, rule.kind == Kind::Decimal);
        case Kind::Number:    return !value.is_boolean() && IsWorkNumber(text, rule.limit);
        case Kind::QueueName: return value.is_string() && IsQueueName(text, rule.limit);
        case Kind::Pan:       return value.is_string() && IsMaskedPan(text);
        case Kind::Pattern:   return text.size() <= kMaxPatternText && std::regex_match(text, *rule.pattern);
        default:              return false;
        }
    }

    /// Рядок чи виклик, якого не розібрано: одна позначка замість усього.
    Json Refuse(const Json& value) const { return Mark(value, place != Place::Args); }

private:
    bool Covers(const Entry& entry) const {
        if (closed || entry.place != place) return false;
        const std::string_view rule = entry.method;
        if (rule == method || rule == "*") return true;
        return rule.size() > 2 && rule.substr(rule.size() - 2) == "/*" && StartsWith(method, rule.substr(0, rule.size() - 1));
    }

    static bool Holds(const Condition& when, const Json* siblings) {
        if (when.field.empty()) return true;
        if (!siblings || !siblings->is_object()) return false;
        const Json* field = siblings;
        for (size_t from = 0; from != std::string::npos;) {
            const size_t dot = when.field.find('.', from);
            const std::string name = when.field.substr(from, dot == std::string::npos ? dot : dot - from);
            if (!field->is_object()) return false;
            const auto next = field->find(name);
            if (next == field->end()) return false;
            field = &*next;
            from = dot == std::string::npos ? dot : dot + 1;
        }
        if (field->is_null() || field->is_structured() || field->is_binary()) return false;
        return Contains(when.values, Text(*field)) == when.expected;
    }

    const Rule* Find(const std::string& path, const Json* siblings) const {
        for (const Entry& entry : table.entries)
            if (Covers(entry) && entry.path == path && Holds(entry.when, siblings)) return &entry.rule;
        return nullptr;
    }

    bool HasFields(const std::string& path) const {
        return std::any_of(table.entries.begin(), table.entries.end(),
                           [&](const Entry& entry) { return Covers(entry) && StartsWith(entry.path, path + "."); });
    }

    bool IsKnown(const std::string& path) const {
        return HasFields(path) || std::any_of(table.entries.begin(), table.entries.end(),
                                              [&](const Entry& entry) { return Covers(entry) && entry.path == path; });
    }

    static std::string Text(const Json& value) { return value.is_string() ? value.get<std::string>() : value.dump(); }

    Json Field(const std::string& path, const Json& value, const Json* siblings) const {
        if (IsEmpty(value)) return value;
        const Rule* rule = Find(path, siblings);
        if (value.is_array()) return rule || HasFields(path)
            ? Items(value, [&](const Json& item) { return Field(path, item, siblings); }) : Refuse(value);
        if (value.is_object()) return !rule && HasFields(path) ? Object(path, value) : Refuse(value);
        return rule ? Apply(*rule, path, value) : Refuse(value);
    }

    template <typename HideOne>
    static Json Items(const Json& values, HideOne hideOne) {
        Json out = Json::array();
        for (const Json& value : values) {
            if (out.size() == kMaxItems) {
                out.push_back({ { kMark, "more" }, { "n", values.size() - kMaxItems } });
                break;
            }
            out.push_back(hideOne(value));
        }
        return out;
    }

    /// Крапка в назві вдала б із себе вкладений шлях, а порожня назва - корінь, тож такі назви завжди незнайомі.
    Json Object(const std::string& path, const Json& fields) const {
        if (fields.size() > kMaxFields) return Refuse(fields);
        Json out = Json::object();
        size_t number = 0;
        for (const auto& [name, value] : fields.items()) {
            ++number;
            const std::string full = path.empty() ? name : path + "." + name;
            const bool known = !name.empty() && name.find('.') == std::string::npos && IsKnown(full);
            if (known) { out[name] = Field(full, value, &fields); continue; }
            const bool shown = place != Place::Args && LooksLikeName(name);
            out[shown ? name : "~key" + std::to_string(number)] = IsEmpty(value) ? value : Refuse(value);
        }
        return out;
    }

    Json Nested(const Rule& rule, const std::string& path, const Json& value) const {
        const std::string& text = value.get_ref<const std::string&>();
        const size_t start = text.find_first_not_of(" \t\r\n");
        const char* form = "json";
        std::optional<Json> parsed;
        if (rule.kind == Rule::Kind::XmlText) { form = "xml"; parsed = ParseXml(text); }
        else if (rule.kind == Rule::Kind::JsonText || (start != std::string::npos && text[start] == '{')) parsed = ParseJson(text);
        else { form = "kv"; parsed = ParsePairsText(text); }
        if (!parsed) return Refuse(value);
        Json fields = parsed->is_object() ? Object(path, *parsed) : Items(*parsed, [&](const Json& item) {
            return item.is_object() ? Object(path, item) : IsEmpty(item) ? item : Refuse(item);
        });
        if (place == Place::Frame && path.empty()) return fields;
        return { { kMark, form }, { form, std::move(fields) } };
    }

    Json Apply(const Rule& rule, const std::string& path, const Json& value) const {
        using Kind = Rule::Kind;
        if (rule.kind == Kind::Secret) return Mark(value, false);
        if (value.is_binary())
            return rule.kind == Kind::Document ? MarkBytes("bytes", value.get_binary(), true) : Mark(value, true);
        const std::string text = Text(value);
        if (ShownAsIs(rule, value)) return value;
        if (value.is_number_float() && (rule.kind == Kind::Integer || rule.kind == Kind::Decimal)) {
            const std::optional<double> plain = PlainDouble(value.get<double>(), rule.kind == Kind::Decimal);
            return plain ? Json(*plain) : Mark(value, true);
        }
        if (!value.is_string()) return Mark(value, true);

        switch (rule.kind) {
        case Kind::JsonText: case Kind::XmlText: case Kind::JsonOrPairs: return Nested(rule, path, value);
        case Kind::Path: return HidePath(text);
        case Kind::Base64: case Kind::Document:
            if (const auto bytes = DecodeBase64(text)) return MarkBytes("str", *bytes, rule.kind == Kind::Document);
            break;
        case Kind::DeviceText: {
            const std::string clean = CleanDeviceText(text, rule.limit);
            if (!clean.empty()) return clean;
            break;
        }
        case Kind::ErrorCode: {
            const size_t colon = text.find(':');
            if (IsCode(std::string_view(text).substr(0, colon)))
                return colon == std::string::npos ? text : text.substr(0, colon) + ": " + kHiddenPart;
            break;
        }
        default: break;
        }
        return Mark(value, true);
    }

    const Table& table;
    const std::string method;
    const Place place;
    const bool closed;        // правил для виклику немає: аргумент, що визначає метод, невідомий
};

// ============================ інтерфейс ============================

Rule Rule::Words(std::vector<std::string> words) { return Rule(Kind::Words, std::move(words)); }
Rule Rule::Pattern(const std::string& regex) {
    Rule rule(Kind::Pattern);
    rule.pattern = std::make_shared<const std::regex>(regex);
    return rule;
}
Rule Rule::Flag() { return Rule(Kind::Flag); }
Rule Rule::Integer() { return Rule(Kind::Integer); }
Rule Rule::Decimal() { return Rule(Kind::Decimal); }
Rule Rule::Number(size_t maxLength) { return Rule(Kind::Number, {}, maxLength); }
Rule Rule::QueueName(size_t maxChars) { return Rule(Kind::QueueName, {}, maxChars); }
Rule Rule::Pan(std::vector<std::string> words) { return Rule(Kind::Pan, std::move(words)); }
Rule Rule::Path(std::vector<std::string> words) { return Rule(Kind::Path, std::move(words)); }
Rule Rule::Secret() { return Rule(Kind::Secret); }
Rule Rule::Data() { return Rule(Kind::Data); }
Rule Rule::Base64() { return Rule(Kind::Base64); }
Rule Rule::Document() { return Rule(Kind::Document); }
Rule Rule::DeviceText(size_t maxChars) { return Rule(Kind::DeviceText, {}, maxChars); }
Rule Rule::ErrorCode(std::vector<std::string> phrases) { return Rule(Kind::ErrorCode, std::move(phrases)); }
Rule Rule::JsonText(std::vector<std::string> words) { return Rule(Kind::JsonText, std::move(words)); }
Rule Rule::XmlText() { return Rule(Kind::XmlText); }
Rule Rule::JsonOrPairs() { return Rule(Kind::JsonOrPairs); }

bool Allows(const Rule& rule, std::string_view value) {
    return value.empty() || Walker::ShownAsIs(rule, Json(std::string(value)));
}

namespace Device {
const Rule& ComPort() {
    static const Rule rule = Rule::Pattern("[Cc][Oo][Mm][0-9]{1,3}");
    return rule;
}
const Rule& Address() {
    static const Rule rule = Rule::Number();
    return rule;
}
const Rule& PrintQueue() {
    static const Rule rule = Rule::QueueName();
    return rule;
}
} // namespace Device

const Rule& FieldName() {
    static const Rule rule = [] {
        const std::string letter = "(?:[A-Za-z]|\xD0.|\xD1.|\xD2.)";   // другі-треті байти UTF-8 - кирилиця
        const std::string tail = "(?:" + letter + "|_)*";
        return Rule::Pattern(letter + tail + "(?:[0-9]{1,4}_*" + letter + tail + ")*[0-9]{0,4}");
    }();
    return rule;
}

const Rule& LogLevel() {
    static const Rule rule = Rule::Words({ "off", "error", "warn", "info", "debug", "trace",
                                           "Off", "Error", "Warn", "Info", "Debug", "Trace", "0", "1", "2", "3", "4", "5" });
    return rule;
}

std::string MethodKey(const Table& table, const std::string& method, const Json& args) {
    const MethodByArgument* one = FindByArgument(table, method);
    if (!one) return method;
    const auto argument = args.is_object() ? args.find(one->argument) : args.end();
    if (argument == args.end() || !argument->is_string() || !Contains(one->values, argument->get<std::string>()))
        return method + "/";
    return method + "/" + argument->get<std::string>();
}

Json Hide(const Table& table, const std::string& method, Place place, const Json& value) {
    const Walker walker(table, place == Place::Args ? MethodKey(table, method, value) : method, place, value);
    try {
        if (place == Place::Args || place == Place::Out) return walker.Parameters(value);
        return walker.Scalar("", value, nullptr);
    } catch (...) {
        return walker.Refuse(value);
    }
}

Json Marker(const Json& value) { return IsEmpty(value) ? value : Mark(value, true); }

Json HidePath(const std::string& path) {
    static const std::vector<std::string> kKnown = {
        ".p12", ".pfx", ".jks", ".dat", ".zs2", ".sk", ".pk8", ".pem", ".key", ".cer", ".crt", ".crl", ".p7b", ".p7s",
        ".dll", ".json", ".jsonl", ".log", ".txt", ".xml", ".cfg", ".ini" };
    if (path.empty()) return path;
    Json mark = { { kMark, "path" }, { "place", PathPlace(path) } };
    const std::string name = path.substr(path.find_last_of("\\/") + 1);
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos) {
        const std::string extension = Lower(name.substr(dot));
        mark["ext"] = Contains(kKnown, extension) ? extension : "?";
    }
    return mark;
}

std::string CleanDeviceText(std::string_view text, size_t maxChars) {
    const std::wstring wide = FoldDigits(Wide(text));
    const std::vector<DigitRun> runs = DigitRuns(WithoutMoments(wide));
    if (HasCard(runs) || HasLongNumber(runs) || HasTrack(wide)) return {};
    return FirstChars(text, maxChars);
}

Json HideZpl(std::string_view zpl) {
    Json out = Json::array();
    size_t start = zpl.find_first_of("^~");
    if (start != 0 && !zpl.empty()) out.push_back(Mark(std::string(zpl.substr(0, start)), true));
    while (start != std::string_view::npos) {
        const size_t next = zpl.find_first_of("^~", start + 1);
        AddZplCommand(out, zpl.substr(start, next == std::string_view::npos ? next : next - start));
        start = next;
    }
    return out;
}

bool ParsePairs(std::string_view text, std::vector<std::pair<std::string, std::string>>& pairs) {
    const auto skipSpaces = [&](size_t at) { while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at; return at; };
    pairs.clear();
    size_t at = 0;
    while (at < text.size()) {
        const size_t equals = text.find('=', at);
        if (equals == std::string_view::npos) return false;
        const std::string key(text.substr(at, equals - at));
        std::string value;
        bool quoted = false, closed = false;
        for (at = equals + 1; at < text.size() && !closed; ++at) {
            const char c = text[at];
            const bool quote = c == '\'' || c == '"';
            if (!quoted && c == ',') break;
            if (quoted && quote) closed = true;                          // закриває будь-яка з двох лапок
            else if (quote && value.empty()) quoted = true;
            else value += c;
        }
        if (quoted && !closed) return false;
        if (closed) at = skipSpaces(at);
        if (at < text.size() && text[at] != ',') return false;           // після лапки - лише кома
        pairs.emplace_back(key, std::move(value));
        if (at < text.size()) at = skipSpaces(at + 1);
    }
    return true;
}

} // namespace Hiding
