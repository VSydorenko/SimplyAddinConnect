#pragma once
// Обмеження вкладення JSON ДО розбору. Дерево з десятками тисяч рівнів уміщається в кілька десятків
// кілобайтів, а копіювати й знищувати його дорого або й смертельно (рекурсія переповнює стек
// процесу 1С). Тому текст від пристрою перевіряється ще до того, як дерево збудовано.
#include <cstddef>
#include <string_view>

/// true - одночасно відкритих об'єктів і масивів у тексті не більше за maxDepth.
/// Один прохід без рекурсії; дужки всередині рядків не рахуються. Чи це коректний JSON, не перевіряє.
inline bool JsonDepthWithin(std::string_view text, std::size_t maxDepth) {
    std::size_t depth = 0;
    bool inString = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            if (c == '\\') ++i;              // екранований байт, зокрема лапка, рядка не закриває
            else if (c == '"') inString = false;
        } else if (c == '"') {
            inString = true;
        } else if (c == '{' || c == '[') {
            if (++depth > maxDepth) return false;
        } else if ((c == '}' || c == ']') && depth > 0) {
            --depth;
        }
    }
    return true;
}
