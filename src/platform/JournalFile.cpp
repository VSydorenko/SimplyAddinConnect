#include "../core/pch.h"
#include "JournalFile.h"

#include <filesystem>
#include <iterator>
#include <regex>
#include <nlohmann/json.hpp>

// Помилок звідси не логуємо (REPORT_*, ServiceTools): це була б рекурсія під замком журналу.

namespace {

constexpr int kPlaces = 8;           // <шлях>, .s2 ... .s8
constexpr int kParts = 3;            // .1 ... .3
constexpr int kOldParts = 5;         // стільки частин тримав spdlog
constexpr DWORD kHeadSize = 4096;    // досить для meta і для початку старого рядка
constexpr uint64_t kShiftRetryMs = 1000;

// Імена, під якими компонента писала старий текстовий журнал: класи, похідні від AddInNative (RTTI, без простору
// імен), зокрема видалені, і General. Перелік закритий: старого формату більше ніхто не пише. Зібрано з історії:
//   git log --all -p -G"AddInNative|FacadeBase|BpoBase|Bpo[34]000" -- "src/*.h"
//   git log --all -p -G"REGISTER_COMPONENT|::names" -- src
constexpr const char* kOldNames[] = {
    "General",
    "TestComponent", "AddinUAPKIConnect", "AddinECRPrivatJSON", "AddinLabelPrinter", "SimplyPRRODriverInfo",
    "AddinProbeBPO", "AddinEcrBpoBase", "AddinEcrBpo3004", "AddinEcrBpo4000",
    "BpoFacadeBase", "AcquiringFacadeBase", "AcquiringBpo3004", "AcquiringBpo4000",
    "EcrPrivatBpo3004", "EcrPrivatBpo4000", "EcrSsiBpo3004", "EcrSsiBpo4000",
};

bool IsOwnLine(const std::string& line) {
    using nlohmann::json;
    const json meta = json::parse(line, nullptr, false);
    return meta.is_object() && meta.value("ev", json()) == "meta" && meta.value("tool", json()) == "component";
}

bool IsOldLine(const std::string& line) {
    // Шаблон spdlog "[%Y-%m-%d %H:%M:%S.%e] [%n] [%l] %v"; типовий, тому без імені він нічого не доводить.
    static const std::regex pattern(
        R"(^\[\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}\] \[([A-Za-z0-9]+)\] \[[a-z]+\] )");
    std::smatch match;
    const std::string head = line.substr(0, 128);
    return std::regex_search(head, match, pattern)
        && std::find(std::begin(kOldNames), std::end(kOldNames), match[1].str()) != std::end(kOldNames);
}

/// Повний шлях на локальному диску або порожньо. Мережі не торкається.
std::wstring LocalPath(std::wstring path) {
    if (path.compare(0, 4, L"\\\\?\\") == 0 && path.size() > 5 && path[5] == L':') path.erase(0, 4);
    std::wstring full(GetFullPathNameW(path.c_str(), 0, nullptr, nullptr), L'\0');
    full.resize(GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr));
    if (full.size() < 4 || full[1] != L':') return {};   // \\сервер, \\?\UNC\, \\.\пристрій
    if (GetDriveTypeW(full.substr(0, 3).c_str()) == DRIVE_REMOTE) return {};
    return full;
}

/// Справжній шлях відкритого файла, "\\?\X:\..." або "\\?\UNC\..."; невідомий - порожньо.
std::wstring RealPath(HANDLE file) {
    std::wstring path(GetFinalPathNameByHandleW(file, nullptr, 0, VOLUME_NAME_DOS), L'\0');
    path.resize(GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), VOLUME_NAME_DOS));
    return path;
}

bool Seek(HANDLE file, uint64_t position) {
    LARGE_INTEGER target;
    target.QuadPart = static_cast<LONGLONG>(position);
    return SetFilePointerEx(file, target, nullptr, FILE_BEGIN) != 0;
}

} // namespace

void JournalFile::HandleCloser::operator()(void* handle) const { CloseHandle(handle); }

JournalFile::JournalFile(FirstLines firstLines, JournalFileParams params)
    : firstLines_(std::move(firstLines)), params_(std::move(params)) {}

