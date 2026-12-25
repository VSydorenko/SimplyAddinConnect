// journal_selftest — L0.11-харнес журналу компоненти без 1С і без UAPKI.
// Другий процес — цей самий exe: --open <шлях> | --probe <шлях> | --kill <шлях>.
// УВАГА: pch.h тут НЕ підключається (правило tests/).
#include "../src/platform/ExchangeJournal.h"
#include "../src/platform/Journal.h"
#include <windows.h>
#include <aclapi.h>
#include <winnetwk.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

static int g_failed = 0;
#define CHECK(cond, name) do { \
    if (cond) { std::printf("[PASS] %s\n", name); } \
    else { std::printf("[FAIL] %s\n", name); ++g_failed; } \
} while (0)

static void Skip(const char* name, const std::string& why) { std::printf("[SKIP] %s: %s\n", name, why.c_str()); }

// ---- Допоміжне ----

/// Власна тимчасова тека тесту; прибирається на кожному виході.
struct TempDir {
    fs::path path;
    TempDir() {
        static int number = 0;
        path = fs::temp_directory_path()
            / ("journal_selftest_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++number));
        fs::create_directories(path);
    }
    ~TempDir() { std::error_code ignored; fs::remove_all(path, ignored); }
};

static std::string ReadAll(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
}

static void WriteAll(const fs::path& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary) << bytes;
}

static bool Contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
static bool IsEmptyDir(const fs::path& path) { return fs::directory_iterator(path) == fs::directory_iterator(); }

static const std::string kMeta = R"({"ev":"meta","fmt":1,"tool":"component","part":)";
static std::vector<std::string> Meta(int part) { return { kMeta + std::to_string(part) + "}" }; }

static const std::string kOldText =
    "[2026-07-21 10:00:00.123] [AddinECRPrivatJSON] [info] Логирование инициализировано\r\n"
    "[2026-07-21 10:00:01.456] [General] [debug] password=1\r\n";
static const std::string kOtherAppText =
    "[2026-07-21 10:00:00.123] [OtherApp] [info] чужа програма, той самий шаблон spdlog\r\n";
static const std::string kFieldKitText = R"({"ev":"meta","fmt":1,"tool":"ssi-probe"})" "\n" R"({"ev":"tx"})" "\n";

