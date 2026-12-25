#include "../../core/pch.h"
#include "PrivatReceipt.h"
#include <cstddef>
#include <utility>
#include <vector>

namespace {
constexpr std::size_t kMaxReceipt = 256 * 1024;
constexpr std::size_t kMaxDepth   = 64;
constexpr const char* kNbsp       = "\xC2\xA0";

/// Причини сталі й без тексту чека: вони йдуть у журнал.
struct Broken { const char* reason; explicit Broken(const char* why) : reason(why) {} };

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; }
bool IsAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool IsDigit(char c) { return c >= '0' && c <= '9'; }

std::string Lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

/// Крайні пробіли зрізано, внутрішні (і нерозривні) зведено до одного.
std::string Squeeze(const std::string& s) {
    std::string out;
    bool gap = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const bool nbsp = s.compare(i, 2, kNbsp) == 0;
        if (nbsp || IsSpace(s[i])) { gap = true; i += nbsp ? 1 : 0; continue; }
        if (gap && !out.empty()) out += ' ';
        gap = false;
        out += s[i];
    }
    return out;
}

bool HasClass(const std::string& classes, const char* name) {
    return (" " + Squeeze(classes) + " ").find(" " + std::string(name) + " ") != std::string::npos;
}

std::string Utf8(unsigned long code) {
    if ((code < 0x20 && !IsSpace(static_cast<char>(code))) || code == 0x7F || (code >= 0xD800 && code <= 0xDFFF) || code > 0x10FFFF)
        throw Broken("недопустимий код символу");
    const auto tail = [code](int shift) { return static_cast<char>(0x80 | ((code >> shift) & 0x3F)); };
    if (code < 0x80)    return { static_cast<char>(code) };
    if (code < 0x800)   return { static_cast<char>(0xC0 | (code >> 6)), tail(0) };
    if (code < 0x10000) return { static_cast<char>(0xE0 | (code >> 12)), tail(6), tail(0) };
    return { static_cast<char>(0xF0 | (code >> 18)), tail(12), tail(6), tail(0) };
}

/// Сутність з позиції at («&»); at переходить за неї. «&» без «ім'я;» - звичайний текст, як у браузері.
std::string Entity(const std::string& s, std::size_t& at) {
    std::size_t end = at + 1;
    while (end < s.size() && (IsAlpha(s[end]) || IsDigit(s[end]) || s[end] == '#')) ++end;
    if (end == at + 1 || end >= s.size() || s[end] != ';') { ++at; return "&"; }
    const std::string name = s.substr(at + 1, end - at - 1);
    at = end + 1;
    if (name[0] == '#') {
        const bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
        const std::string digits = name.substr(hex ? 2 : 1);
        if (digits.empty() || digits.size() > 8
            || digits.find_first_not_of(hex ? "0123456789abcdefABCDEF" : "0123456789") != std::string::npos)
            throw Broken("недопустимий код символу");
        return Utf8(std::stoul(digits, nullptr, hex ? 16 : 10));
    }
    static const std::pair<const char*, const char*> kNamed[] = {
        { "amp", "&" }, { "lt", "<" }, { "gt", ">" }, { "quot", "\"" }, { "apos", "'" }, { "nbsp", kNbsp },
        { "laquo", "«" }, { "raquo", "»" }, { "ndash", "–" }, { "mdash", "—" }, { "rsquo", "’" }, { "numero", "№" } };
    for (const auto& [known, text] : kNamed) if (name == known) return text;
    throw Broken("незнайома сутність");
}

struct Tag { std::string name, classes; bool closing = false, empty = false; };

