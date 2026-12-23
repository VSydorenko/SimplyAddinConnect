#pragma once
#include <istream>
#include <string>

// Рядок команди консольного емулятора. stdin зі скрипта приносить BOM на першому рядку
// й CR у кінці - без цього перша ж команда не розпізнається.
inline bool ReadConsoleLine(std::istream& in, std::string& line) {
    if (!std::getline(in, line)) return false;
    if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    return true;
}
