#include "../core/pch.h"
#include "Journal.h"
#include "../version.h"

#define JOURNAL_STRINGIZE_IMPL(text) #text
#define JOURNAL_STRINGIZE(text) JOURNAL_STRINGIZE_IMPL(text)

namespace Journal {
namespace {

using nlohmann::ordered_json;
using std::chrono::steady_clock;

constexpr size_t kMaxProcessName = 100;   // meta мусить вміщатись у початок файла, за яким його впізнають

// (номер відкриття << 8) | рівень. Рівень Off - журналу немає або відкриття позначено закритим. Позначка діє лише
// на свій номер: хто не дочекався замка, не закриє журнал, який тим часом відкрили знову.
std::atomic<uint64_t> active{ 0 };
std::atomic<steady_clock::rep> activeOrigin{ 0 };   // origin останнього відкриття: замка журналу автор обміну не чекає

uint64_t Pack(uint64_t number, Level level) { return number << 8 | static_cast<uint64_t>(level); }
uint64_t NumberOf(uint64_t value) { return value >> 8; }
Level LevelOf(uint64_t value) { return static_cast<Level>(value & 0xFF); }

struct Object {
    std::string cls;        // порожньо - ще не зареєстровано
    std::string protocol;
    bool enabledJournal = false;
};

/// Одне відкриття журналу. Усе - під fileMutex.
struct Opened {
    Opened(uint64_t number, Level level, std::wstring asked, const JournalFileParams& params)
        : number(number), level(level), asked(std::move(asked)),
          file([this](int part) { return FirstLines(part); }, params) {}

    std::vector<std::string> FirstLines(int part);
    std::string Line(const char* ev, unsigned object, const ordered_json& fields) const;

    const uint64_t number;
    Level level;
    const std::wstring asked;        // заданий шлях, повний
    steady_clock::time_point origin; // момент meta з part = 1
    Moment moment;                   // момент події, яку пишемо; його ж бере meta нової частини
    JournalFile file;
};

// Порядок замків: fileMutex, тоді objectsMutex. Під objectsMutex немає ні файлових дій, ні очікувань.
struct Process {
    std::timed_mutex fileMutex;
    std::unique_ptr<Opened> opened;
    uint64_t openings = 0;
    Params params;

