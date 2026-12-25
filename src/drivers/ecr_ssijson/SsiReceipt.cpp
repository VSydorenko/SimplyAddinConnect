#include "../../core/pch.h"
#include "SsiReceipt.h"
#include "SsiCodec.h"
#include "../../platform/JsonDepth.h"
#include "../../helpers/ServiceTools.h"

#include <nlohmann/json.hpp>
#include <vector>

/**
 * @file SsiReceipt.cpp
 * @brief Верстка чека SSI в текст (спека SSI §5.0.8, §5.2.4).
 */

namespace {
// Кодові точки = усі байти, крім байтів продовження 10xxxxxx.
std::size_t Utf8Length(const std::string& s) {
    std::size_t n = 0;
    for (const char c : s)
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    return n;
}

std::string Place(const std::string& s, std::size_t width, bool center) {
    const std::size_t len = Utf8Length(s);
    if (!center || len >= width) return s;
    return std::string((width - len) / 2, ' ') + s;
}

void AppendText(const std::string& text, bool center, std::size_t width,
                std::vector<std::string>& lines) {
    const std::size_t split = text.find("||");
    if (split == std::string::npos) {
        lines.push_back(Place(text, width, center));
        return;
    }
    const std::string left = text.substr(0, split);
    const std::string right = text.substr(split + 2);
    const std::size_t len = Utf8Length(left) + Utf8Length(right);
    // Впритул без пробілу назва й значення злиплися б в одне слово.
    if (len < width || left.empty() || right.empty()) {
        lines.push_back(left + std::string(len < width ? width - len : 0, ' ') + right);
        return;
    }
    lines.push_back(Place(left, width, center));
    lines.push_back(Place(right, width, center));
}
} // namespace

std::string SsiReceiptToText(const std::string& receipt, std::size_t width) {
    if (!JsonDepthWithin(receipt, kSsiMaxJsonDepth)) {   // до побудови дерева: рекурсія переповнила б стек
        NEUTRAL_REPORT_WARN("SsiReceipt", "Чек із надто глибоким вкладенням пропущено, байтів: "
                            + std::to_string(receipt.size()));
        return {};
    }
    const auto items = nlohmann::json::parse(receipt, nullptr, /*allow_exceptions=*/false);
    if (items.is_discarded() || !items.is_array()) return receipt;

    std::vector<std::string> lines;
    bool warned = false;
    for (const auto& item : items) {
        std::string type, text, align;
        bool hasText = false;
        if (item.is_object()) {
            const auto t = item.find("type");
            if (t != item.end() && t->is_string()) type = t->get<std::string>();
            const auto x = item.find("text");
            if (x != item.end() && x->is_string()) { text = x->get<std::string>(); hasText = true; }
            const auto a = item.find("alignAttribute");
            if (a != item.end() && a->is_string()) align = a->get<std::string>();
        }

        if (type == "TextItem" && hasText) {
            AppendText(text, align == "center", width, lines);
        } else if (type == "NewLinetItem") {   // так елемент називає термінал
            lines.emplace_back();
        } else if (type != "DynamicImageItem" && !warned) {
            warned = true;
            NEUTRAL_REPORT_WARN("SsiReceipt",
                "Невідомий чи неповний елемент чека пропущено: " + ServiceTools::WorkAddress(type));
        }
    }

    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i) out += '\n';
        out += lines[i];
    }
    return out;
}