bool JournalFile::Open(const std::wstring& path) {
    Close();
    return Guarded([&] {
        base_ = LocalPath(path);
        if (base_.empty()) {
            reason_ = "потрібен шлях на локальному диску: " + std::filesystem::path(path).u8string();
            return false;
        }
        std::error_code ignored;   // не створилась - причину назве відкриття файла
        std::filesystem::create_directories(std::filesystem::path(base_).parent_path(), ignored);
        part_ = 0;
        nextShift_ = 0;
        return TakePlace() && WriteFirstLines();
    });
}

bool JournalFile::Write(const std::string& line) {
    return Guarded([&] {
        if (!file_) {
            reason_ = "журнал закрито";
            return false;
        }
        const bool fits = size_ + line.size() + 1 <= params_.partSize;
        // Файл лише з перших рядків не зсуваємо: новий був би такий самий.
        if (!fits && size_ > firstLinesEnd_ && !NextPart()) return false;
        return Append(line);
    });
}

void JournalFile::Close() {
    file_.reset();
    place_.clear();
}

bool JournalFile::Guarded(const std::function<bool()>& action) {
    try {
        if (action()) return true;
    } catch (const std::exception& e) {
        try { reason_ = e.what(); } catch (...) {}
    } catch (...) {
    }
    Close();
    return false;
}

bool JournalFile::Fail(const std::string& what, uint32_t error) {
    reason_ = what + ": " + std::filesystem::path(place_).u8string() + ", код " + std::to_string(error);
    return false;
}

JournalFile::Handle JournalFile::OpenFile(const std::wstring& path, uint32_t access, uint32_t share,
                                          uint32_t disposition) {
    const HANDLE file = CreateFileW(path.c_str(), access, share, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    return Handle(file == INVALID_HANDLE_VALUE ? nullptr : file);
}

/// Один записувач: спільного запису немає. Доступу DELETE не просимо: з ним файл не відкрили б звичайні читачі.
JournalFile::Handle JournalFile::OpenForWrite(const std::wstring& path, uint32_t disposition) {
    return OpenFile(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, disposition);
}

/// Чий файл - за першим рядком. Порожній - свій; не прочитали - чужий.
JournalFile::Kind JournalFile::KindOf(void* file) {
    std::string line(kHeadSize, '\0');
    DWORD read = 0;
    if (!Seek(file, 0) || !ReadFile(file, line.data(), kHeadSize, &read, nullptr)) return Kind::Foreign;
    line.resize(read);
    line.resize((std::min)(line.size(), line.find('\n')));
    if (read == 0 || IsOwnLine(line)) return Kind::Own;
    return IsOldLine(line) ? Kind::Old : Kind::Foreign;
}

JournalFile::Kind JournalFile::KindOf(const std::wstring& path) {
    const Handle file = OpenFile(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 OPEN_EXISTING);
    if (file) return KindOf(file.get());
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND) return Kind::Missing;
    return error == ERROR_SHARING_VIOLATION ? Kind::Busy : Kind::Foreign;
}

/// Видаляє через той самий дескриптор, яким перевірено перший рядок.
bool JournalFile::DeleteOurs(const std::wstring& path, bool oldOnly) {
    const Handle file = OpenFile(path, GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, OPEN_EXISTING);
    if (!file) return false;
    const Kind kind = KindOf(file.get());
    if (kind != Kind::Old && (oldOnly || kind != Kind::Own)) return false;
    FILE_DISPOSITION_INFO disposition{ TRUE };
    return SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition, sizeof(disposition)) != 0;
}

bool JournalFile::TakePlace() {
    for (int number = 1; number <= kPlaces; ++number) {
        place_ = number == 1 ? base_ : base_ + L".s" + std::to_wstring(number);
        const Place place = TryPlace();
        if (place == Place::Refused) return false;
        if (place == Place::Taken) {
            DeleteOldParts();
            return true;
        }
    }
    place_ = base_;
    return Fail("усі місця зайняті", ERROR_SHARING_VIOLATION);
}

