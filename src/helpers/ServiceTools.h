#pragma once

#include <string>
#include <memory>
#include <functional>
#include <cstdint>
#include <typeinfo>
#include <winerror.h> // Для константы E_FAIL
#include "../core/AddInNative.h" // Для типов из AddInNative

// Предварительное объявление класса для использования в параметрах
class AddInNative;

/**
 * @namespace ServiceTools
 * @brief Пространство имен для централизованных сервисных инструментов
 * 
 * Содержит функции для работы с логированием и обработкой ошибок, которые могут использоваться
 * различными компонентами проекта. Предоставляет единый интерфейс для логирования с разными уровнями
 * детализации и обработки ошибок Windows.
 */
namespace ServiceTools {

//=================================================================================================
// Logging
//=================================================================================================

/**
 * @brief Включает журнал процесса от имени компонента
 * 
 * @param component Указатель на компонент
 * @param logLevel Уровень (off, error, warn, info, debug, trace или 0-5); неизвестный - info
 * @param logFilePath Путь к файлу журнала; пустой - меняется только уровень открытого журнала
 * @return true, если журнал открыт с этим уровнем; для off - всегда true
 * 
 * @details Журнал один на процесс, действует последнее включение (Journal::Enable). Причину неудачи журнал
 * пишет в OutputDebugString.
 */
bool EnableComponentLogging(AddInNative* component, const std::string& logLevel, const std::string& logFilePath);

//=================================================================================================
// Чужой текст в сообщениях
//=================================================================================================

/// Чужой фрагмент сообщения: e.what(), текст библиотеки, значение параметра. Ставит тот, кто составляет строку:
/// "Ошибка печати: " + Foreign(e.what()). REPORT_*, AddError и ResultEnvelope::Fail отдают 1С текст без отметок,
/// а в журнал вместо фрагмента пишут [приховано]. Из самого фрагмента служебные символы удаляются.
std::string Foreign(std::string_view text);

struct ForeignSplit {
    std::string clean;      ///< для 1С: весь текст без служебных символов
    std::string journal;    ///< для журнала: вместо чужих фрагментов [приховано]
    bool foreign = false;   ///< в тексте был чужой фрагмент
};
/// Единственное место, где текст с отметками делится на два. Отметка без пары не открывает остального: без конца -
/// чужое всё до конца строки, без начала - всё от предыдущего фрагмента.
ForeignSplit SplitForeign(std::string_view text);

/// Текст для 1С в UTF-16: без служебных символов.
std::u16string WithoutForeignMarks(std::u16string text);

/// Рабочий номер устройства в тексте сообщения. Вид тот же, что разрешён в args (Hiding::Device): значение такого вида
/// остаётся как есть, иного - Foreign(значение). Только с ними причина «робочий номер» в report-args.json.
std::string WorkPort(std::string_view port);       ///< COM-порт
std::string WorkAddress(std::string_view value);   ///< хост, идентификатор устройства
std::string WorkQueue(std::string_view name);      ///< имя очереди печати

//=================================================================================================
// Паспорт драйвера
//=================================================================================================

/// Экранирование значения XML-атрибута.
std::string XmlEscape(const std::string& s);

/// Атрибуты LogIsEnabled и LogPath паспорта драйвера - по настоящему состоянию журнала процесса.
std::string LogAttributesXml();

/// Група «Журналювання» форми налаштувань БПО (LogLevel, LogPath): один опис для всіх драйверів.
std::string LogSettingsGroupXml();

//=================================================================================================
// Error
//=================================================================================================

/**
 * @brief Возвращает код последней ошибки Windows
 * 
 * @return uint32_t Код ошибки Windows
 * 
 * @details Обертка для функции Windows::GetLastError(), которая возвращает
 * код последней ошибки, произошедшей в текущем потоке.
 */
uint32_t GetLastError();

/**
 * @brief Возвращает текстовое описание ошибки по ее коду
 * 
 * @param errorCode Код ошибки Windows
 * @return std::wstring Текстовое описание ошибки
 * 
 * @details Конвертирует числовой код ошибки Windows в читаемое сообщение.
 * Убирает из сообщения символы завершения строки.
 */
std::wstring GetErrorDescription(uint32_t errorCode);

//=================================================================================================
// Conversion
//=================================================================================================

/**
 * @brief Безопасно конвертирует строку UTF-8 в строку UTF-16
 * 
 * @param str Входная строка в формате UTF-8
 * @return std::u16string Строка в формате UTF-16
 * 
 * @details Использует статический метод AddInNative::MB2WCHAR для конвертации,
 * обеспечивая правильное управление памятью через std::u16string.
 */
std::u16string SafeMB2WCHAR(const char* str);

/**
 * @brief Безопасно конвертирует строку UTF-16 в строку UTF-8
 * 
 * @param str Входная строка в формате UTF-16
 * @return std::string Строка в формате UTF-8
 * 
 * @details Использует статический метод AddInNative::WCHAR2MB для конвертации,
 * обеспечивая правильное управление памятью через std::string.
 */
std::string SafeWCHAR2MB(const std::u16string& str);

/**
 * @brief Конвертирует строку UTF-16 (std::u16string) в широкую строку (std::wstring)
 * 
 * @param str Входная строка в формате UTF-16
 * @return std::wstring Строка в формате wstring для использования с Windows API
 */
std::wstring U16StringToWString(const std::u16string& str);

/**
 * @brief Преобразует бинарные данные в шестнадцатеричную строку
 * 
 * @param data Вектор байтов для преобразования
 * @return std::string Строка в шестнадцатеричном формате
 * 
 * @details Каждый байт представляется двумя шестнадцатеричными цифрами.
 * Например, байт со значением 255 будет представлен как "ff".
 */
// std::string BinaryToHex(const std::vector<uint8_t>& data);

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
// std::vector<uint8_t> HexToBinary(const std::string& hexString);

//=================================================================================================
// Validation
//=================================================================================================

/**
 * @brief Вычисление CRC-32 для бинарных данных
 * 
 * @param data Вектор байтов для расчета контрольной суммы
 * @return uint32_t Вычисленное значение CRC32
 * 
 * @details Алгоритм реализует стандартный полином CRC-32 (0x04C11DB7) для проверки 
 * целостности данных. Используется для контроля целостности данных при передаче или хранении.
 */
uint32_t CalculateCRC32(const std::vector<uint8_t>& data);

//=================================================================================================
// Macro implementation
//=================================================================================================

/**
 * @brief Реализация макросов REPORT_*: сообщение компонента
 * 
 * @param level Уровень (trace, debug, info, warn, error)
 * @param method Имя метода, в котором произошло событие
 * @param message Сообщение
 * 
 * @details Уходит в журнал процесса событием msg; журнала нет - Warn и Error идут в OutputDebugString.
 * Чужие фрагменты (Foreign) в обоих случаях заменены на [приховано].
 * Уровень error ещё и регистрирует ошибку для 1С: AddError с текстом "[метод] сообщение".
 */
void ReportComponentEvent(AddInNative* component, const char* level, const char* method,
                          const std::string& message) noexcept;

/// Реализация макросов NEUTRAL_REPORT_*: то же без компонента и без AddError; источник - tag, без него "General".
void NeutralReportImpl(const char* level, const char* method, const char* tag, const std::string& message) noexcept;
void NeutralReportImpl(const char* level, const char* method, const std::string& message) noexcept;

} // namespace ServiceTools

