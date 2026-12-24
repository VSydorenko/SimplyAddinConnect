#include "../core/pch.h"

#include "ServiceTools.h"
#include "../core/AddInNative.h"

/**
 * @file ServiceTools_Conversion.cpp
 * @brief Реализация функций для безопасной конвертации строк между различными кодировками
 * 
 * Этот файл содержит набор функций для безопасной конвертации строк между кодировками UTF-8, UTF-16 и wchar_t.
 * Все функции используют публичные методы класса AddInNative для конвертации, обеспечивая
 * правильное управление памятью и безопасное преобразование строк.
 */

namespace ServiceTools {

/**
 * @brief Безопасно конвертирует строку UTF-8 в строку UTF-16
 * 
 * @param str Входная строка в формате UTF-8
 * @return std::u16string Строка в формате UTF-16
 * 
 * @details Использует статический метод AddInNative::MB2WCHAR для конвертации,
 * обеспечивая правильное управление памятью через std::u16string.
 */
std::u16string SafeMB2WCHAR(const char* str) {
    if (!str) {
        return std::u16string();
    }
    
    return AddInNative::MB2WCHAR(str);
}

/**
 * @brief Безопасно конвертирует строку UTF-16 в строку UTF-8
 * 
 * @param str Входная строка в формате UTF-16
 * @return std::string Строка в формате UTF-8
 * 
 * @details Использует статический метод AddInNative::WCHAR2MB для конвертации,
 * обеспечивая правильное управление памятью через std::string.
 */
std::string SafeWCHAR2MB(const std::u16string& str) {
    if (str.empty()) {
        return std::string();
    }
    
    // Используем string_view для избежания дополнительных копирований
    std::basic_string_view<WCHAR_T> view(reinterpret_cast<const WCHAR_T*>(str.data()), str.size());
    return AddInNative::WCHAR2MB(view);
}

/**
 * @brief Конвертирует строку UTF-16 (std::u16string) в широкую строку (std::wstring)
 * 
 * @param str Входная строка в формате UTF-16
 * @return std::wstring Строка в формате wstring для использования с Windows API
 * 
 * @details Преобразует U16String в WString для работы с Windows API функциями.
 * Рассчитывает на одинаковое внутреннее представление символов в обоих типах строк.
 */
std::wstring U16StringToWString(const std::u16string& str) {
    return std::wstring(reinterpret_cast<const wchar_t*>(str.c_str()), str.length());
}

/**
 * @brief Получает имя компонента по его указателю
 * 
 * @param component Указатель на компонент
 * @return std::string Имя компонента, готовое для использования в логах
 * 
 * @details Автоматически получает имя типа компонента с помощью RTTI и возвращает
 * его в формате, готовом для использования в логах. Если компонент недействителен или
 * тип не удалось определить, возвращает дефолтное имя.
 */

/**
 * @brief Преобразует бинарные данные в шестнадцатеричную строку
 * 
 * @param data Вектор байтов для преобразования
 * @return std::string Строка в шестнадцатеричном формате
 * 
 * @details Каждый байт представляется двумя шестнадцатеричными цифрами.
 * Например, байт со значением 255 будет представлен как "ff".
 */
// std::string BinaryToHex(const std::vector<uint8_t>& data) {
//     std::ostringstream ss;
//     ss << std::hex << std::setfill('0');
    
//     for (const auto& byte : data) {
//         ss << std::setw(2) << static_cast<int>(byte);
//     }
    
//     return ss.str();
// }

/**
 * @brief Преобразует шестнадцатеричную строку в бинарные данные
 * 
 * @param hexString Шестнадцатеричная строка для преобразования
 * @return std::vector<uint8_t> Вектор байтов
 * 
 * @details Каждая пара шестнадцатеричных цифр преобразуется в один байт.
 * Если входная строка имеет нечетное количество символов или содержит
 * недопустимые символы, возвращается пустой вектор.
 */
// std::vector<uint8_t> HexToBinary(const std::string& hexString) {
//     std::vector<uint8_t> result;
    
//     if (hexString.empty() || hexString.length() % 2 != 0) {
//         return result;
//     }
    
//     try {
//         for (size_t i = 0; i < hexString.length(); i += 2) {
//             std::string byteString = hexString.substr(i, 2);
//             uint8_t byte = static_cast<uint8_t>(std::stoi(byteString, nullptr, 16));
//             result.push_back(byte);
//         }
//     }
//     catch (const std::exception&) {
//         result.clear();
//     }
//       return result;
// }

std::string XmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&':  out += "&amp;";  break;
        case '<':  out += "&lt;";   break;
        case '>':  out += "&gt;";   break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:   out += c;
        }
    }
    return out;
}

} // namespace ServiceTools