    std::mutex objectsMutex;
    std::map<unsigned, Object> objects;
    unsigned lastObject = 0;
};

/// Не руйнується: під час завершення процесу ще можуть писати інші статики.
Process& Current() {
    static Process* const process = new Process;
    return *process;
}

std::string Utf8(const std::wstring& text) {
    const int length = static_cast<int>(text.size());
    std::string out(WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(), static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

void Report(const char* reason) noexcept {
    try {
        const std::string text = std::string("SimplyAddinConnect, журнал: ") + reason + "\n";
        std::wstring wide(text.size(), L'\0');
        wide.resize(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                                        static_cast<int>(wide.size())));
        OutputDebugStringW(wide.c_str());
    } catch (...) {
    }
}

/// Міняє рівень відкриття; воно вже закрите чи не останнє - false.
bool ChangeLevel(uint64_t number, Level level) noexcept {
    uint64_t value = active.load();
    while (NumberOf(value) == number && LevelOf(value) != Level::Off)
        if (active.compare_exchange_weak(value, Pack(number, level))) return true;
    return false;
}

/// Позначає відкриття закритим; файл закриє FileLock того, хто тримає замок. Причину називає той, хто позначив.
void MarkClosed(uint64_t number, const char* reason = nullptr) noexcept {
    if (ChangeLevel(number, Level::Off) && reason) Report(reason);
}

/// Замок файла. Не дістав за межу часу - журнал, який бачили до очікування, позначено закритим.
class FileLock {
public:
    FileLock() : seen_(active.load()), lock_(Current().fileMutex, Current().params.limit) {
        if (lock_) CloseMarked();
        else MarkClosed(NumberOf(seen_), "замок журналу зайнято довше за межу часу");
    }
    ~FileLock() { if (lock_) CloseMarked(); }
    explicit operator bool() const { return lock_.owns_lock(); }

private:
    static void CloseMarked() { if (LevelOf(active.load()) == Level::Off) Current().opened.reset(); }

    const uint64_t seen_;
    std::unique_lock<std::timed_mutex> lock_;
};

/// 2026-12-24T15:04:05.123+02:00
std::string WallText(std::chrono::system_clock::time_point wall) {
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;   // одиниці FILETIME
    constexpr int64_t kUnixEpoch = 116444736000000000;
    constexpr int64_t kMinute = 600'000'000;
    ULARGE_INTEGER utc, local;
    utc.QuadPart = kUnixEpoch + std::chrono::duration_cast<Ticks>(wall.time_since_epoch()).count();
    utc.QuadPart -= utc.QuadPart % 10'000;   // SYSTEMTIME тримає мілісекунди
    FILETIME fileTime{ utc.LowPart, utc.HighPart };
    SYSTEMTIME utcParts{}, parts{};
    FileTimeToSystemTime(&fileTime, &utcParts);
    SystemTimeToTzSpecificLocalTime(nullptr, &utcParts, &parts);
    SystemTimeToFileTime(&parts, &fileTime);
    local.LowPart = fileTime.dwLowDateTime;
    local.HighPart = fileTime.dwHighDateTime;
    const int offset = static_cast<int>(static_cast<int64_t>(local.QuadPart - utc.QuadPart) / kMinute);
    char text[64];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%03d%c%02d:%02d", parts.wYear, parts.wMonth,
                  parts.wDay, parts.wHour, parts.wMinute, parts.wSecond, parts.wMilliseconds, offset < 0 ? '-' : '+',
                  std::abs(offset) / 60, std::abs(offset) % 60);
    return text;
}

std::string ProcessName() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return Utf8(path.substr(path.find_last_of(L'\\') + 1, kMaxProcessName));
}

ordered_json ObjectFields(const Object& object, const char* state) {
    ordered_json fields{ { "cls", object.cls }, { "state", state } };
    if (!object.protocol.empty()) fields["protocol"] = object.protocol;
    return fields;
}

std::string Opened::Line(const char* ev, unsigned object, const ordered_json& fields) const {
    ordered_json line{
        { "ev", ev },
        { "t", std::chrono::duration_cast<std::chrono::milliseconds>(moment.steady - origin).count() },
        { "wall", WallText(moment.wall) },
    };
    if (object != 0) line["obj"] = object;
    if (fields.is_object()) line.insert(fields.begin(), fields.end());
    return line.dump(-1, ' ', false, ordered_json::error_handler_t::replace);
}

std::vector<std::string> Opened::FirstLines(int part) {
    if (part == 1) {
        moment = Now();
        origin = moment.steady;
    }
    std::vector<std::string> lines{ Line("meta", 0, {
        { "fmt", 1 },
        { "tool", "component" },
        { "ver", JOURNAL_STRINGIZE(VERSION_FULL) },
        { "bits", static_cast<int>(sizeof(void*) * 8) },
        { "pid", GetCurrentProcessId() },
        { "proc", ProcessName() },
        { "part", part },
        { "lvl", LevelName(level) },
    }) };
    std::lock_guard<std::mutex> lock(Current().objectsMutex);
    for (const auto& [id, object] : Current().objects)
        if (!object.cls.empty()) lines.push_back(Line("object", id, ObjectFields(object, "live")));
    return lines;
}

/// Під fileMutex. Довгий чи невдалий запис позначає журнал закритим.
void WriteLocked(const Event& event) noexcept {
    try {
        if (!Enabled(event.level)) return;   // за час чекання журнал закрили або рівень змінили
        Process& process = Current();
        Opened& opened = *process.opened;
        // Подія з черги сталась до цього відкриття: журнал тим часом перемкнули чи відкрили знову.
        if (event.at && event.at->steady < opened.origin) return;
        opened.moment = event.at ? *event.at : Now();
        std::string line = opened.Line(event.ev, event.object, event.fields);
        // Половина частини: друга лишається на meta і живі об'єкти. Довша подія щоразу починала б нову частину.
        if (line.size() > process.params.file.partSize / 2)
            line = opened.Line(event.ev, event.object, { { "tooLong", line.size() } });

        const auto start = steady_clock::now();
        if (!opened.file.Write(line)) MarkClosed(opened.number, opened.file.Reason().c_str());
        else if (steady_clock::now() - start > process.params.limit)
            MarkClosed(opened.number, "запис тривав довше за межу часу");
    } catch (...) {   // пам'ять скінчилась: подію пропущено
    }
}

/// Ставить ознаку "вмикав"; повертає попередню.
bool ExchangeEnabledJournal(unsigned object, bool value) {
    std::lock_guard<std::mutex> lock(Current().objectsMutex);
    const auto found = Current().objects.find(object);
    return found != Current().objects.end() && std::exchange(found->second.enabledJournal, value);
}

bool SamePath(const std::wstring& left, const std::wstring& right) {
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool Refuse(const char* reason) {
    Report(reason);
    return false;
}

} // namespace

const char* LevelName(Level level) {
    switch (level) {
    case Level::Error: return "error";
    case Level::Warn:  return "warn";
    case Level::Info:  return "info";
    case Level::Debug: return "debug";
    case Level::Trace: return "trace";
    default:           return "off";
    }
}

Moment Now() { return { steady_clock::now(), std::chrono::system_clock::now() }; }

bool Enabled(Level level) noexcept {
    const Level current = LevelOf(active.load());
    return current != Level::Off && level <= current;
}

uint64_t Opening() noexcept { return NumberOf(active.load()); }

bool Predates(const Moment& moment) noexcept { return moment.steady.time_since_epoch().count() < activeOrigin.load(); }

void Write(const Event& event) noexcept {
    if (!Enabled(event.level)) return;
    FileLock lock;
    if (lock) WriteLocked(event);
}

unsigned NewObject() noexcept {
    try {
        std::lock_guard<std::mutex> lock(Current().objectsMutex);
        const unsigned object = ++Current().lastObject;
        Current().objects[object];
        return object;
    } catch (...) {
        return 0;
    }
}

// Перелік міняється під тим самим fileMutex, що й запис new і done: інакше нова частина між ними показала б
// об'єкт двічі або не показала б зовсім. Замка не дочекались - перелік міняється все одно, а рядка у файлі немає.
void ObjectCreated(unsigned object, const std::string& cls, const std::string& protocol) noexcept {
    try {
        Object created{ cls, protocol };
        FileLock lock;
        if (lock) WriteLocked({ Level::Error, "object", object, ObjectFields(created, "new") });
        std::lock_guard<std::mutex> objectsLock(Current().objectsMutex);
        const auto found = Current().objects.find(object);
        if (found == Current().objects.end()) return;
        found->second.cls = std::move(created.cls);
        found->second.protocol = std::move(created.protocol);
    } catch (...) {
    }
}

void ObjectDone(unsigned object) noexcept {
    FileLock lock;
    try {
        Object done;
        {
            std::lock_guard<std::mutex> objectsLock(Current().objectsMutex);
            const auto found = Current().objects.find(object);
            if (found != Current().objects.end()) done = found->second;
        }
        if (lock && !done.cls.empty()) WriteLocked({ Level::Error, "object", object, ObjectFields(done, "done") });
    } catch (...) {
    }
    std::lock_guard<std::mutex> objectsLock(Current().objectsMutex);
    Current().objects.erase(object);
    if (lock && Current().objects.empty()) MarkClosed(NumberOf(active.load()));
}

bool Enable(unsigned object, Level level, const std::wstring& path) noexcept {
    if (level == Level::Off) {
        Disable(object);
        return true;
    }
    try {
        const std::wstring asked = JournalLocalPath(path);
        FileLock lock;
        if (!lock) return Refuse("ввімкнення не дочекалось замка");
        Process& process = Current();
        Opened* const old = process.opened.get();
        if (path.empty() && !old) return Refuse("шлях не задано");
        if (path.empty() || (old && (SamePath(asked, old->asked) || SamePath(asked, old->file.Path())))) {
            old->level = level;
            if (!path.empty()) ExchangeEnabledJournal(object, true);
            return ChangeLevel(old->number, level);
        }

        auto next = std::make_unique<Opened>(++process.openings, level, asked, process.params.file);
        const auto start = steady_clock::now();
        if (!next->file.Open(path)) return Refuse(next->file.Reason().c_str());
        if (steady_clock::now() - start > process.params.limit) return Refuse("відкриття тривало довше за межу часу");
        if (old) {
            WriteLocked({ Level::Error, "msg", object, {
                { "lvl", LevelName(Level::Info) },
                { "src", "Journal" },
                { "fn", __func__ },
                { "text", "Журнал перемкнуто на інший файл" },   // без шляху: приховування сюди не дістає
            } });
        }
        activeOrigin.store(next->origin.time_since_epoch().count());
        active.store(Pack(next->number, level));
        process.opened = std::move(next);
        ExchangeEnabledJournal(object, true);
        return true;
    } catch (...) {
        return Refuse("виняток під час ввімкнення");   // без e.what(): там може бути шлях
    }
}

void Disable(unsigned object) noexcept {
    if (!ExchangeEnabledJournal(object, false)) return;
    FileLock lock;
    if (lock) MarkClosed(NumberOf(active.load()));
}

Status State() noexcept {
    try {
        FileLock lock;
        if (lock && Current().opened) return { true, Current().opened->file.Path() };
    } catch (...) {
    }
    return {};
}

void SetParams(Params params) { Current().params = std::move(params); }

} // namespace Journal
