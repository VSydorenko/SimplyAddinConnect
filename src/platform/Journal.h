#pragma once
#include <chrono>
#include <optional>
#include <string>
#include <nlohmann/json.hpp>
#include "JournalFile.h"

/// Журнал компоненти: один стан на процес - шлях, рівень, файл, перелік живих об'єктів.
/// Пише на потоці автора під одним замком. Винятків назовні немає; на замок чекають не довше межі часу.
/// Про AddInNative і макроси не знає; ServiceTools і REPORT_* звідси не кликати - рекурсія під замком.
namespace Journal {

enum class Level { Off, Error, Warn, Info, Debug, Trace };   // числа приймає ИспользоватьЛогирование

/// Назва рівня для поля lvl: "error", "warn", ...
const char* LevelName(Level level);

struct Moment {
    std::chrono::steady_clock::time_point steady;
    std::chrono::system_clock::time_point wall;
};
Moment Now();

struct Event {
    Level level = Level::Info;       ///< найнижчий рівень журналу, на якому подія пишеться
    const char* ev = "";
    unsigned object = 0;             ///< 0 - нічия
    nlohmann::ordered_json fields;   ///< об'єкт; ev, t, wall, obj додає журнал
    std::optional<Moment> at;        ///< немає - момент запису; старша за відкриття журналу подія не пишеться
};

/// Одна атомарна перевірка: кликати до побудови події. Журналу немає - false.
bool Enabled(Level level) noexcept;
/// Номер останнього відкриття журналу, росте; зміна рівня й закриття його не міняють. Момент, узятий після читання
/// номера, не старший за це відкриття.
uint64_t Opening() noexcept;
/// Момент старший за останнє відкриття: подію з ним Write не запише.
bool Predates(const Moment& moment) noexcept;
void Write(const Event& event) noexcept;

// ---- Об'єкти компоненти ----

/// Новий номер. Від цього моменту об'єкт живий, але у файлі його ще немає.
unsigned NewObject() noexcept;
/// Клас став відомий: пише object new. protocol порожній - поля немає.
void ObjectCreated(unsigned object, const std::string& cls, const std::string& protocol) noexcept;
/// Пише object done; об'єкт був останнім - файл закрито.
void ObjectDone(unsigned object) noexcept;

// ---- Ввімкнення ----

/// Діє останнє ввімкнення; об'єкт дістає ознаку "вмикав". Не вдалось - false, чинний журнал лишається.
/// level = Off - те саме, що Disable. Порожній path - лише новий рівень чинного журналу, без ознаки.
bool Enable(unsigned object, Level level, const std::wstring& path) noexcept;
/// Закриває журнал, якщо об'єкт його вмикав, і знімає ознаку; інакше нічого.
void Disable(unsigned object) noexcept;

struct Status {
    bool open = false;
    std::wstring path;   ///< справжній файл, зокрема .sN
};
Status State() noexcept;

/// Лише для тестів; ставити, поки журнал закрито й інших потоків немає.
struct Params {
    JournalFileParams file;
    std::chrono::milliseconds limit{ 2000 };   ///< на один запис, одне відкриття й одне чекання замка
};
void SetParams(Params params);

} // namespace Journal
