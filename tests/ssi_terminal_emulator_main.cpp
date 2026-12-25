// Консольний емулятор термінала SSI JSON (порт за замовчуванням 3000): ті самі сценарії, що в
// тестах, командами stdin, тривалості - як на живому терміналі. pch НЕ підключаємо.
//   ssi_terminal_emulator.exe [порт] [--terminal <id>] [--invoice <перший чек>] [--rrn <перший RRN>]
#include "support/ConsoleLine.h"
#include "support/SsiTerminalEmulator.h"
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using Outcome = SsiTerminalEmulator::Outcome;

namespace {

std::mutex g_print;

void Print(const std::string& line) {
    static const auto started = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    std::lock_guard<std::mutex> lock(g_print);
    // Чек із логотипом великий: у консолі досить початку.
    const bool cut = line.size() > 600;
    size_t end = cut ? 600 : line.size();
    while (cut && end > 0 && (line[end] & 0xC0) == 0x80) --end;   // не різати символ UTF-8
    std::printf("%8lld %s%s\n", static_cast<long long>(ms.count()), line.substr(0, end).c_str(), cut ? " ..." : "");
    std::fflush(stdout);
}

struct Preset {
    const char* name;
    Outcome outcome;
    int cardMs;
    int bankMs;
    const char* text;
};

// Тривалості польового запису: картка ~10 с (тайм-аут 30 с), банк ~1.6 с (без зв'язку 30 с).
const Preset kPresets[] = {
    { "approve", Outcome::Approve, 12000, 1600, "картка прикладена, банк схвалив" },
    { "cardtimeout", Outcome::CardTimeout, 30000, 1600, "картку не прикладено, E21" },
    { "cancel", Outcome::CancelOnTerminal, 12000, 1600, "скасування кнопкою на терміналі, E12" },
    { "nobank", Outcome::NoBank, 8000, 30000, "немає зв'язку з банком, E10" },
    { "decline", Outcome::Decline, 12000, 1600, "відмова банку (unverified)" },
    { "partial", Outcome::Partial, 12000, 1600, "часткове схвалення (unverified)" },
    { "errorapproved", Outcome::ErrorButApproved, 12000, 1600, "error:true з APPROVED_ONLINE" },
    { "nonzero", Outcome::ApprovedNonZeroCode, 12000, 1600, "APPROVED_ONLINE з responseCode 10" },
    { "wrongrrn", Outcome::WrongRrn, 12000, 1600, "Void з чужим RRN" },
    { "stay", Outcome::StayInBank, 12000, 1600, "термінал лишається в S04 до reset" },
};

const char* const kUsage =
    "ssi_terminal_emulator [порт] [--terminal <id>] [--invoice <перший чек>] [--rrn <перший RRN>]\n"
    "  порт        за замовчуванням 3000\n"
    "  --terminal  номер термінала: 1-16 латинських літер і цифр; мерчанти з другого - <id>-2, <id>-3...\n"
    "  --invoice   номер чека першої операції, 1-999999 (за замовчуванням 102)\n"
    "  --rrn       RRN першої операції, 1-999999999999 (за замовчуванням 900000000001)\n";

void Help() {
    std::printf("Команди (результат наступних операцій - одне слово):\n");
    for (const Preset& p : kPresets) std::printf("  %-14s %s\n", p.name, p.text);
    std::printf("  step <карткаМс> <банкМс>   тривалість S02 і S04\n"
                "  merchants <id> [id...]     перелік мерчантів\n"
                "  card 1|2                   якою карткою платять\n"
                "  reject <method> <код>      одна відмова при прийнятті (E04, E06, E07, E21, E22)\n"
                "  dropafter <method> [before] раз: закрити з'єднання, команду виконати\n"
                "  lose <method>              раз: закрити з'єднання, команду не виконати\n"
                "  silence <method>           раз: не відповісти\n"
                "  dropat <Sxx>               раз: закрити з'єднання на стані\n"
                "  startdelay <мс>            прийняту операцію почати із затримкою (0 - ні)\n"
                "  mute <method> [off]        не відповідати на method, доки не скасовано\n"
                "  error <method> [код]       щоразу відповідати кодом; без коду - скасувати\n"
                "  offline | online           недосяжність термінала\n"
                "  idle <мс>                  закривати простій (0 - ні)\n"
                "  foreign | echo | reset     чужа операція | запис Echo | порожній термінал\n"
                "  status | help | quit\n"
                "Параметри запуску (reset їх не скидає; чек - знову із заданого, RRN триває):\n");
    std::printf("%s", kUsage);
    std::fflush(stdout);
}

// 1..max цифрами без знака; 0 - непридатне.
long long Number(const std::string& text, size_t width) {
    if (text.empty() || text.size() > width || text.find_first_not_of("0123456789") != std::string::npos) return 0;
    return std::atoll(text.c_str());
}

bool TerminalId(const std::string& text) {
    return !text.empty() && text.size() <= 16
           && text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") == std::string::npos;
}

// Порт - перший аргумент без "--"; далі лише пари "--ім'я значення". Порожній рядок - усе прийнято.
std::string Arguments(int argc, char** argv, int& port, SsiTerminalEmulator& terminal) {
    int i = 1;
    if (argc > 1 && std::string(argv[1]).rfind("--", 0) != 0) port = std::atoi(argv[i++]);
    for (; i < argc; i += 2) {
        const std::string name = argv[i];
        if (name != "--terminal" && name != "--invoice" && name != "--rrn") return "Невідомий параметр: " + name;
        if (i + 1 >= argc) return "Немає значення параметра " + name;
        const std::string value = argv[i + 1];
        if (name == "--terminal" && TerminalId(value)) terminal.SetTerminalId(value);
        else if (name == "--invoice" && Number(value, 6) > 0) terminal.SetFirstInvoice(static_cast<int>(Number(value, 6)));
        else if (name == "--rrn" && Number(value, 12) > 0) terminal.SetFirstRrn(Number(value, 12));
        else return "Непридатне значення " + name + ": " + value;
    }
    return "";
}

} // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    int port = 3000;
    SsiTerminalEmulator terminal;
    const std::string bad = Arguments(argc, argv, port, terminal);
    if (!bad.empty()) {
        std::printf("%s\n%s", bad.c_str(), kUsage);
        return 2;
    }
    terminal.SetLog(Print);
    terminal.SetStepMs(kPresets[0].cardMs, kPresets[0].bankMs);
    terminal.SetIdleCloseMs(45000);      // живий термінал закриває простій між 30 і 60 с
    if (!terminal.Start(port)) {
        std::printf("Не вдалося відкрити порт %d\n", port);
        return 1;
    }
    std::printf("Емулятор SSI JSON слухає 127.0.0.1:%d\n", terminal.Port());
    Help();

    std::string line;
    while (ReadConsoleLine(std::cin, line)) {
        std::istringstream in(line);
        std::string command, a, b;
        in >> command >> a >> b;
        if (command.empty()) continue;

        bool known = true;
        const Preset* preset = nullptr;
        for (const Preset& p : kPresets)
            if (command == p.name) preset = &p;

        if (preset) {
            terminal.SetOutcome(preset->outcome);
            terminal.SetStepMs(preset->cardMs, preset->bankMs);
        }
        else if (command == "quit") break;
        else if (command == "help") Help();
        else if (command == "status") std::printf("status %s, з'єднань %d\n", terminal.Status().c_str(), terminal.Connections());
        else if (command == "step" && !b.empty()) terminal.SetStepMs(std::atoi(a.c_str()), std::atoi(b.c_str()));
        else if (command == "card" && (a == "1" || a == "2")) terminal.SetCard(std::atoi(a.c_str()));
        else if (command == "merchants" && !a.empty()) {
            std::vector<std::string> ids{ a };
            if (!b.empty()) ids.push_back(b);
            for (std::string id; in >> id;) ids.push_back(id);
            terminal.SetMerchants(ids);
        }
        else if (command == "reject" && !b.empty()) terminal.RejectNext(a, b);
        else if (command == "dropafter" && !a.empty()) terminal.DropAfter(a, b == "before");
        else if (command == "lose" && !a.empty()) terminal.LoseNext(a);
        else if (command == "silence" && !a.empty()) terminal.SilenceNext(a);
        else if (command == "dropat" && !a.empty()) terminal.DropWhenStatus(a);
        else if (command == "startdelay" && !a.empty()) terminal.SetStartDelayMs(std::atoi(a.c_str()));
        else if (command == "mute" && !a.empty()) terminal.SetSilent(a, b != "off");
        else if (command == "error" && !a.empty()) terminal.SetError(a, b);
        else if (command == "offline") terminal.SetOnline(false);
        else if (command == "online") terminal.SetOnline(true);
        else if (command == "idle" && !a.empty()) terminal.SetIdleCloseMs(std::atoi(a.c_str()));
        else if (command == "foreign") terminal.ForeignOperation();
        else if (command == "echo") terminal.EchoLastResult();
        else if (command == "reset") terminal.Reset();
        else known = false;
        Print((known ? "> " : "? невідома команда: ") + line);
    }
    return 0;
}
