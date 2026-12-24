// journal_selftest — L0.11-харнес журналу компоненти без 1С і без UAPKI.
// Другий процес — цей самий exe: --open <шлях> | --probe <шлях>.
// УВАГА: pch.h тут НЕ підключається (правило tests/).
#include "../src/platform/JournalFile.h"
#include <windows.h>
#include <aclapi.h>
#include <winnetwk.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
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
    CHECK(Contains(file.Reason(), "j.log, код 5"), "тека без прав: причина - код 5 на заданому шляху, а не на .sN");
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

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring(argv[1]) == L"--probe") return ChildProbe(argv[2]);
    if (argc == 3 && std::wstring(argv[1]) == L"--open") return ChildOpen(argv[2]);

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
    } catch (const std::exception& e) {
        std::printf("[FAIL] виняток у тесті: %s\n", e.what());
        ++g_failed;
    }
    std::printf("=== %s (failed: %d) ===\n", g_failed ? "FAIL" : "OK", g_failed);
    return g_failed ? 1 : 0;
}
