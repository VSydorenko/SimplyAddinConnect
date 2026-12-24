#pragma once
// Дамп пам'яті, коли тестовий набір падає сам (#123): файл <exe>.<pid>.dmp поруч з exe.
// Не ловить abort() і __fastfail: вони обходять фільтр винятків.
#include <winsock2.h>   // раніше за windows.h: інакше той притягне старий winsock.h
#include <windows.h>
#include <dbghelp.h>
#include <cstdio>
#include <string>
#include <thread>

namespace crash_dump {

/// Усе, що треба в мить падіння, готове заздалегідь: купа й стек потоку, що впав, можуть бути непридатні.
struct State {
    std::wstring        path;
    std::string         shown;                     ///< той самий шлях для stderr, UTF-8
    HANDLE              crashed = nullptr;
    HANDLE              written = nullptr;
    volatile LONG       taken = 0;                 ///< дамп пише лише перший потік, що впав
    EXCEPTION_POINTERS* exception = nullptr;
    DWORD               crashedThread = 0;
    DWORD               writerThread = 0;
};
/// Навмисно не звільняється: впасти можна й під час завершення процесу.
inline State& Global() { static State& state = *new State; return state; }

inline void WriteWhenCrashed() {
    State& s = Global();
    s.writerThread = GetCurrentThreadId();
    SetEvent(s.written);   // потік живий: Install чекає саме цього
    WaitForSingleObject(s.crashed, INFINITE);
    const HANDLE file = CreateFileW(s.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    BOOL ok = FALSE;
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION info{ s.crashedThread, s.exception, FALSE };
        ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
                               static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory
                                                          | MiniDumpWithDataSegs),
                               &info, nullptr, nullptr);
    }
    const DWORD error = ok ? 0 : GetLastError();
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    std::fprintf(stderr, "\n[CRASH] код винятку 0x%08lX, потік %lu, дамп %s: %s\n",
                 s.exception->ExceptionRecord->ExceptionCode, s.crashedThread, ok ? "записано" : "НЕ записано", s.shown.c_str());
    if (!ok) std::fprintf(stderr, "[CRASH] помилка запису дампа 0x%08lX\n", error);
    std::fflush(stderr);
    SetEvent(s.written);
}

/// Може йти на рештках переповненого стека: лише передати вказівник і чекати.
inline LONG WINAPI OnException(EXCEPTION_POINTERS* exception) {
    State& s = Global();
    if (GetCurrentThreadId() != s.writerThread) {   // падіння самого запису чекало б само на себе
        if (InterlockedExchange(&s.taken, 1) == 0) {
            s.exception = exception;
            s.crashedThread = GetCurrentThreadId();
            SetEvent(s.crashed);
        }
        WaitForSingleObject(s.written, 60000);   // не вічно: запис міг застрягти на замку зупиненого потоку
    }
    return EXCEPTION_CONTINUE_SEARCH;   // далі - як без фільтра: код винятку процесу й подія Windows
}

/// Кликати першим рядком main().
inline void Install() {
    State& s = Global();
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    s.path = std::wstring(exe) + L"." + std::to_wstring(GetCurrentProcessId()) + L".dmp";
    char shown[MAX_PATH * 3] = {};
    WideCharToMultiByte(CP_UTF8, 0, s.path.c_str(), -1, shown, sizeof(shown) - 1, nullptr, nullptr);
    s.shown = shown;
    s.crashed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s.written = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread(WriteWhenCrashed).detach();   // живе до кінця процесу
    WaitForSingleObject(s.written, INFINITE);
    ResetEvent(s.written);
    ULONG reserve = 64 * 1024;                // щоб після переповнення головного стека фільтр мав де виконатись
    SetThreadStackGuarantee(&reserve);
    SetUnhandledExceptionFilter(OnException);
}

#pragma warning(push)
#pragma warning(disable : 4717)   // рекурсія без виходу - саме вона й потрібна
#pragma optimize("", off)
inline int Overflow(int depth) {
    volatile char frame[1024] = {};
    frame[0] = static_cast<char>(depth);
    return Overflow(depth + 1) + frame[0];
}
#pragma optimize("", on)
#pragma warning(pop)

/// Навмисне падіння: доказ, що файл з'являється.
inline int CrashOnPurpose(bool overflow) {
    if (overflow) return Overflow(0);
    volatile int* nowhere = nullptr;
    *nowhere = 1;
    return 0;
}

} // namespace crash_dump