// Макросы для упрощения логирования
#define REPORT_TRACE(msg) ServiceTools::ReportComponentEvent(this, "trace", __func__, msg)
#define REPORT_DEBUG(msg) ServiceTools::ReportComponentEvent(this, "debug", __func__, msg)
#define REPORT_INFO(msg)  ServiceTools::ReportComponentEvent(this, "info",  __func__, msg)
#define REPORT_WARN(msg)  ServiceTools::ReportComponentEvent(this, "warn",  __func__, msg)
#define REPORT_ERROR(msg) ServiceTools::ReportComponentEvent(this, "error", __func__, msg)

// Макросы для нейтрального логирования (без компонента)
// Если тег не указан — используется "General"
#define NEUTRAL_REPORT_TRACE(...)  ServiceTools::NeutralReportImpl("trace",  __func__, __VA_ARGS__)
#define NEUTRAL_REPORT_DEBUG(...)  ServiceTools::NeutralReportImpl("debug",  __func__, __VA_ARGS__)
#define NEUTRAL_REPORT_INFO(...)   ServiceTools::NeutralReportImpl("info",   __func__, __VA_ARGS__)
#define NEUTRAL_REPORT_WARN(...)   ServiceTools::NeutralReportImpl("warn",   __func__, __VA_ARGS__)
#define NEUTRAL_REPORT_ERROR(...)  ServiceTools::NeutralReportImpl("error",  __func__, __VA_ARGS__)