static DWORD RunSelf(const wchar_t* mode, const fs::path& path) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(exe) + L"\" " + mode + L" \"" + path.wstring() + L"\"";
    STARTUPINFOW startup{ sizeof(startup) };
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
        return MAXDWORD;
    DWORD code = MAXDWORD;
    if (WaitForSingleObject(process.hProcess, 15000) == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
    else TerminateProcess(process.hProcess, code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code;
}

/// Інший процес відкриває файл на запис, дозволяючи решті все; повертає код помилки, 0 - відкрив.
static DWORD ProbeWrite(const fs::path& path) { return RunSelf(L"--probe", path); }

static int ChildProbe(const wchar_t* path) {
    const HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return static_cast<int>(GetLastError());
    CloseHandle(file);
    return 0;
}

static int ChildOpen(const wchar_t* path) {
    JournalFile file(Meta);
    return file.Open(path) && file.Write(R"({"ev":"msg","text":"child"})") ? 0 : 1;
}

// ---- Шлях із кирилицею ----
static void TestCyrillicPath() {
    TempDir dir;
    const fs::path path = dir.path / L"Журнал каси" / L"обмін.log";
    JournalFile file(Meta);
    CHECK(file.Open(path) && file.Write(R"({"ev":"msg"})"), "кирилиця: журнал відкрито, теку створено, подію записано");
    CHECK(file.Path() == path.wstring(), "кирилиця: ім'я файла - рівно задане");
    CHECK(ReadAll(path) == Meta(1)[0] + "\n{\"ev\":\"msg\"}\n", "кирилиця: у файлі meta і подія");
}

// ---- Тека без прав ----

/// Забороняє всім створювати файли в теці; повертає права на кожному виході.
struct DenyCreate {
    std::wstring dir;
    PACL before = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    bool active = false;

    explicit DenyCreate(const fs::path& path) : dir(path.wstring()) {
        if (GetNamedSecurityInfoW(dir.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &before,
                                  nullptr, &descriptor) != ERROR_SUCCESS) return;
        BYTE everyone[SECURITY_MAX_SID_SIZE];
        DWORD size = sizeof(everyone);
        CreateWellKnownSid(WinWorldSid, nullptr, everyone, &size);
        EXPLICIT_ACCESSW deny{};
        deny.grfAccessPermissions = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
        deny.grfAccessMode = DENY_ACCESS;
        deny.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        deny.Trustee.ptstrName = reinterpret_cast<LPWSTR>(everyone);
        PACL denied = nullptr;
        if (SetEntriesInAclW(1, &deny, before, &denied) != ERROR_SUCCESS) return;
        active = Apply(denied);
        LocalFree(denied);
    }
    ~DenyCreate() {
        if (active && !Apply(before)) { std::printf("[FAIL] права теки не повернуто\n"); ++g_failed; }
        LocalFree(descriptor);
    }
    bool Apply(PACL acl) {
        return SetNamedSecurityInfoW(dir.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, acl,
                                     nullptr) == ERROR_SUCCESS;
    }
};

static void TestDeniedDirectory() {
    TempDir dir;
    DenyCreate deny(dir.path);
    const HANDLE probe = CreateFileW((dir.path / L"probe").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                     FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    const DWORD error = GetLastError();
    if (probe != INVALID_HANDLE_VALUE) CloseHandle(probe);
    if (probe != INVALID_HANDLE_VALUE || error != ERROR_ACCESS_DENIED) {
        Skip("тека без прав", "заборона ACL не діє");
        return;
    }
    JournalFile file(Meta);
    CHECK(!file.Open(dir.path / L"j.log") && !file.IsOpen(), "тека без прав: журналу немає");
    CHECK(Contains(file.Reason(), R"("ext":".log"}, код 5)"), "тека без прав: причина - код 5 на заданому шляху, а не на .sN");
    CHECK(!Contains(file.Reason(), "journal_selftest") && !Contains(file.Reason(), "j.log"),
          "тека без прав: у причині вид місця, а не шлях");
}

// ---- Мережевий шлях ----

/// Мережевий диск на вільній літері; відключається на кожному виході.
struct NetworkDrive {
    std::wstring name;   // "X:" або порожньо
    explicit NetworkDrive(std::wstring share) {
        for (wchar_t letter = L'D'; letter <= L'Z' && name.empty(); ++letter) {
            std::wstring drive = { letter, L':' };
            wchar_t remote[MAX_PATH];
            DWORD size = MAX_PATH;
            // Літеру запам'ятованого, але недоступного диска не займаємо.
            if (GetDriveTypeW((drive + L"\\").c_str()) != DRIVE_NO_ROOT_DIR
                || WNetGetConnectionW(drive.c_str(), remote, &size) != ERROR_NOT_CONNECTED) continue;
            NETRESOURCEW resource{};
            resource.dwType = RESOURCETYPE_DISK;
            resource.lpLocalName = drive.data();
            resource.lpRemoteName = share.data();
            if (WNetAddConnection2W(&resource, nullptr, nullptr, CONNECT_TEMPORARY) != NO_ERROR) return;
            name = drive;
        }
    }
    ~NetworkDrive() {
        if (!name.empty() && WNetCancelConnection2W(name.c_str(), 0, TRUE) != NO_ERROR) {
            std::printf("[FAIL] мережевий диск не відключено\n");
            ++g_failed;
        }
    }
};

static void TestNetworkPath() {
    TempDir dir;
    const std::wstring local = dir.path.wstring();                        // X:\...
    const std::wstring share = L"\\\\127.0.0.1\\" + local.substr(0, 1) + L"$";
    const std::wstring remote = share + local.substr(2);
    if (GetFileAttributesW(remote.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Skip("мережевий шлях", "адміністративна спільна тека 127.0.0.1 недоступна");
        return;
    }
    // Теки "нова" немає: звернення до мережі створило б її, і це видно локально.
    const std::wstring target = L"\\нова\\j.log";
    JournalFile file(Meta);
    CHECK(!file.Open(remote + target) && IsEmptyDir(dir.path), "UNC: відхилено, до мережі не звертались");
    CHECK(!file.Open(L"\\\\?\\UNC" + remote.substr(1) + target) && IsEmptyDir(dir.path),
          "\\\\?\\UNC\\: відхилено, до мережі не звертались");

    {
        NetworkDrive drive(share);
        if (drive.name.empty()) {
            Skip("мережевий диск", "диск не підключено");
        } else {
            const std::wstring mapped = drive.name + local.substr(2);
            CHECK(GetDriveTypeW((drive.name + L"\\").c_str()) == DRIVE_REMOTE && fs::exists(mapped),
                  "мережевий диск підключено, тека через нього видна");
            CHECK(!file.Open(mapped + target), "мережевий диск: відхилено");
            CHECK(IsEmptyDir(dir.path), "мережевий диск: до мережі не звертались");
        }
    }

    const fs::path link = dir.path / L"link";
    fs::create_directory(dir.path / L"target");
    if (!CreateSymbolicLinkW(link.c_str(), (remote + L"\\target").c_str(),
                             SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        Skip("перехід теки на мережу", "немає права на символьне посилання, код " + std::to_string(GetLastError()));
        return;
    }
    if (!fs::exists(link / L".")) {
        Skip("перехід теки на мережу", "символьні посилання на мережу вимкнено");
        return;
    }
    CHECK(!file.Open(link / L"j.log"), "перехід теки на мережу: відхилено за справжнім шляхом");
    CHECK(IsEmptyDir(dir.path / L"target"), "перехід теки на мережу: порожнього файла не лишилось");
}

// ---- Один записувач ----
static void TestSecondProcess() {
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    DWORD duringChange = 0;
    JournalFileParams params;
    params.partSize = 200;
    JournalFile file([&](int part) {
        if (part == 2) duringChange = ProbeWrite(path);
        return Meta(part);
    }, params);
    CHECK(file.Open(path) && file.Path() == path.wstring(), "другий процес: перший тримає саме <шлях>");
    CHECK(ProbeWrite(path) == ERROR_SHARING_VIOLATION, "один записувач: інший процес не відкриє журнал на запис");

    CHECK(RunSelf(L"--open", path) == 0, "другий процес: журнал відкрито");
    CHECK(Contains(ReadAll(path.wstring() + L".s2"), "child") && !Contains(ReadAll(path), "child"),
          "другий процес: пише в <шлях>.s2, а не в <шлях>");

    const std::string event = R"({"ev":"msg","text":")" + std::string(100, 'x') + "\"}";
    CHECK(file.Write(event) && file.Write(event), "зміна частини: обидві події записано");
    CHECK(ReadAll(path) == Meta(2)[0] + "\n" + event + "\n"
              && ReadAll(path.wstring() + L".1") == Meta(1)[0] + "\n" + event + "\n",
          "зміна частини: перша подія в .1, друга - у новому файлі після meta");
    CHECK(duringChange == ERROR_SHARING_VIOLATION && ProbeWrite(path) == ERROR_SHARING_VIOLATION,
          "зміна частини: новий файл інший процес на запис не відкриє");
}

// ---- Старий журнал і чужі файли ----
static void TestOldJournalRemoved() {
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    WriteAll(path, kOldText);
    for (int number = 1; number <= 5; ++number)
        WriteAll(dir.path / (L"j." + std::to_wstring(number) + L".log"), number == 3 ? kOtherAppText : kOldText);
    JournalFile file(Meta);
    CHECK(file.Open(path) && ReadAll(path) == Meta(1)[0] + "\n", "старий журнал: замість нього новий, старих даних немає");
    bool removed = true;
    for (int number : { 1, 2, 4, 5 }) removed = removed && !fs::exists(dir.path / (L"j." + std::to_wstring(number) + L".log"));
    CHECK(removed, "старий журнал: частини spdlog видалено");
    CHECK(ReadAll(dir.path / L"j.3.log") == kOtherAppText, "старий журнал: чужий файл серед частин той самий побайтово");
}

static void TestForeignFileKept() {
    const struct { const char* name; std::string text; } foreign[] = {
        { "чужий файл із тим самим шаблоном рядка, але іншим ім'ям", kOtherAppText },
        { "запис польового комплекту (meta з іншим tool)", kFieldKitText },
        { "довільний текст без переводу рядка", "нотатки" },
    };
    for (const auto& item : foreign) {
        TempDir dir;
        const fs::path path = dir.path / L"j.log";
        JournalFile file(Meta);
        WriteAll(path, item.text);
        const bool opened = file.Open(path);
        CHECK(!opened && ReadAll(path) == item.text && !fs::exists(path.wstring() + L".s2"),
              (std::string(item.name) + " на <шлях>: журналу немає, файл той самий побайтово").c_str());
        file.Close();
        fs::remove(path);
        WriteAll(path.wstring() + L".2", item.text);
        CHECK(!file.Open(path) && ReadAll(path.wstring() + L".2") == item.text && !fs::exists(path),
              (std::string(item.name) + " на <шлях>.2: журналу немає, файл той самий побайтово").c_str());
    }

    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    JournalFileParams params;
    params.partSize = 200;
    JournalFile first(Meta, params);
    CHECK(first.Open(path), "чужий на .s2: <шлях> зайнято");
    WriteAll(path.wstring() + L".s2", kOtherAppText);
    JournalFile second(Meta);
    CHECK(second.Open(path) && second.Path() == path.wstring() + L".s3"
              && ReadAll(path.wstring() + L".s2") == kOtherAppText,
          "чужий на .s2: журнал у .s3, чужий файл той самий побайтово");

    // Чужий файл з'явився на місці частини вже під час роботи: журнал закривається, як і під час відкриття.
    for (const wchar_t* part : { L".1", L".2" }) WriteAll(path.wstring() + part, Meta(1)[0] + "\n");
    WriteAll(path.wstring() + L".3", kOtherAppText);
    const std::string event = R"({"ev":"msg","text":")" + std::string(100, 'x') + "\"}";
    CHECK(first.Write(event), "чужий на .3 під час зсуву: поки зсув не потрібен, запис триває");
    CHECK(!first.Write(event) && !first.IsOpen() && Contains(first.Reason(), "чужий файл"),
          "чужий на .3 під час зсуву: журнал закрито, причину названо");
    CHECK(ReadAll(path.wstring() + L".3") == kOtherAppText, "чужий на .3 під час зсуву: файл той самий побайтово");
}

// ---- Journal: спільне ----
using Journal::Level;
using Clock = std::chrono::steady_clock;

constexpr DWORD kKilled = 77;   // код виходу --kill: MAXDWORD і 0 мають інші причини

/// Об'єкт компоненти: номер, реєстрація, знищення.
struct TestObject {
    const unsigned id = Journal::NewObject();
    explicit TestObject(const char* cls = "TestClass", const char* protocol = "") {
        Journal::ObjectCreated(id, cls, protocol);
    }
    ~TestObject() { Journal::ObjectDone(id); }
};

static void Say(const std::string& text, unsigned object = 0, Level level = Level::Info) {
    Journal::Write({ level, "msg", object, { { "text", text } } });
}

/// Рядки файла; рядок, що не розбирається, - discarded.
static std::vector<nlohmann::json> Lines(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<nlohmann::json> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(nlohmann::json::parse(line, nullptr, false));
    return lines;
}

static int Count(const fs::path& path, const char* key, const nlohmann::json& value) {
    int count = 0;
    for (const auto& line : Lines(path)) count += line.is_object() && line.contains(key) && line[key] == value;
    return count;
}

/// Журнал пише саме сюди: і за його станом, і за дескриптором, який бачить інший процес.
static bool WritesTo(const fs::path& path) {
    const Journal::Status state = Journal::State();
    return state.open && state.path == path.wstring() && ProbeWrite(path) == ERROR_SHARING_VIOLATION;
}

/// Спершу дескриптор: State бере замок і сам закрив би файл, який лишився відкритим.
static bool Closed(const fs::path& path) {
    return ProbeWrite(path) == 0 && !Journal::Enabled(Level::Error) && !Journal::State().open;
}

// ---- Живі об'єкти (п. 1) ----
static void TestLastObjectCloses() {
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    {
        TestObject second("Second", "ssi");
        {
            TestObject first("First");
            CHECK(Journal::Enable(first.id, Level::Info, path) && Journal::Enable(second.id, Level::Info, path)
                      && WritesTo(path), "два об'єкти: обидва ввімкнули журнал");
        }
        Say("after first", second.id);
        CHECK(WritesTo(path) && Count(path, "text", "after first") == 1, "два об'єкти: один знищено, другий пише");
    }
    CHECK(Closed(path), "два об'єкти: знищено останній, файл закрито");
    const auto lines = Lines(path);
    CHECK(lines.back()["state"] == "done" && lines.back()["cls"] == "Second" && lines.back()["protocol"] == "ssi",
          "два об'єкти: останній рядок - object done останнього");
}

// ---- Правила ввімкнення (п. 2) ----
static void TestEnableRules() {
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    const fs::path other = dir.path / L"other.log";
    TestObject owner, stranger;
    CHECK(!Journal::Enable(owner.id, Level::Info, L"") && !Journal::State().open, "порожній шлях, журналу немає: Ложь");

    // Той самий файл.
    CHECK(Journal::Enable(owner.id, Level::Info, path) && WritesTo(path), "ввімкнення: журнал відкрито");
    std::wstring upper = path.wstring();
    CharUpperW(upper.data());
    bool same = true;
    for (const std::wstring& alias : { path.wstring(), upper, (dir.path / L"x" / L".." / L"j.log").wstring(),
                                       L"\\\\?\\" + path.wstring() })
        same = same && Journal::Enable(owner.id, Level::Debug, alias) && WritesTo(path);
    CHECK(same && !fs::exists(path.wstring() + L".s2") && Count(path, "ev", "meta") == 1,
          "той самий файл, записаний інакше: файл не міняється");
    CHECK(Journal::Enabled(Level::Debug) && !Journal::Enabled(Level::Trace), "той самий файл: рівень новий");

    // Порожній шлях.
    CHECK(Journal::Enable(stranger.id, Level::Warn, L"") && WritesTo(path) && Journal::Enabled(Level::Warn)
              && !Journal::Enabled(Level::Info), "порожній шлях у ввімкненні: рівень новий, шлях той самий");

    // Інший шлях.
    WriteAll(other, kOtherAppText);
    CHECK(!Journal::Enable(owner.id, Level::Info, other) && WritesTo(path) && !Journal::Enabled(Level::Info),
          "інший шлях не відкрився: Ложь, старий журнал і рівень чинні");
    fs::remove(other);
    CHECK(Journal::Enable(owner.id, Level::Info, other) && WritesTo(other) && ProbeWrite(path) == 0,
          "інший шлях: новий файл відкрито, старий закрито");
    const auto last = Lines(path).back();
    CHECK(last["ev"] == "msg" && last["text"] == "Журнал перемкнуто на інший файл", "інший шлях: останнє в старому - msg про перемикання, без шляху");

    // Вимкнення: Disable - порожній LogPath, Level::Off - рівень off.
    Journal::Disable(stranger.id);
    Journal::Enable(stranger.id, Level::Off, other);
    CHECK(WritesTo(other), "порожній LogPath і off від об'єкта без ознаки: нічого");
    Journal::Disable(owner.id);
    CHECK(Closed(other), "порожній LogPath від об'єкта з ознакою: журнал закрито");
    CHECK(Journal::Enable(stranger.id, Level::Info, other) && WritesTo(other), "після вимкнення: журнал відкрито знову");
    Journal::Disable(owner.id);
    CHECK(WritesTo(other), "порожній LogPath удруге: ознаку вже знято, нічого");
    Journal::Enable(stranger.id, Level::Off, L"");
    CHECK(Closed(other), "off від об'єкта з ознакою: журнал закрито");

    // Помилка запису: чужий файл на місці частини.
    Journal::Params params;
    params.file.partSize = 2000;
    Journal::SetParams(params);
    CHECK(Journal::Enable(owner.id, Level::Info, path) && WritesTo(path), "помилка запису: журнал відкрито");
    WriteAll(path.wstring() + L".1", kOtherAppText);
    for (int i = 0; i < 40; ++i) Say(std::string(100, 'x'));
    CHECK(Closed(path), "помилка запису: журнал закрито");
    fs::remove(path.wstring() + L".1");
    CHECK(Journal::Enable(stranger.id, Level::Info, path) && WritesTo(path), "помилка запису: нове ввімкнення відкриває");
    Journal::SetParams({});
}

// ---- Частини під записом із кількох потоків (п. 4) ----
static void TestPartsUnderThreads() {
    static constexpr int kThreads = 4, kEvents = 400;   // близько 190 КБ: поточний файл і дві частини по 64 КБ
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    Journal::Params params;
    params.file.partSize = 64 * 1024;
    Journal::SetParams(params);
    TestObject first("First"), second("Second", "privat");
    CHECK(Journal::Enable(first.id, Level::Info, path) && WritesTo(path), "частини: журнал відкрито");

    const auto writeAll = [&] {
        std::vector<std::thread> threads;
        for (int thread = 0; thread < kThreads; ++thread)
            threads.emplace_back([thread] {
                for (int n = 0; n < kEvents; ++n)
                    Journal::Write({ Level::Info, "msg", 0, { { "thread", thread }, { "n", n }, { "text", std::string(25, 'x') } } });
            });
        for (auto& thread : threads) thread.join();
    };
    writeAll();

    const fs::path files[] = { path.wstring() + L".3", path.wstring() + L".2", path.wstring() + L".1", path };
    CHECK(!fs::exists(files[0]) && fs::exists(files[1]) && fs::exists(files[2]),
          "частини: файл змінювався двічі, жодної частини не видалено");
    std::vector<std::vector<int>> seen(kThreads, std::vector<int>(kEvents));
    bool whole = true, heads = true;
    for (const auto& file : files) {
        if (!fs::exists(file)) continue;
        const auto lines = Lines(file);
        for (const auto& line : lines) {
            whole = whole && line.is_object();
            if (line.is_object() && line.contains("n")) ++seen[line["thread"].get<int>()][line["n"].get<int>()];
        }
        heads = heads && lines.size() > 3 && lines[0].value("ev", "") == "meta"
            && lines[1].value("cls", "") == "First" && lines[1].value("state", "") == "live"
            && lines[2].value("cls", "") == "Second" && lines[2].value("state", "") == "live";
    }
    CHECK(whole, "частини: кожен рядок розбирається як JSON");
    CHECK(seen == std::vector<std::vector<int>>(kThreads, std::vector<int>(kEvents, 1)),
          "частини: кожна подія кожного потоку є рівно раз");
    CHECK(heads, "частини: кожна починається з meta і живих об'єктів");

    writeAll();
    int count = 0;
    for (const auto& entry : fs::directory_iterator(dir.path)) count += entry.path() != path;
    CHECK(count == 3 && fs::exists(files[0]) && WritesTo(path), "частини: після наступних змін їх рівно три");
    Journal::SetParams({});
}

// ---- Аварійне завершення (п. 6) ----
static int ChildKill(const wchar_t* path) {
    TestObject object;
    if (!Journal::Enable(object.id, Level::Info, path)) return 1;
    Say("before kill", object.id);
    TerminateProcess(GetCurrentProcess(), kKilled);
    return 1;
}

static void TestKilledProcess() {
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    CHECK(RunSelf(L"--kill", path) == kKilled, "процес убито одразу після події");
    CHECK(Count(path, "text", "before kill") == 1, "процес убито: подія у файлі");
    TestObject object;
    CHECK(Journal::Enable(object.id, Level::Info, path) && WritesTo(path), "наступний запуск: журнал відкрито");
    Say("next run", object.id);
    const auto lines = Lines(path);
    CHECK(Count(path, "text", "before kill") == 1 && Count(path, "part", 1) == 2 && lines.back()["text"] == "next run",
          "наступний запуск: дописує після власної meta");
}

// ---- Повільний запис (п. 8) ----
static void TestSlowWrite() {
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    std::atomic<bool> slow{ false }, inside{ false };
    Journal::Params params;
    params.limit = std::chrono::milliseconds(500);
    params.file.beforeWrite = [&] {
        if (!slow.exchange(false)) return;
        inside = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        inside = false;
    };
    Journal::SetParams(params);
    TestObject object;

    CHECK(Journal::Enable(object.id, Level::Info, path) && WritesTo(path), "повільний запис: журнал відкрито");
    slow = true;
    Say("slow alone");
    CHECK(Closed(path), "повільний запис: журнал закрито, хоч на замок ніхто не чекав");
    CHECK(Journal::Enable(object.id, Level::Info, path) && WritesTo(path), "повільний запис: нове ввімкнення відкриває");

    slow = true;
    std::thread author([] { Say("slow"); });
    for (int i = 0; i < 200 && !inside; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(inside && Journal::Enabled(Level::Info), "повільний запис: автор у записі, журнал ще ввімкнено");
    const auto start = Clock::now();
    Say("waiter");
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    const bool authorStillWrites = inside;
    const bool marked = !Journal::Enabled(Level::Error);
    author.join();
    std::printf("       інший потік чекав %lld мс\n", static_cast<long long>(waited));
    CHECK(authorStillWrites, "повільний запис: інший потік не чекав понад межу");
    CHECK(marked && Closed(path), "повільний запис: журнал позначено закритим, файл закрив автор");
    CHECK(Count(path, "text", "slow") == 1 && Count(path, "text", "waiter") == 0,
          "повільний запис: подію автора записано, подію того, хто не дочекався, пропущено");
    Journal::SetParams({});
}

// ---- Обмін: власний потік запису (#129 B3) ----

/// Події обміну одного виду за порядком у файлі.
static std::vector<nlohmann::json> Events(const fs::path& path, const std::string& ev) {
    std::vector<nlohmann::json> found;
    for (const auto& line : Lines(path)) if (line.is_object() && line.value("ev", "") == ev) found.push_back(line);
    return found;
}

static void TestExchange() {
    TempDir dir;
    const fs::path path = dir.path / L"j.log";
    std::atomic<int> delay{ 0 };
    std::atomic<bool> inside{ false };
    const std::thread::id author = std::this_thread::get_id();
    Journal::Params params;
    params.limit = std::chrono::milliseconds(10000);      // повільний запис тут журналу не закриває
    params.file.beforeWrite = [&] {
        if (std::this_thread::get_id() == author || delay == 0) return;
        inside = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        inside = false;
    };
    Journal::SetParams(params);
    TestObject object;
    CHECK(Journal::Enable(object.id, Level::Info, path) && WritesTo(path), "обмін: журнал відкрито");
    const auto number = [](int n) { return [n] { return ExchangeJournal::Json{ { "n", n } }; }; };

    {   // Кожен запис повільний, а дописування повертається, коли у файлі все.
        ExchangeJournal exchange(object.id);
        delay = 100;
        for (int n = 0; n < 5; ++n) exchange.Put("tx", number(n));
        exchange.Flush();
        const auto lines = Events(path, "tx");
        bool ordered = lines.size() == 5;
        for (int n = 0; ordered && n < 5; ++n) ordered = lines[n]["n"] == n && lines[n]["obj"] == object.id;
        CHECK(ordered, "обмін: після дописування у файлі всі події, за порядком");

        // І8: виняток приховування до автора не доходить, а втрачене пораховано.
        exchange.Put("bad", []() -> ExchangeJournal::Json { throw std::runtime_error("hiding"); });
        exchange.Put("rx", number(1));
        exchange.Flush();
        const auto next = Events(path, "rx");
        CHECK(Events(path, "bad").empty() && next.size() == 1 && next[0].value("lost", 0) == 1,
              "обмін: виняток приховування не вийшов назовні, наступна подія несе lost");
        for (int n = 5; n < 8; ++n) exchange.Put("tx", number(n));
    }
    CHECK(Events(path, "tx").size() == 8, "обмін: деструктор дописав чергу");
    delay = 0;

    {   // І7: серія невдалих connect не переходить у новий файл, пропущене у старому пораховано.
        const fs::path next = dir.path / L"next.log";
        ExchangeJournal exchange(object.id);
        const auto fail = [&](int times) {
            for (int i = 0; i < times; ++i)
                exchange.PutConnect([] { return ExchangeJournal::Json{ { "addr", "10.0.0.1" }, { "ms", 5 }, { "error", "refused" } }; });
        };
        fail(3);
        for (int i = 0; i < 200 && Events(path, "connect").empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const bool switched = Journal::Enable(object.id, Level::Info, next);
        fail(3);
        exchange.Flush();
        const auto lines = Events(next, "connect");
        CHECK(switched && Events(path, "connect").size() == 1 && lines.size() == 2
                  && lines[0].value("lost", 0) == 2 && !lines[0].contains("same")
                  && lines[1].value("same", 0) == 1 && !lines[1].contains("lost"),
              "обмін: журнал перемкнуто посеред серії - перша невдача в новому файлі є, пропущене в lost");
        Journal::Enable(object.id, Level::Info, path);
    }

    // І8: знищення під час запису, довшого за межу дописування.
    {
        ExchangeJournal exchange(object.id);
        delay = 3000;
        for (int n = 0; n < 3; ++n) exchange.Put("close", number(n));
        for (int i = 0; i < 200 && !inside; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(inside, "обмін: запис триває, об'єкт знищуємо");
    }
    const bool stillWrites = inside;
    CHECK(!stillWrites, "обмін: деструктор дочекався запису, що тривав");
    if (stillWrites) std::_Exit(1);      // потік живий, а об'єкта вже немає: далі поведінка невизначена
    delay = 0;
    const std::string before = ReadAll(path);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(Events(path, "close").size() == 1 && ReadAll(path) == before, "обмін: після знищення записів немає");
    Journal::Disable(object.id);
    Journal::SetParams({});
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring(argv[1]) == L"--probe") return ChildProbe(argv[2]);
    if (argc == 3 && std::wstring(argv[1]) == L"--open") return ChildOpen(argv[2]);
    if (argc == 3 && std::wstring(argv[1]) == L"--kill") return ChildKill(argv[2]);

    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== journal_selftest ===\n");
    // Неперехоплений виняток не розгортає стек: лишились би мережевий диск, заборона ACL і тимчасова тека.
    try {
        TestCyrillicPath();
        TestDeniedDirectory();
        TestNetworkPath();
        TestSecondProcess();
        TestOldJournalRemoved();
        TestForeignFileKept();
        TestLastObjectCloses();
        TestEnableRules();
        TestPartsUnderThreads();
        TestKilledProcess();
        TestSlowWrite();
        TestExchange();
    } catch (const std::exception& e) {
        std::printf("[FAIL] виняток у тесті: %s\n", e.what());
        ++g_failed;
    }
    std::printf("=== %s (failed: %d) ===\n", g_failed ? "FAIL" : "OK", g_failed);
    return g_failed ? 1 : 0;
}