JournalFile::Place JournalFile::TryPlace() {
    file_ = OpenForWrite(place_, OPEN_ALWAYS);
    const DWORD error = GetLastError();
    if (!file_) {
        if (error == ERROR_SHARING_VIOLATION) return Place::Next;
        Fail("файл не відкрито", error);
        return Place::Refused;
    }
    const bool created = error != ERROR_ALREADY_EXISTS;

    Place result = Place::Refused;
    realPath_ = RealPath(file_.get());
    LARGE_INTEGER size{};
    if (GetFileType(file_.get()) != FILE_TYPE_DISK || !GetFileSizeEx(file_.get(), &size)) {
        Fail("це не файл на диску", GetLastError());
    } else if (realPath_.size() < 6 || realPath_[5] != L':') {
        Fail("файл не на локальному диску", 0);
    } else {
        const Kind kind = KindOf(file_.get());
        bool foreign = kind == Kind::Foreign;
        for (int number = 1; number <= kParts; ++number) foreign = foreign || KindOf(Part(number)) == Kind::Foreign;
        if (foreign) {
            Fail("на місці журналу чужий файл", 0);
            if (place_ != base_) result = Place::Next;
        } else if (kind == Kind::Old && !Truncate(0)) {
            Fail("старий журнал не очищено", GetLastError());
        } else {
            size_ = kind == Kind::Old ? 0 : static_cast<uint64_t>(size.QuadPart);
            return Place::Taken;
        }
    }
    file_.reset();
    if (created) DeleteFileW(place_.c_str());
    return result;
}

/// Частини старого текстового журналу: spdlog ставив номер перед розширенням. Зайнята лишається до наступного відкриття.
void JournalFile::DeleteOldParts() const {
    const std::filesystem::path base(base_);
    const std::wstring stem = (base.parent_path() / base.stem()).wstring();
    for (int number = 1; number <= kOldParts; ++number)
        DeleteOurs(stem + L"." + std::to_wstring(number) + base.extension().wstring(), true);
}

/// Починає нову частину. Зсув не вдався - true, запис триває в поточний файл; false - файла немає.
bool JournalFile::NextPart() {
    const uint64_t now = GetTickCount64();
    if (now < nextShift_) return true;
    if (!Shift()) {
        nextShift_ = now + kShiftRetryMs;
        return true;
    }
    file_ = OpenForWrite(place_, CREATE_NEW);   // старий дескриптор закривається після створення нового файла
    if (file_) {
        size_ = 0;
        realPath_ = RealPath(file_.get());
    } else if (!TakePlace()) {
        return false;
    }
    return WriteFirstLines();
}

/// Звільняє ім'я поточного файла, не закриваючи його. Чужу частину не чіпає: тоді зсуву немає.
bool JournalFile::Shift() const {
    // Файл перейменувала чи видалила стороння програма: під його ім'ям нічого або вже чуже.
    if (RealPath(file_.get()) != realPath_) return true;

    int vacant = 1;
    for (; vacant <= kParts; ++vacant) {
        const Kind kind = KindOf(Part(vacant));
        if (kind == Kind::Missing) break;
        if (kind == Kind::Foreign) return false;
    }
    if (vacant > kParts) {
        vacant = kParts;
        if (!DeleteOurs(Part(vacant), false)) return false;
    }
    for (; vacant > 1; --vacant)
        if (!MoveFileExW(Part(vacant - 1).c_str(), Part(vacant).c_str(), 0)) return false;
    return MoveFileExW(place_.c_str(), Part(1).c_str(), 0) != 0;
}

bool JournalFile::WriteFirstLines() {
    const uint64_t start = size_;
    char last = '\n';
    DWORD read = 0;
    if (start > 0 && (!Seek(file_.get(), start - 1) || !ReadFile(file_.get(), &last, 1, &read, nullptr)))
        return Fail("файл не прочитано", GetLastError());

    std::vector<std::string> lines = firstLines_(++part_);
    if (last != '\n') lines.front().insert(0, "\n");   // обірваний останній рядок попереднього запуску
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!Append(lines[i])) return false;
        // Обірвана meta робила б власний файл чужим назавжди.
        if (i == 0 && start == 0) FlushFileBuffers(file_.get());
    }
    firstLinesEnd_ = start == 0 ? size_ : 0;
    return true;
}

/// Рядок записано повністю або не записано зовсім: новий файл без повної meta лишається порожнім.
bool JournalFile::Append(const std::string& line) {
    if (params_.beforeWrite) params_.beforeWrite();
    const std::string data = line + '\n';
    DWORD written = 0;
    const bool ok = Seek(file_.get(), size_)
        && WriteFile(file_.get(), data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    if (ok && written == data.size()) {
        size_ += written;
        return true;
    }
    const DWORD error = ok ? ERROR_DISK_FULL : GetLastError();
    Truncate(size_);
    return Fail("запис не вдався", error);
}

bool JournalFile::Truncate(uint64_t size) { return Seek(file_.get(), size) && SetEndOfFile(file_.get()); }