/// Тег з позиції at («<»); at переходить за «>».
Tag ReadTag(const std::string& s, std::size_t& at) {
    const auto now = [&]() -> char {
        if (at >= s.size()) throw Broken("обірваний тег");
        return s[at];
    };
    const auto skip = [&] { while (IsSpace(now())) ++at; };
    Tag tag;
    ++at;
    if (now() == '/') { tag.closing = true; ++at; }
    if (!IsAlpha(now())) throw Broken("не тег після «<»");   // сюди ж коментар і <!DOCTYPE>
    while (IsAlpha(now()) || IsDigit(now())) tag.name += s[at++];
    tag.name = Lower(tag.name);
    for (skip(); now() != '>'; skip()) {
        if (now() == '/') {
            ++at;
            if (now() != '>') throw Broken("зламаний тег");
            tag.empty = true;
            break;
        }
        std::string key, value;
        while (!IsSpace(now()) && now() != '=' && now() != '>' && now() != '/') {
            if (now() == '<' || now() == '"' || now() == '\'') throw Broken("зламаний тег");
            key += s[at++];
        }
        if (key.empty()) throw Broken("зламаний тег");
        skip();
        if (now() == '=') {
            ++at;
            skip();
            const char quote = now();
            if (quote == '"' || quote == '\'') {
                for (++at; now() != quote; ++at) value += s[at];
                ++at;
            } else {
                while (!IsSpace(now()) && now() != '>') value += s[at++];
            }
        }
        if (Lower(key) == "class") tag.classes = value;
    }
    ++at;
    if (tag.name == "script" || tag.name == "style") throw Broken("script чи style");
    if (tag.name == "br" || tag.name == "hr" || tag.name == "img" || tag.name == "meta") tag.empty = true;
    return tag;
}

class Text {
public:
    void Add(const std::string& s) { current_ += s; }
    void Break() {
        const std::string line = Squeeze(current_);
        current_.clear();
        if (line.empty()) return;
        if (join_) lines_.back() += " " + line;
        else lines_.push_back(line);
        join_ = false;
        paired_ = false;
    }
    std::size_t Lines() const { return lines_.size(); }
    /// Ліва частина закрита й дала текст: права, якщо вона наступна, стане в той самий рядок.
    void LeftDone(std::size_t linesBefore) { paired_ = lines_.size() > linesBefore; }
    void RightStart() { join_ = paired_; paired_ = false; }
    void RightDone() { join_ = false; }
    std::string Result() const {
        std::string out;
        for (const std::string& line : lines_) out += (out.empty() ? "" : "\n") + line;
        return out;
    }
private:
    std::vector<std::string> lines_;
    std::string current_;
    bool paired_ = false, join_ = false;
};

std::string Convert(const std::string& s) {
    struct Open { std::string name; bool left, right; std::size_t lines; };
    std::vector<Open> open;
    Text text;
    for (std::size_t at = 0; at < s.size();) {
        if (s[at] == '&') { text.Add(Entity(s, at)); continue; }
        if (s[at] != '<') { text.Add(std::string(1, s[at++])); continue; }
        const Tag tag = ReadTag(s, at);
        text.Break();
        if (tag.closing) {
            if (tag.empty || open.empty() || open.back().name != tag.name) throw Broken("незбалансовані теги");
            if (open.back().left) text.LeftDone(open.back().lines);
            if (open.back().right) text.RightDone();
            open.pop_back();
        } else if (!tag.empty) {
            if (open.size() >= kMaxDepth) throw Broken("надто глибоке вкладення");
            open.push_back({ tag.name, HasClass(tag.classes, "pull-left"), HasClass(tag.classes, "pull-right"), text.Lines() });
            if (open.back().right) text.RightStart();
        }
    }
    if (!open.empty()) throw Broken("незакритий тег");
    text.Break();
    return text.Result();
}
}

std::string PrivatReceiptToText(const std::string& receipt, const char*& fault) noexcept {
    fault = nullptr;
    try {
        std::size_t start = 0;
        while (start < receipt.size() && IsSpace(receipt[start])) ++start;
        if (start == receipt.size() || receipt[start] != '<') return receipt;
        if (receipt.size() > kMaxReceipt) throw Broken("завеликий");
        return Convert(receipt);
    } catch (const Broken& e) {
        fault = e.reason;
    } catch (...) {
        fault = "внутрішня помилка";
    }
    return {};
}
