#include "../core/pch.h"

#include "ServiceTools.h"
#include "../platform/Journal.h"
#include "../platform/HidingRules.h"

/**
 * @file ServiceTools_Log.cpp
 * @brief Макросы REPORT_* и NEUTRAL_REPORT_*: выход в журнал и включение журнала
 *
 * Файл, формат, уровень и список объектов ведёт Journal. Здесь - только то, что нужно макросам.
 */

namespace ServiceTools {
namespace {

// U+FDD0 и U+FDD1 - "несимволы" Юникода для внутренних нужд программы: в настоящем тексте их нет.
constexpr std::string_view kForeignBegin = "\xEF\xB7\x90";
constexpr std::string_view kForeignEnd = "\xEF\xB7\x91";
constexpr char16_t kForeignBegin16 = 0xFDD0, kForeignEnd16 = 0xFDD1;
constexpr const char* kHiddenPart = "[приховано]";

bool EndsWith(const std::string& text, std::string_view tail) {
    return text.size() >= tail.size() && text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
}

/**
 * @brief Преобразует строку уровня логирования в уровень журнала
 * 
 * @param levelStr Название или число уровня, без учёта регистра; неизвестное - Info
 */
Journal::Level StringToLogLevel(const std::string& levelStr) {
    using Journal::Level;

    // Преобразование входной строки к нижнему регистру для регистронезависимого сравнения
    std::string lowerLevelStr = levelStr;
    std::transform(lowerLevelStr.begin(), lowerLevelStr.end(), lowerLevelStr.begin(), 
                   [](unsigned char c) { return std::tolower(c); });
    
    if (lowerLevelStr == "trace") return Level::Trace;
    if (lowerLevelStr == "debug") return Level::Debug;
    if (lowerLevelStr == "info") return Level::Info;
    if (lowerLevelStr == "warn" || lowerLevelStr == "warning") return Level::Warn;
    if (lowerLevelStr == "error" || lowerLevelStr == "err") return Level::Error;
    if (lowerLevelStr == "off" || lowerLevelStr == "none") return Level::Off;
    
    // Проверяем числовые значения
    if (lowerLevelStr == "5" || lowerLevelStr == "all") return Level::Trace;  // 5 = Trace
    if (lowerLevelStr == "4") return Level::Debug;                           // 4 = Debug
    if (lowerLevelStr == "3") return Level::Info;                            // 3 = Info
    if (lowerLevelStr == "2") return Level::Warn;                            // 2 = Warn
    if (lowerLevelStr == "1") return Level::Error;                           // 1 = Error
    if (lowerLevelStr == "0") return Level::Off;                             // 0 = Off
    
    // По умолчанию возвращаем Info
    return Level::Info;
}

/**
 * @brief Получает имя компонента по его указателю
 * 
 * @param component Указатель на компонент, не nullptr
 * @return std::string Имя компонента, готовое для использования в логах
 */
std::string GetComponentName(const AddInNative* component) {
    try {
        // Получаем имя типа через RTTI
        const std::type_info& ti = typeid(*component);
        std::string fullName = ti.name();
        
        // Сначала удаляем все декораторы, которые могут быть добавлены компилятором
        // Например, для MSVC типичным форматом является "class ИмяКласса" или "struct ИмяКласса"
        static const std::string classPrefix = "class ";
        static const std::string structPrefix = "struct ";
        
        // Удаляем префикс "class " если есть
        if (fullName.find(classPrefix) == 0) {
            fullName.erase(0, classPrefix.length());
        }
        
        // Удаляем префикс "struct " если есть
        if (fullName.find(structPrefix) == 0) {
            fullName.erase(0, structPrefix.length());
        }
        
        // Находим имя класса без пространства имен (после последнего ::)
        size_t colonPos = fullName.find_last_of(':');
        size_t startPos = (colonPos == std::string::npos) ? 0 : colonPos + 1;
          // Находим позицию пробела после имени класса (если есть)
        size_t spacePos = fullName.find(' ', startPos);
        size_t endPos = (spacePos == std::string::npos) ? fullName.length() : spacePos;
        
        // Вырезаем имя класса
        std::string className = fullName.substr(startPos, endPos - startPos);
        
        // Удаляем возможные шаблонные параметры и прочие декораторы
        size_t templatePos = className.find('<');
        if (templatePos != std::string::npos) {
            className = className.substr(0, templatePos);
        }
        
        // Если после всех преобразований имя пусто или содержит только пробелы,
        // вернем информативное имя
        if (className.empty() || className.find_first_not_of(" \t\n\r") == std::string::npos) {
            return "Component_" + std::to_string(reinterpret_cast<uintptr_t>(component));
        }
        
        return className;
    }
    catch (...) {
        // В случае ошибки возвращаем уникальный идентификатор на основе адреса компонента
        return "UnknownComponent_" + std::to_string(reinterpret_cast<uintptr_t>(component));
    }
}

/**
 * @brief Единственный выход сообщений: событие msg в журнал, а без журнала Warn и Error - в OutputDebugString
 * 
 * @param levelStr Уровень, как его понимает StringToLogLevel
 * @param component Компонент; nullptr - нейтральное сообщение, источник - tag
 * @param message Текст без префиксов, может иметь отметки Foreign; байты не UTF-8 заменяются, сообщение остаётся
 * @return Разобранный уровень; Off, если разобрать не удалось
 */
Journal::Level Report(const char* levelStr, const AddInNative* component, const char* tag, const char* fn,
                      const std::string& message) noexcept {
    using Journal::Level;

    Level level = Level::Off;
    try {
        level = StringToLogLevel(levelStr);
        // Самый низкий уровень открытого журнала - Error, поэтому Enabled(Error) == false значит "журнала нет".
        const bool toJournal = Journal::Enabled(level);
        if (!toJournal && (level > Level::Warn || Journal::Enabled(Level::Error))) return level;
        const std::string src = component ? GetComponentName(component) : tag;
        const std::string text = SplitForeign(message).journal;   // до развилки: оба выхода без чужого
        if (toJournal) {
            Journal::Write({ level, "msg", component ? component->JournalId() : 0, {
                { "lvl", Journal::LevelName(level) },
                { "src", src },
                { "fn", fn },
                { "text", text },
            } });
            return level;
        }
        const std::string line = std::string("SimplyAddinConnect [") + Journal::LevelName(level) + "] [" + src + "::"
            + fn + "] " + text + "\n";
        OutputDebugStringW(U16StringToWString(SafeMB2WCHAR(line.c_str())).c_str());
    } catch (...) {   // память кончилась: сообщение пропущено
    }
    return level;
}

} // namespace

std::string Foreign(std::string_view text) {
    std::string out(kForeignBegin);
    for (const char c : text) {
        out += c;   // удаление отметки может сложить новую из соседних байтов, поэтому проверяется каждый хвост
        if (EndsWith(out, kForeignBegin) || EndsWith(out, kForeignEnd)) out.resize(out.size() - kForeignBegin.size());
    }
    return out.append(kForeignEnd);
}

ForeignSplit SplitForeign(std::string_view text) {
    ForeignSplit out;
    bool inside = false, broken = false;
    size_t known = 0;   // длина journal до конца последнего фрагмента
    for (size_t at = 0;;) {
        const size_t begin = text.find(kForeignBegin, at);
        const size_t mark = (std::min)(begin, text.find(kForeignEnd, at));
        const std::string_view piece = text.substr(at, mark == std::string_view::npos ? mark : mark - at);
        out.clean += piece;
        if (!inside) out.journal += piece;
        if (mark == std::string_view::npos) return out;
        out.foreign = true;
        if (mark == begin) {
            if (inside) broken = true;   // конец предыдущего потерян: до конца строки всё чужое
            else out.journal += kHiddenPart;
            inside = true;
        } else {
            if (!inside) {               // потеряно начало: чужим мог быть весь кусок
                out.journal.resize(known);
                out.journal += kHiddenPart;
            }
            inside = broken;
            known = out.journal.size();
        }
        at = mark + kForeignBegin.size();
    }
}

namespace {
std::string WorkValue(const Hiding::Rule& rule, std::string_view value) {
    return Hiding::Allows(rule, value) ? std::string(value) : Foreign(value);
}
} // namespace

std::string WorkPort(std::string_view port) { return WorkValue(Hiding::Device::ComPort(), port); }
std::string WorkAddress(std::string_view value) { return WorkValue(Hiding::Device::Address(), value); }
std::string WorkQueue(std::string_view name) { return WorkValue(Hiding::Device::PrintQueue(), name); }

std::u16string WithoutForeignMarks(std::u16string text) {
    text.erase(std::remove_if(text.begin(), text.end(),
                              [](char16_t c) { return c == kForeignBegin16 || c == kForeignEnd16; }), text.end());
    return text;
}

void ReportComponentEvent(AddInNative* component, const char* level, const char* method,
                          const std::string& message) noexcept {
    if (!component) return;
    try {
        // Отметки Foreign остаются в тексте: AddError сам отдаст 1С чистый, а ошибке вызова в журнале они нужны.
        if (Report(level, component, nullptr, method, message) == Journal::Level::Error)
            component->AddError(SafeMB2WCHAR(("[" + std::string(method) + "] " + message).c_str()), 0);
    } catch (...) {
    }
}

void NeutralReportImpl(const char* level, const char* method, const char* tag, const std::string& message) noexcept {
    Report(level, nullptr, tag, method, message);
}

void NeutralReportImpl(const char* level, const char* method, const std::string& message) noexcept {
    NeutralReportImpl(level, method, "General", message);
}

bool EnableComponentLogging(AddInNative* component, const std::string& logLevel, const std::string& logFilePath) {
    if (!component) return false;
    try {
        return Journal::Enable(component->JournalId(), StringToLogLevel(logLevel),
                               U16StringToWString(SafeMB2WCHAR(logFilePath.c_str())));
    } catch (...) {
        return false;
    }
}

std::string LogAttributesXml() {
    const Journal::Status status = Journal::State();
    const std::u16string path(status.path.begin(), status.path.end());
    return std::string("LogIsEnabled=\"") + (status.open ? "true" : "false") + "\" LogPath=\""
        + XmlEscape(SafeWCHAR2MB(path)) + "\"";
}

std::string LogSettingsGroupXml() {
    return
        "<Group Caption=\"Журналювання\">"
        "<Parameter Name=\"LogLevel\" Caption=\"Рівень деталізації\" TypeValue=\"String\" DefaultValue=\"Info\">"
        "<ChoiceList>"
        "<Item Value=\"Error\">Лише помилки</Item>"
        "<Item Value=\"Warn\">Попередження</Item>"
        "<Item Value=\"Info\">Звичайний, з обміном</Item>"
        "<Item Value=\"Debug\">Детальний</Item>"
        "<Item Value=\"Trace\">Повний, з кожним опитуванням</Item>"
        "</ChoiceList>"
        "</Parameter>"
        "<Parameter Name=\"LogPath\" Caption=\"Файл журналу (порожньо — журнал не ведеться)\""
        " TypeValue=\"String\" DefaultValue=\"\"/>"
        "</Group>";
}

} // namespace ServiceTools
