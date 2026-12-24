#include "../core/pch.h"

#include "ServiceTools.h"
#include "../platform/Journal.h"

/**
 * @file ServiceTools_Log.cpp
 * @brief Макросы REPORT_* и NEUTRAL_REPORT_*: выход в журнал и включение журнала
 *
 * Файл, формат, уровень и список объектов ведёт Journal. Здесь - только то, что нужно макросам.
 */

namespace ServiceTools {
namespace {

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
 * @brief Единственный выход сообщений: событие msg в журнал, а без журнала Warn и Error - в OutputDebugString
 * 
 * @param component Компонент; nullptr - нейтральное сообщение, источник - tag
 * @param text Текст без префиксов; байты не UTF-8 заменяются, сообщение остаётся
 */
void Report(Journal::Level level, const AddInNative* component, const char* tag, const char* fn,
            const std::string& text) noexcept {
    using Journal::Level;

    // Самый низкий уровень открытого журнала - Error, поэтому Enabled(Error) == false значит "журнала нет".
    const bool toJournal = Journal::Enabled(level);
    if (!toJournal && (level > Level::Warn || Journal::Enabled(Level::Error))) return;
    try {
        const std::string src = component ? GetComponentName(component) : tag;
        if (toJournal) {
            Journal::Write({ level, "msg", component ? component->JournalId() : 0, {
                { "lvl", Journal::LevelName(level) },
                { "src", src },
                { "fn", fn },
                { "text", text },
            } });
            return;
        }
        const std::string line = std::string("SimplyAddinConnect [") + Journal::LevelName(level) + "] [" + src + "::"
            + fn + "] " + text + "\n";
        OutputDebugStringW(U16StringToWString(SafeMB2WCHAR(line.c_str())).c_str());
    } catch (...) {   // память кончилась: сообщение пропущено
    }
}

} // namespace

void ReportComponentEvent(AddInNative* component, const char* level, const char* method,
                          const std::string& message) noexcept {
    if (!component) return;
    try {
        const Journal::Level value = StringToLogLevel(level);
        Report(value, component, nullptr, method, message);
        if (value == Journal::Level::Error)
            component->AddError(SafeMB2WCHAR(("[" + std::string(method) + "] " + message).c_str()), 0);
    } catch (...) {
    }
}

void NeutralReportImpl(const char* level, const char* method, const char* tag, const std::string& message) noexcept {
    try {
        Report(StringToLogLevel(level), nullptr, tag, method, message);
    } catch (...) {
    }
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

} // namespace ServiceTools
