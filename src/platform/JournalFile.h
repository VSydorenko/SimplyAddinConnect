#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/// Параметри модуля; не типові значення - лише для тестів.
struct JournalFileParams {
    uint64_t partSize = 5 * 1024 * 1024;   ///< межа поточного файла й кожної частини, байтів
    std::function<void()> beforeWrite;     ///< кличеться перед кожним записом у файл
};

/// Повний шлях на локальному диску або порожньо. Мережі не торкається.
std::wstring JournalLocalPath(std::wstring path);

struct JournalHandleCloser { void operator()(void* handle) const; };

/// Файл журналу на диску: вибір місця (<шлях>, .s2 ... .s8), частини (.1 ... .3), розпізнавання свого, старого й
/// чужого файла. Про події, об'єкти й рівні не знає. Замків немає: кличеться під замком Journal.
/// Винятків назовні немає. Open чи Write повернули false - файл закрито, причина в Reason().
class JournalFile {
public:
    /// Перші рядки нового відкриття (part = 1) чи частини (2, 3, ...), без переводів рядка; перший з них - meta.
    /// Кличеться зсередини Open і Write, коли файл уже відкрито; самого JournalFile звідти не кликати.
    using FirstLines = std::function<std::vector<std::string>(int part)>;

    explicit JournalFile(FirstLines firstLines, JournalFileParams params = {});

    bool Open(const std::wstring& path);
    /// Дописує рядок одним записом; не вміщується - спершу починає нову частину.
    bool Write(const std::string& line);
    void Close();

    bool IsOpen() const { return file_ != nullptr; }
    const std::wstring& Path() const { return place_; }    ///< справжній файл, зокрема .sN; закрито - порожньо
    const std::string& Reason() const { return reason_; }  ///< UTF-8; шляху й тексту винятку не містить

private:
    enum class Place { Taken, Next, Refused };
    enum class Shifted { Done, Later, Foreign };

    bool Guarded(const std::function<bool()>& action);
    bool Fail(const std::string& what, uint32_t error);
    std::string HiddenPlace() const;
    std::wstring Part(int number) const { return place_ + L"." + std::to_wstring(number); }
    bool TakePlace();
    Place TryPlace();
    void DeleteOldParts() const;
    bool NextPart();
    Shifted Shift() const;
    bool WriteFirstLines();
    bool Append(const std::string& line);
    bool Truncate(uint64_t size);

    const FirstLines firstLines_;
    const JournalFileParams params_;
    std::unique_ptr<void, JournalHandleCloser> file_;
    std::wstring base_;          // заданий шлях, повний
    std::wstring place_;         // <шлях> або <шлях>.sN
    std::wstring realPath_;      // справжній шлях відкритого файла
    std::string reason_;
    uint64_t size_ = 0;
    uint64_t nextShift_ = 0; // GetTickCount64, раніше якого зсув не повторюємо
    int part_ = 0;
};
