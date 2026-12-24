#include "../core/pch.h"

#include "ServiceTools.h"

/**
 * @file ServiceTools_Errors.cpp
 * @brief Код и текст последней ошибки Windows
 */

namespace ServiceTools {

/**
 * @brief Возвращает код последней ошибки Windows
 * 
 * @return uint32_t Код ошибки Windows
 */
uint32_t GetLastError() {
    return ::GetLastError();
}

/**
 * @brief Возвращает текстовое описание ошибки по ее коду
 * 
 * @param errorCode Код ошибки Windows
 * @return std::wstring Текстовое описание ошибки
 */
std::wstring GetErrorDescription(uint32_t errorCode) {
    LPWSTR messageBuffer = nullptr;
    size_t size = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, errorCode, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), 
        (LPWSTR)&messageBuffer, 0, NULL);

    std::wstring message(messageBuffer, size);
    LocalFree(messageBuffer);

    // Удаляем переносы строки в конце сообщения, если они есть
    while (!message.empty() && (message.back() == L'\n' || message.back() == L'\r')) {
        message.pop_back();
    }

    return message;
}

} // namespace ServiceTools
