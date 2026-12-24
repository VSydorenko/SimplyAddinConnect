// core_selftest — L1-харнес ядра AddInNative без 1С і без UAPKI.
// Лінкує OBJECT-бібліотеки ядра напряму; емулює платформу моками.
// УВАГА: pch.h тут НЕ підключається (правило tests/).
#include "../src/core/AddInNative.h"
#include "../src/helpers/ServiceTools.h"
#include "../src/platform/HidingRules.h"
#include "../src/platform/ResultEnvelope.h"
#include <windows.h>
#include <nlohmann/json.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

static int g_failed = 0;
#define CHECK(cond, name) do { \
    if (cond) { std::printf("[PASS] %s\n", name); } \
    else { std::printf("[FAIL] %s\n", name); ++g_failed; } \
} while (0)

// ---- Мок платформи 1С ----
struct MockConnect : public IAddInDefBase {
    std::vector<std::u16string> errors;      // тексти AddError
    std::vector<std::u16string> events;      // "source|message|data" з ExternalEvent
    bool ADDIN_API AddError(unsigned short, const WCHAR_T*,
                            const WCHAR_T* descr, long) override {
        errors.push_back(reinterpret_cast<const char16_t*>(descr));
        return true;
    }
    bool ADDIN_API Read(WCHAR_T*, tVariant*, long*, WCHAR_T**) override { return false; }
    bool ADDIN_API Write(WCHAR_T*, tVariant*) override { return false; }
    bool ADDIN_API RegisterProfileAs(WCHAR_T*) override { return true; }
    bool ADDIN_API SetEventBufferDepth(long) override { return true; }
    long ADDIN_API GetEventBufferDepth() override { return 100; }
    bool ADDIN_API ExternalEvent(WCHAR_T* src, WCHAR_T* msg, WCHAR_T* data) override {
        std::u16string s = reinterpret_cast<char16_t*>(src);
        s += u"|"; s += reinterpret_cast<char16_t*>(msg);
        s += u"|"; s += reinterpret_cast<char16_t*>(data);
        events.push_back(s);
        return true;
    }
    void ADDIN_API CleanEventBuffer() override {}
    bool ADDIN_API SetStatusLine(WCHAR_T*) override { return true; }
    void ADDIN_API ResetStatusLine() override {}
};

struct MockMemory : public IMemoryManager {
    bool ADDIN_API AllocMemory(void** p, unsigned long n) override {
        *p = std::malloc(n); return *p != nullptr;
    }
    void ADDIN_API FreeMemory(void** p) override {
        std::free(*p); *p = nullptr;
    }
};

// ---- Смоук: реєстрація компоненти, життєвий цикл, властивість Version ----
static void TestSmokeLifecycle() {
    // Пробна компонента реєструється прямо в тесті через публічний AddComponent
    struct CoreProbe : public AddInNative {};
    AddInNative::AddComponent(u"CoreProbe", []() -> AddInNative* { return new CoreProbe; });

    AddInNative* comp = AddInNative::CreateObject(u"CoreProbe");
    CHECK(comp != nullptr, "CreateObject(CoreProbe)");
    if (!comp) return;

    MockConnect connect; MockMemory memory;
    CHECK(comp->Init(&connect), "Init");
    CHECK(comp->setMemManager(&memory), "setMemManager");

    long propNum = comp->FindProp((WCHAR_T*)u"Version");
    CHECK(propNum >= 0, "FindProp(Version)");

    tVariant val{}; tVarInit(&val);
    CHECK(comp->GetPropVal(propNum, &val), "GetPropVal(Version)");
    CHECK(val.vt == VTYPE_PWSTR && val.wstrLen > 0, "Version is non-empty string");

    comp->Done();
    delete comp;
}

// ---- Реєстр компонент + макрос REGISTER_COMPONENT ----
// MacroProbe реєструється макросом на файловому рівні (компайл-гейт макросу).
struct MacroProbe : public AddInNative { static std::vector<std::u16string> names; };
REGISTER_COMPONENT(u"MacroProbe", MacroProbe)

static void TestComponentRegistry() {
    std::u16string names = AddInNative::getComponentNames();
    // core_selftest лінкує лише base+helpers, тому в реєстрі — проби (CoreProbe/RetProbe),
    // а не ECR/Test. Перевіряємо наявність зареєстрованої проби.
    CHECK(names.find(u"CoreProbe") != std::u16string::npos,
          "registry contains CoreProbe");
}

static void TestRegisterComponentMacro() {
    AddInNative* comp = AddInNative::CreateObject(u"MacroProbe");
    CHECK(comp != nullptr, "REGISTER_COMPONENT works");
    delete comp;   // живий об'єкт не дав би журналу закрити файл в останньому об'єкті інших тестів
}

// Експорти оголошені в ComponentBase.h (extern "C"); для прямого виклику з тесту:
extern "C" long GetClassObject(const WCHAR_T* wsName, IComponentBase** pInterface);
extern "C" long DestroyObject(IComponentBase** pInterface);

// ---- Boot-фікси: контракт 1/0 у GetClassObject і лінива локаль upper() ----
static void TestBootFixes() {
    // 1) GetClassObject не залежить від молодших біт адреси: контракт — 1/0
    IComponentBase* iface = nullptr;
    long rc = GetClassObject((const WCHAR_T*)u"CoreProbe", &iface);
    CHECK(rc == 1 && iface != nullptr, "GetClassObject returns 1 on success");
    long rc2 = GetClassObject((const WCHAR_T*)u"CoreProbe", &iface); // *pInterface != null
    CHECK(rc2 == 0, "GetClassObject refuses non-null pInterface");
    CHECK(DestroyObject(&iface) == 0 && iface == nullptr, "DestroyObject");

    IComponentBase* none = nullptr;
    CHECK(GetClassObject((const WCHAR_T*)u"NoSuchComponent", &none) == 0,
          "GetClassObject returns 0 for unknown name");

    // 2) upper() не падає навіть якщо ru_RU.UTF-8 недоступна (fallback), ASCII працює
    std::u16string s = u"abcXYZ123";
    CHECK(AddInNative::upper(s) == u"ABCXYZ123", "upper() ASCII");
}

// ---- Конвенція повернення значень: Ret() ----
static void TestRetConvention() {
    struct RetProbe : public AddInNative {
        RetProbe() {
            AddFunction(u"EchoBool",   u"ЭхоБул",    Ret([](VH v) { return (bool)v; }));
            AddFunction(u"EchoString", u"ЭхоСтрока", Ret([]() { return std::string("hello"); }));
            AddFunction(u"EchoInt",    u"ЭхоЧисло",  Ret([]() { return 42; }));
        }
    };
    AddInNative::AddComponent(u"RetProbe", []() -> AddInNative* { return new RetProbe; });
    AddInNative* comp = AddInNative::CreateObject(u"RetProbe");
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);

    // EchoString: без аргументів, повертає "hello"
    long m = comp->FindMethod((WCHAR_T*)u"EchoString");
    CHECK(m >= 0, "FindMethod(EchoString)");
    tVariant ret{}; std::memset(&ret, 0, sizeof(ret)); ret.vt = VTYPE_EMPTY;
    CHECK(comp->CallAsFunc(m, &ret, nullptr, 0), "CallAsFunc(EchoString)");
    CHECK(ret.vt == VTYPE_PWSTR && ret.wstrLen == 5, "EchoString returned 'hello'");

    // EchoBool(true)
    long mb = comp->FindMethod((WCHAR_T*)u"EchoBool");
    tVariant arg{}; std::memset(&arg, 0, sizeof(arg));
    arg.vt = VTYPE_BOOL; arg.bVal = true;
    tVariant rb{}; std::memset(&rb, 0, sizeof(rb)); rb.vt = VTYPE_EMPTY;
    CHECK(comp->CallAsFunc(mb, &rb, &arg, 1), "CallAsFunc(EchoBool)");
    CHECK(rb.vt == VTYPE_BOOL && rb.bVal == true, "EchoBool returned true");

    // EchoInt → int64
    long mi = comp->FindMethod((WCHAR_T*)u"EchoInt");
    tVariant ri{}; std::memset(&ri, 0, sizeof(ri)); ri.vt = VTYPE_EMPTY;
    CHECK(comp->CallAsFunc(mi, &ri, nullptr, 0), "CallAsFunc(EchoInt)");
    CHECK((ri.vt == VTYPE_I8 || ri.vt == VTYPE_I4) , "EchoInt returned integer");

    comp->Done(); delete comp;
}

// ---- Ret() через CallAsProc: функція, викликана як процедура (результат
// відкидається). CallAsProc відʼєднує result.pvar; до фіксу operator= кидав тут
// bad_variant_access, і CallAsProc повертав false попри виконану дію. ----
static bool g_procSideEffect = false;
static void TestRetViaCallAsProc() {
    struct ProcProbe : public AddInNative {
        ProcProbe() {
            AddFunction(u"DoIt", u"Сделать",
                Ret([]() { g_procSideEffect = true; return true; }));
        }
    };
    AddInNative::AddComponent(u"ProcProbe", []() -> AddInNative* { return new ProcProbe; });
    AddInNative* comp = AddInNative::CreateObject(u"ProcProbe");
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);
    long m = comp->FindMethod((WCHAR_T*)u"DoIt");
    CHECK(m >= 0, "FindMethod(DoIt)");
    g_procSideEffect = false;
    // Виклик як ПРОЦЕДУРА: 1С відкидає результат -> платформа кличе CallAsProc.
    CHECK(comp->CallAsProc(m, nullptr, 0), "Ret() via CallAsProc returns true (no spurious throw)");
    CHECK(g_procSideEffect, "Ret() handler side effect ran under CallAsProc");
    CHECK(connect.errors.empty(), "no spurious AddError from CallAsProc");
    comp->Done(); delete comp;
}

// ---- Широкі арності (8..16) + IN/OUT-параметр ----
// Контракт БПО «Подключаемое оборудование» має методи на 9-10 параметрів
// (ОплатитьПлатежнойКартой — 9, ОтменитьПлатежПоПлатежнойКарте — 10). До розширення
// MethFunction такий метод не реєструвався ВЗАГАЛІ: CallMethod не мав гілки, а
// GetNParams віддавав 0 — 1С вважала метод безпараметровим. Перевіряємо і кількість,
// і ПОРЯДОК аргументів (щоб розгортання index_sequence не переплутало індекси).
static std::string g_wide9;
static std::string g_wide16;
static void TestWideArity() {
    struct WideProbe : public AddInNative {
        WideProbe() {
            AddFunction(u"Wide9", u"Широкий9",
                Ret([](VH a, VH b, VH c, VH d, VH e, VH f, VH g, VH h, VH i) {
                    g_wide9 = (std::string)a + (std::string)b + (std::string)c
                            + (std::string)d + (std::string)e + (std::string)f
                            + (std::string)g + (std::string)h + (std::string)i;
                    return true;
                }));
            // Верхня межа списку альтернатив: остання арність мусить дожити до виклику.
            AddFunction(u"Wide16", u"Широкий16",
                Ret([](VH a, VH, VH, VH, VH, VH, VH, VH,
                       VH, VH, VH, VH, VH, VH, VH, VH p16) {
                    g_wide16 = (std::string)a + (std::string)p16;
                    return true;
                }));
            // IN/OUT: параметр приходить ЗАПОВНЕНИМ, хендлер читає і перезаписує.
            // Саме цей шлях вмикає clear() -> FreeMemory на чужому рядку; у продуктових
            // фасадах (LabelPrinter) OUT-параметри завжди приходять порожніми, тож до
            // БПО-еквайрингу гілка не виконувалась жодного разу.
            AddProcedure(u"InOut", u"ВходВыход",
                MethFunction(std::function<void(VH)>([](VH v) {
                    std::string in = v;
                    v = std::string("<") + in + ">";
                })));
            // ЧИСЛОВИЙ IN/OUT: у контракті БПО СуммаОперации приходить і повертається
            // числом. Шлях у clear() інший, ніж для рядка (без FreeMemory), а ризик —
            // втратити дробову частину суми, прочитавши її як ціле.
            AddProcedure(u"InOutNum", u"ВходВыходЧисло",
                MethFunction(std::function<void(VH)>([](VH v) {
                    double in = v;
                    v = in + 0.01;
                })));
        }
    };
    AddInNative::AddComponent(u"WideProbe", []() -> AddInNative* { return new WideProbe; });
    AddInNative* comp = AddInNative::CreateObject(u"WideProbe");
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);

    // --- 9 параметрів ---
    long m9 = comp->FindMethod((WCHAR_T*)u"Wide9");
    CHECK(m9 >= 0, "FindMethod(Wide9)");
    CHECK(comp->GetNParams(m9) == 9, "GetNParams(Wide9) == 9");

    tVariant args9[9]{};
    std::u16string src9[9];
    for (int k = 0; k < 9; ++k) {
        std::memset(&args9[k], 0, sizeof(tVariant));
        src9[k] = std::u16string(1, static_cast<char16_t>(u'1' + k));
        args9[k].vt = VTYPE_PWSTR;
        args9[k].pwstrVal = reinterpret_cast<WCHAR_T*>(const_cast<char16_t*>(src9[k].c_str()));
        args9[k].wstrLen = 1;
    }
    g_wide9.clear();
    tVariant r9{}; std::memset(&r9, 0, sizeof(r9)); r9.vt = VTYPE_EMPTY;
    CHECK(comp->CallAsFunc(m9, &r9, args9, 9), "CallAsFunc(Wide9) dispatches");
    CHECK(g_wide9 == "123456789", "Wide9 got all 9 params IN ORDER");

    // --- 16 параметрів (верхня межа) ---
    long m16 = comp->FindMethod((WCHAR_T*)u"Wide16");
    CHECK(comp->GetNParams(m16) == 16, "GetNParams(Wide16) == 16");
    tVariant args16[16]{};
    std::u16string first = u"A", last = u"Z";
    for (int k = 0; k < 16; ++k) {
        std::memset(&args16[k], 0, sizeof(tVariant));
        args16[k].vt = VTYPE_PWSTR;
        const std::u16string& s = (k == 0) ? first : last;
        args16[k].pwstrVal = reinterpret_cast<WCHAR_T*>(const_cast<char16_t*>(s.c_str()));
        args16[k].wstrLen = 1;
    }
    g_wide16.clear();
    tVariant r16{}; std::memset(&r16, 0, sizeof(r16)); r16.vt = VTYPE_EMPTY;
    CHECK(comp->CallAsFunc(m16, &r16, args16, 16), "CallAsFunc(Wide16) dispatches");
    CHECK(g_wide16 == "AZ", "Wide16 got first and last param");

    // --- Регресія: старі арності не поїхали ---
    CHECK(comp->GetNParams(comp->FindMethod((WCHAR_T*)u"InOut")) == 1, "GetNParams(InOut) == 1");

    // --- IN/OUT: читання вхідного значення + перезапис ---
    // Вхідний рядок виділяємо ЧЕРЕЗ той самий менеджер пам'яті, що й платформа,
    // бо clear() віддасть його у FreeMemory — інакше перевірятимемо не той шлях.
    tVariant io{}; std::memset(&io, 0, sizeof(io));
    const std::u16string seed = u"IN";
    void* mem = nullptr;
    memory.AllocMemory(&mem, static_cast<unsigned long>((seed.size() + 1) * sizeof(char16_t)));
    std::memcpy(mem, seed.c_str(), (seed.size() + 1) * sizeof(char16_t));
    io.vt = VTYPE_PWSTR;
    io.pwstrVal = static_cast<WCHAR_T*>(mem);
    io.wstrLen = static_cast<uint32_t>(seed.size());

    long mio = comp->FindMethod((WCHAR_T*)u"InOut");
    CHECK(comp->CallAsProc(mio, &io, 1), "CallAsProc(InOut)");
    CHECK(io.vt == VTYPE_PWSTR && io.wstrLen == 4, "InOut rewrote param in place");
    CHECK(std::u16string(reinterpret_cast<char16_t*>(io.pwstrVal), io.wstrLen) == u"<IN>",
          "InOut read incoming value and wrote back");
    memory.FreeMemory(reinterpret_cast<void**>(&io.pwstrVal));

    // --- IN/OUT числом: дробова частина мусить вціліти (СуммаОперации у БПО) ---
    tVariant num{}; std::memset(&num, 0, sizeof(num));
    num.vt = VTYPE_R8; num.dblVal = 100.50;
    long mnum = comp->FindMethod((WCHAR_T*)u"InOutNum");
    CHECK(mnum >= 0, "FindMethod(InOutNum)");
    CHECK(comp->CallAsProc(mnum, &num, 1), "CallAsProc(InOutNum)");
    CHECK(num.vt == VTYPE_R8, "InOutNum kept numeric type");
    CHECK(num.dblVal > 100.5049 && num.dblVal < 100.5151,
          "InOutNum read 100.50 as double and wrote back 100.51 (fraction survived)");

    comp->Done(); delete comp;
}

// ---- Журнал: два класи компоненти, що логують, і нейтральний виклик ----
// Ім'я реєстрації навмисно інше за ім'я класу: cls - перше, src - друге.
static const std::string kSecret = "SECRET-7f3a";   // чуже значення: ні в журналі, ні в OutputDebugString його бути не може

struct JournalFirst : public AddInNative {
    void Say() { REPORT_INFO("повідомлення першого"); }
    void Complain() { REPORT_WARN("попередження першого"); }
    void Fail() { REPORT_ERROR("Помилка друку: немає паперу"); }
    void Quote() { REPORT_WARN("Відповідь: " + ServiceTools::Foreign(kSecret) + ", код 5"); }
    void FailWith(const std::string& what) { REPORT_ERROR("Помилка друку: " + ServiceTools::Foreign(what) + ", код 5"); }
};
struct JournalSecond : public AddInNative {
    void Say() { REPORT_DEBUG("повідомлення другого"); }
    void SayAnsi() { REPORT_INFO("ansi \xCF\xF0\xE8 end"); }   // байти cp1251, як у e.what() від Windows
};

// Текст помилки для 1С - контракт: ім'я методу в дужках, пробіл, повідомлення.
static void TestReportErrorText() {
    MockConnect connect;
    JournalFirst first;
    first.Init(&connect);
    first.Fail();
    CHECK(connect.errors == std::vector<std::u16string>{ u"[Fail] Помилка друку: немає паперу" },
          "REPORT_ERROR: текст AddError - рівно \"[метод] повідомлення\"");

    // Байти cp1251 поруч із позначками: текст для 1С мусить бути той самий, що й без позначок.
    const std::string what = "\xCF\xF0\xE8 " + kSecret + " \xE8";
    connect.errors.clear();
    first.FailWith(what);
    first.AddError(AddInNative::MB2WCHAR("Прямо: " + ServiceTools::Foreign(kSecret)));
    CHECK(connect.errors == (std::vector<std::u16string>{
              AddInNative::MB2WCHAR("[FailWith] Помилка друку: " + what + ", код 5"),
              AddInNative::MB2WCHAR("Прямо: " + kSecret) }),
          "Foreign у REPORT_ERROR і AddError: 1С дістає повний текст без службових символів");

    const ResultEnvelope env = ResultEnvelope::Fail("EXCEPTION", "Збій: " + ServiceTools::Foreign(kSecret));
    CHECK(env.description == "Збій: " + kSecret && env.foreign && !ResultEnvelope::Fail("TIMEOUT", "Немає відповіді").foreign
              && !env.ToJson().contains("foreign"),
          "Foreign у ResultEnvelope::Fail: description чистий, ознака стоїть, у JSON її немає");
}

// Позначка без пари: рядок обрізали посеред фрагмента з одного чи другого боку.
static void TestBrokenForeignMarks() {
    const std::string mark = ServiceTools::Foreign(kSecret);
    const auto hidden = [](const std::string& text) { return ServiceTools::SplitForeign(text).journal; };
    CHECK(hidden("a " + mark + " b") == "a [приховано] b", "Foreign: у журналі позначка на місці фрагмента");
    CHECK(hidden("a " + mark.substr(0, mark.size() - 3) + " b " + mark + " c") == "a [приховано]",
          "Foreign без кінця: чуже все до кінця рядка");
    CHECK(hidden(mark.substr(3) + " b") == "[приховано] b", "Foreign без початку: чуже все перед кінцем фрагмента");
    CHECK(hidden(ServiceTools::Foreign(mark + kSecret)) == "[приховано]", "Foreign від Foreign: внутрішніх позначок немає");
}

/// Власна тимчасова тека тесту; прибирається на кожному виході.
struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* name) : path(std::filesystem::temp_directory_path()
        / ("core_selftest_" + std::to_string(GetCurrentProcessId()) + "_" + name)) {
        std::filesystem::create_directories(path);
    }
    ~TempDir() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};

/// ИспользоватьЛогирование(рівень, шлях) так, як його кличе 1С.
static bool EnableLogging(AddInNative* comp, std::u16string level, std::u16string path) {
    tVariant args[2]; std::memset(args, 0, sizeof(args));
    args[0].vt = VTYPE_PWSTR; args[0].pwstrVal = (WCHAR_T*)level.c_str(); args[0].wstrLen = (uint32_t)level.size();
    args[1].vt = VTYPE_PWSTR; args[1].pwstrVal = (WCHAR_T*)path.c_str();  args[1].wstrLen = (uint32_t)path.size();
    tVariant ret{}; std::memset(&ret, 0, sizeof(ret)); ret.vt = VTYPE_EMPTY;
    return comp->CallAsFunc(comp->FindMethod((WCHAR_T*)u"ИспользоватьЛогирование"), &ret, args, 2)
        && ret.vt == VTYPE_BOOL && ret.bVal;
}

/// Рядки журналу без t і wall; непридатний рядок - discarded.
static std::vector<nlohmann::json> ReadEvents(const std::filesystem::path& path) {
    std::vector<nlohmann::json> events;
    std::ifstream in(path, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        events.push_back(nlohmann::json::parse(line, nullptr, false));
        if (!events.back().is_object()) continue;
        events.back().erase("t");
        events.back().erase("wall");
    }
    return events;
}

/// Останній рядок журналу або порожній json.
static nlohmann::json LastEvent(const std::filesystem::path& path) {
    const std::vector<nlohmann::json> events = ReadEvents(path);
    return events.empty() ? nlohmann::json() : events.back();
}

/// Чи тримає хтось файл на запис: журнал відкриває його без спільного запису.
static bool IsHeld(const std::filesystem::path& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(file);
    return false;
}

// Файл читаємо, поки журнал відкрито: подія мусить бути на диску одразу, без закриття.
static void TestJournalOneFile() {
    using nlohmann::json;
    TempDir dir("one_file");
    const std::filesystem::path path = dir.path / L"Журнал каси.log";
    AddInNative::AddComponent(u"FirstAddIn", []() -> AddInNative* { return new JournalFirst; });
    AddInNative::AddComponent(u"SecondAddIn", []() -> AddInNative* { return new JournalSecond; });

    auto* first = static_cast<JournalFirst*>(AddInNative::CreateObject(u"FirstAddIn"));
    CHECK(EnableLogging(first, u"trace", path.u16string()), "журнал: ИспользоватьЛогирование відкрило файл");
    auto* second = static_cast<JournalSecond*>(AddInNative::CreateObject(u"SecondAddIn"));
    const unsigned firstId = first->JournalId(), secondId = second->JournalId();
    CHECK(firstId != 0 && secondId != 0 && firstId != secondId, "журнал: номери об'єктів різні");

    first->Say();
    second->Say();
    NEUTRAL_REPORT_INFO("TransportTCP", "нейтральне");
    NEUTRAL_REPORT_WARN("нейтральне без тега");
    first->Fail();
    second->SayAnsi();

    std::vector<json> events = ReadEvents(path), messages;
    bool parsed = !events.empty();
    for (const json& event : events) {
        if (!event.is_object()) parsed = false;
        else if (event["ev"] == "msg") messages.push_back(event);
    }
    CHECK(parsed, "журнал: кожен рядок розбирається як JSON");

    const std::string ansi = messages.empty() ? "" : messages.back().value("text", "");
    CHECK(ansi.rfind("ansi ", 0) == 0 && ansi.size() > 9 && ansi.compare(ansi.size() - 4, 4, " end") == 0,
          "журнал: повідомлення з байтами не UTF-8 лишилось подією");
    const std::vector<json> expected = {
        { { "ev", "msg" }, { "obj", firstId }, { "lvl", "info" }, { "src", "JournalFirst" }, { "fn", "Say" },
          { "text", "повідомлення першого" } },
        { { "ev", "msg" }, { "obj", secondId }, { "lvl", "debug" }, { "src", "JournalSecond" }, { "fn", "Say" },
          { "text", "повідомлення другого" } },
        { { "ev", "msg" }, { "lvl", "info" }, { "src", "TransportTCP" }, { "fn", __func__ },
          { "text", "нейтральне" } },
        { { "ev", "msg" }, { "lvl", "warn" }, { "src", "General" }, { "fn", __func__ },
          { "text", "нейтральне без тега" } },
        { { "ev", "msg" }, { "obj", firstId }, { "lvl", "error" }, { "src", "JournalFirst" }, { "fn", "Fail" },
          { "text", "Помилка друку: немає паперу" } },
        { { "ev", "msg" }, { "obj", secondId }, { "lvl", "info" }, { "src", "JournalSecond" }, { "fn", "SayAnsi" },
          { "text", ansi } },
    };
    CHECK(messages == expected, "журнал: два класи й нейтральні в одному файлі, src, fn, obj, lvl, text правильні");

    const auto object = [](unsigned id, const char* cls, const char* state) {
        return json{ { "ev", "object" }, { "obj", id }, { "cls", cls }, { "state", state } };
    };
    // Перед ним - ret самого ввімкнення.
    CHECK(events.size() > 3 && events[2]["ev"] == "ret" && events[3] == object(secondId, "SecondAddIn", "new"),
          "журнал: CreateObject пише object new з іменем, під яким об'єкт створила 1С");
    delete second;
    CHECK(LastEvent(path) == object(secondId, "SecondAddIn", "done"), "журнал: деструктор пише object done");
    CHECK(IsHeld(path), "журнал: другий об'єкт живий, файл відкрито");
    delete first;
    CHECK(LastEvent(path) == object(firstId, "FirstAddIn", "done"), "журнал: останній рядок - done останнього");
    CHECK(!IsHeld(path), "журнал: останній об'єкт знищено, файл закрито");
}

// ---- Події call, ret, event ----

/// Рядкова комірка в пам'яті менеджера: обробник може її звільнити й замінити.
static tVariant Str(MockMemory& memory, const std::u16string& text) {
    tVariant v{};
    const size_t bytes = (text.size() + 1) * sizeof(char16_t);
    memory.AllocMemory(reinterpret_cast<void**>(&v.pwstrVal), static_cast<unsigned long>(bytes));
    std::memcpy(v.pwstrVal, text.c_str(), bytes);
    v.wstrLen = static_cast<uint32_t>(text.size());
    v.vt = VTYPE_PWSTR;
    return v;
}
static tVariant Num(double value) { tVariant v{}; v.vt = VTYPE_R8; v.dblVal = value; return v; }
static std::string Text(const tVariant& v) {
    if (v.vt == VTYPE_PWSTR) return AddInNative::WCHAR2MB(v.pwstrVal);
    if (v.vt == VTYPE_R8) return std::to_string(v.dblVal);
    return v.vt == VTYPE_BOOL ? (v.bVal ? "true" : "false") : "vt" + std::to_string(v.vt);
}

/// Клас без власної таблиці. Методи - ті самі, що й у CallProbe.
struct BareProbe : public AddInNative {
    std::function<bool()> action = [] { return true; };
    MockConnect connect;
    MockMemory memory;

    BareProbe() {
        AddFunction(u"Pay", u"Оплатить",
            Ret([this](VH amount, VH comment, VH receipt) {
                const bool done = action();
                comment = "<" + (std::string)comment + ">";
                receipt = std::string("77");
                return done && (double)amount > 0;
            }),
            std::vector<ParamSpec>{ { u"Amount", u"Сумма", true, {} }, { u"Comment", u"Комментарий", false, {} },
                                    { u"ReceiptNumber", u"НомерЧека", false, {} } });
        AddFunction(u"Unnamed", u"БезИмен", Ret([](VH, VH) { return std::string(kSecret); }));
        AddFunction(u"Do", u"Сделать", Ret([this] { return action(); }));
        Init(&connect);
        setMemManager(&memory);
    }
    using AddInNative::CallErrorSet;
    using AddInNative::CallErrorCleared;
    void Report(const std::string& text) { REPORT_ERROR(text); }

    /// Викликає метод; повертає все, що дістала 1С: ok, результат, параметри.
    std::string Call(const char16_t* method, std::vector<tVariant> args = {}, bool asProc = false) {
        tVariant ret{};
        const long index = FindMethod((WCHAR_T*)method);
        const long count = static_cast<long>(args.size());
        const bool ok = asProc ? CallAsProc(index, args.data(), count) : CallAsFunc(index, &ret, args.data(), count);
        std::string seen = (ok ? "ok " : "fail ") + Text(ret);
        args.push_back(ret);
        for (tVariant& v : args) {
            seen += "|" + Text(v);
            if (v.vt == VTYPE_PWSTR) memory.FreeMemory(reinterpret_cast<void**>(&v.pwstrVal));
        }
        return seen;
    }
    std::vector<tVariant> PayArgs(double amount) {
        return { Num(amount), Str(memory, AddInNative::MB2WCHAR(kSecret)), Str(memory, u"") };
    }
    std::string Pay(double amount) { return Call(u"Pay", PayArgs(amount)); }
};

struct CallProbe : public BareProbe {
    const Hiding::Table& JournalRules() const override {
        using namespace Hiding;
        static const Table table{ {}, {
            { "Pay", Place::Args, "Amount", Rule::Decimal() },
            { "Pay", Place::Out, "ReceiptNumber", Rule::Number() },
            { "Pay", Place::Result, "", Rule::Flag() },
            { "Do", Place::Result, "", Rule::Flag() } } };
        return table;
    }
};

struct ThrowingProbe : public BareProbe {
    const Hiding::Table& JournalRules() const override { throw std::runtime_error(kSecret); }
};

/// Подія дорівнює цьому JSON.
static bool Is(const nlohmann::json& event, const char* expected) {
    if (event == nlohmann::json::parse(expected)) return true;
    std::printf("       є %s\n", event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).c_str());
    return false;
}

static std::string ReadRaw(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
}

static void TestCallEvents() {
    using nlohmann::json;
    TempDir dir("calls");
    const std::filesystem::path path = dir.path / (kSecret + ".log");
    AddInNative::AddComponent(u"CallAddIn", []() -> AddInNative* { return new CallProbe; });
    auto* probe = static_cast<CallProbe*>(AddInNative::CreateObject(u"CallAddIn"));
    /// Останній ret без n і ms; має бути останнім рядком.
    const auto lastRet = [&] {
        json ret = LastEvent(path);
        if (ret.value("ev", "") != "ret") return json();
        for (const char* key : { "ev", "obj", "cls", "n", "ms" }) ret.erase(key);
        return ret;
    };

    CHECK(EnableLogging(probe, u"info", path.u16string()), "виклики: журнал відкрито");
    const json opened = LastEvent(path);
    CHECK(ReadEvents(path).size() == 3 && opened.value("ev", "") == "ret" && opened["cls"] == "CallAddIn"
              && opened["m"] == "EnableLogging" && !opened.contains("ms") && !opened.contains("out")
              && opened["args"]["0"] == "info" && opened["args"]["1"].is_object()
              && opened["args"]["1"]["~"] == "path" && opened["ok"] == true
              && opened["result"] == true,
          "журнал відкрився всередині виклику: call немає, ret несе args, без ms");

    json inside;
    probe->action = [&] { inside = LastEvent(path); return true; };
    probe->Pay(10.5);
    json ret = LastEvent(path);
    CHECK(inside.value("ev", "") == "call" && inside["obj"] == probe->JournalId() && inside["cls"] == "CallAddIn"
              && inside["m"] == "Pay" && Is(inside["args"], R"({"Amount":10.5,"Comment":{"~":"str","empty":false},"ReceiptNumber":""})"),
          "call на диску до обробника: args за іменами ParamSpec, без правила - позначка");
    CHECK(ret.value("ev", "") == "ret" && ret["n"] == inside["n"] && ret["n"] != opened["n"] && ret["ms"].is_number_integer()
              && Is(lastRet(), R"({"m":"Pay","ok":true,"result":true,"out":{"Comment":{"~":"str","len":13},"ReceiptNumber":"77"}})"),
          "ret: той самий n, ms, результат, в out лише змінені параметри");

    tVariant date{};
    date.vt = VTYPE_DATE;
    probe->connect.errors.clear();
    probe->Call(u"Unnamed", { Str(probe->memory, AddInNative::MB2WCHAR(kSecret)), date });
    CHECK(Is(ReadEvents(path)[ReadEvents(path).size() - 2]["args"], R"({"0":{"~":"str","empty":false},"1":{"~":"vt","vt":6}})")
              && Is(lastRet(), R"({"m":"Unnamed","ok":true,"result":{"~":"str","len":11}})"),
          "метод без правил: аргументи за номерами й результат приховано");
    CHECK(probe->connect.errors.empty(), "аргумент невідомого типу: журнал не ставить помилки для 1С");
    probe->Call(u"Do", {}, true);
    CHECK(Is(lastRet(), R"({"m":"Do","ok":true})"), "виклик процедурою: result у ret немає");

    // Кожен невдалий вихід.
    probe->Call(u"Pay", { tVariant{}, tVariant{}, tVariant{} });
    json refused = lastRet();
    CHECK(refused["ok"] == false && refused["error"]["text"].is_string() && !refused.contains("result"),
          "ret після відмови ValidateParams, з помилкою");
    probe->Call(u"Unnamed");
    refused = lastRet();
    CHECK(refused["m"] == "Unnamed" && refused["ok"] == false && refused.contains("error"), "ret після нестачі параметрів");
    probe->action = []() -> bool { throw std::runtime_error(kSecret); };
    probe->Call(u"Do");
    CHECK(Is(lastRet(), R"({"m":"Do","ok":false})"), "ret після винятку обробника");

    // Події.
    probe->PostExternalEvent(u"OnData", AddInNative::MB2WCHAR(kSecret));
    json event = LastEvent(path);
    CHECK(event.value("obj", 0u) == probe->JournalId(), "event: об'єкт названо");
    event.erase("obj");
    CHECK(Is(event, R"({"ev":"event","name":"OnData","data":{"~":"str","len":11}})"),
          "event: ім'я видно, дані приховано");

    // Рівні.
    CHECK(EnableLogging(probe, u"error", u""), "рівень error: ввімкнено");
    const size_t before = ReadEvents(path).size();
    probe->action = [] { return true; };
    probe->Call(u"Do");
    probe->PostExternalEvent(u"OnData", u"");
    CHECK(ReadEvents(path).size() == before, "рівень error: успішний виклик і подію не пишемо");
    probe->Call(u"Unnamed");
    CHECK(ReadEvents(path).size() == before + 1 && lastRet()["ok"] == false, "рівень error: з невдалого виклику лише ret");
    probe->action = [&] { probe->CallErrorSet("TIMEOUT", "Немає відповіді"); return false; };
    probe->Call(u"Do");
    CHECK(lastRet()["ok"] == true && lastRet()["error"]["code"] == "TIMEOUT", "рівень error: ret з помилкою, хоч обробник відпрацював");

    // Журнал закрився всередині виклику.
    CHECK(EnableLogging(probe, u"info", u"") && EnableLogging(probe, u"off", u""), "виклики: журнал закрито");
    CHECK(LastEvent(path).value("ev", "") == "call" && LastEvent(path)["args"]["0"] == "off",
          "журнал закрився всередині виклику: ret немає");
    CHECK(ReadRaw(path).find(kSecret) == std::string::npos, "виклики: чужого значення й шляху у файлі немає");

    const uint64_t snapshots = AddInNative::JournalSnapshots();
    probe->Pay(1);
    probe->Call(u"Unnamed");
    CHECK(snapshots > 0 && AddInNative::JournalSnapshots() == snapshots, "журналу немає: параметри не копіюються");
    delete probe;
}

/// Усе, що дістає 1С від набору викликів.
static std::vector<std::string> WhatOneCGets(BareProbe& probe) {
    tVariant date{};
    date.vt = VTYPE_DATE;
    probe.connect.errors.clear();
    probe.action = [] { return true; };
    std::vector<std::string> seen = { probe.Pay(10.5), probe.Pay(-1), probe.Call(u"Pay", { tVariant{}, tVariant{}, tVariant{} }),
                                      probe.Call(u"Pay", { Str(probe.memory, u"не число"), Str(probe.memory, u"a"), date }),
                                      probe.Call(u"Unnamed", { Num(1), date }), probe.Call(u"Unnamed") };
    seen.push_back(probe.Call(u"Pay", probe.PayArgs(2), true));
    probe.action = [&]() -> bool {
        probe.CallErrorSet("EXCEPTION", kSecret);
        probe.Report("Збій: " + ServiceTools::Foreign(kSecret));
        return false;
    };
    seen.push_back(probe.Call(u"Do"));
    probe.action = []() -> bool { throw std::u16string(u"рядком"); };
    seen.push_back(probe.Call(u"Do"));
    for (const std::u16string& error : probe.connect.errors) seen.push_back(AddInNative::WCHAR2MB((const WCHAR_T*)error.c_str()));
    return seen;
}

static void TestJournalChangesNothing() {
    TempDir dir("same");
    const std::filesystem::path path = dir.path / L"j.log";
    CallProbe probe;
    ThrowingProbe throwing;
    const std::vector<std::string> expected = WhatOneCGets(probe);
    CHECK(expected.size() > 9 && expected[0] == "ok true|10.500000|<" + kSecret + ">|77|true", "без журналу: виклики працюють");
    CHECK(EnableLogging(&probe, u"trace", path.u16string()), "той самий результат: журнал відкрито");
    const std::vector<std::string> withJournal = WhatOneCGets(probe);
    const size_t written = ReadEvents(path).size();
    CHECK(withJournal == expected && written > 18, "журнал не міняє результату, OUT і помилок для 1С");
    CHECK(WhatOneCGets(throwing) == expected && ReadEvents(path).size() > written + 17,
          "збій приховування до обробника: 1С дістає те саме, події є");

    // Журнал відкривається самим викликом, тож правила питають уже після обробника.
    CHECK(EnableLogging(&probe, u"off", u"") && EnableLogging(&throwing, u"info", (dir.path / L"after.log").u16string()),
          "збій приховування після обробника: результат для 1С той самий");
    const nlohmann::json ret = LastEvent(dir.path / L"after.log");
    CHECK(ret.value("ev", "") == "ret" && ret["ok"] == true && !ret.contains("args"), "збій приховування: ret без значень");
    CHECK((ReadRaw(path) + ReadRaw(dir.path / L"after.log")).find(kSecret) == std::string::npos,
          "той самий результат: чужого значення у файлах немає");
    EnableLogging(&throwing, u"off", u"");
}

static void TestCallError() {
    using nlohmann::json;
    TempDir dir("errors");
    const std::filesystem::path path = dir.path / L"j.log";
    CallProbe probe, other;
    BareProbe bare;
    CHECK(EnableLogging(&probe, u"info", path.u16string()), "помилка виклику: журнал відкрито");
    const auto errorOf = [&](BareProbe& target, std::function<bool()> action) {
        target.action = std::move(action);
        target.Call(u"Do");
        const json ret = LastEvent(path);
        return ret.value("ev", "") == "ret" ? ret.value("error", json()) : json("немає ret");
    };
    const std::string foreign = ServiceTools::Foreign(kSecret);

    CHECK(Is(errorOf(probe, [&] { probe.CallErrorSet("BANK_DECLINED", "Відмова: " + foreign); probe.Report("пізніше"); return false; }),
             R"({"code":"BANK_DECLINED","text":"Відмова: [приховано]"})"),
          "error: помилка фасаду важливіша за AddError, чужий фрагмент приховано");
    CHECK(errorOf(probe, [] { return true; }) == json(), "error: помилки попереднього виклику немає");
    CHECK(Is(errorOf(probe, [&] { probe.Report("Збій: " + foreign); return false; }),
             R"({"code":0,"text":"[Report] Збій: [приховано]"})"),
          "error: AddError через REPORT_ERROR, чужий фрагмент приховано");
    CHECK(errorOf(probe, [&] { probe.Report("скинуто"); probe.CallErrorCleared(); return true; }) == json(),
          "error: діє останній стан, помилку знято");
    CHECK(Is(errorOf(probe, [&] { probe.CallErrorSet("EXCEPTION", "Збій: " + kSecret); return false; }),
             R"({"code":"EXCEPTION","text":{"~":"str","len":17}})")
              && Is(errorOf(probe, [&] { probe.CallErrorSet("TIMEOUT", "Збій: " + kSecret, true); return false; }),
                    R"({"code":"TIMEOUT","text":{"~":"str","len":17}})"),
          "error: код EXCEPTION чи ознака конверта - увесь текст приховано");
    CHECK(Is(errorOf(bare, [&] { bare.CallErrorSet("TIMEOUT", "Збій: " + kSecret); return false; }),
             R"({"code":"TIMEOUT","text":{"~":"str","len":17}})"),
          "error: клас без таблиці - видно лише код");

    CHECK(errorOf(probe, [&] {
              std::thread([&] { probe.AddError(u"фонова"); probe.CallErrorSet("DESYNC", "фонова"); }).join();
              return true;
          }) == json(), "error: помилка іншого потоку не цього виклику");
    json inner;
    const json outer = errorOf(probe, [&] {
        inner = errorOf(other, [&] { other.CallErrorSet("TIMEOUT", "вкладена"); return false; });
        return true;
    });
    CHECK(inner["code"] == "TIMEOUT" && outer == json(), "error: вкладений виклик іншого об'єкта кадру не псує");
    CHECK(errorOf(probe, [&] {
              errorOf(other, [] { return true; });
              probe.CallErrorSet("DEVICE_BUSY", "своя");
              return false;
          })["code"] == "DEVICE_BUSY", "error: після вкладеного виклику діє попередній кадр");
    CHECK(ReadRaw(path).find(kSecret) == std::string::npos, "помилка виклику: чужого значення у файлі немає");
    EnableLogging(&probe, u"off", u"");
}

// ---- Спільний EnableLogging/ИспользоватьЛогирование у базі ----
static void TestBaseEnableLogging() {
    // CoreProbe зареєстрована в TestSmokeLifecycle і нічого сама не реєструє —
    // метод має бути в БАЗІ AddInNative.
    AddInNative* comp = AddInNative::CreateObject(u"CoreProbe");
    CHECK(comp != nullptr, "CreateObject(CoreProbe) for EnableLogging");
    if (!comp) return;
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);

    long m = comp->FindMethod((WCHAR_T*)u"EnableLogging");
    CHECK(m >= 0, "base registers EnableLogging");
    long mru = comp->FindMethod((WCHAR_T*)u"ИспользоватьЛогирование");
    CHECK(mru >= 0, "base registers ru alias");

    CHECK(EnableLogging(comp, u"off", u""), "EnableLogging(off) returns true without a file");

    comp->Done(); delete comp;
}

// ---- Декларативні параметри: ParamSpec + валідація required перед хендлером ----
static void TestParamValidation() {
    struct ParamProbe : public AddInNative {
        ParamProbe() {
            AddFunction(u"Pay", u"Оплатить",
                Ret([](VH amount, VH merchant) {
                    (void)merchant; return (double)amount > 0;
                }),
                std::vector<ParamSpec>{
                    { u"Amount", u"Сумма", /*required*/ true, std::nullopt },
                    { u"MerchantId", u"ИдМерчанта", false, DefaultHelper(u"0") },
                });
        }
    };
    AddInNative::AddComponent(u"ParamProbe", []() -> AddInNative* { return new ParamProbe; });
    AddInNative* comp = AddInNative::CreateObject(u"ParamProbe");
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);
    long m = comp->FindMethod((WCHAR_T*)u"Pay");
    CHECK(m >= 0, "FindMethod(Pay)");

    // 1) Порожній обов'язковий параметр → false + AddError з ім'ям параметра
    tVariant args[2]; std::memset(args, 0, sizeof(args));
    args[0].vt = VTYPE_EMPTY; args[1].vt = VTYPE_EMPTY;
    tVariant ret{}; std::memset(&ret, 0, sizeof(ret)); ret.vt = VTYPE_EMPTY;
    CHECK(!comp->CallAsFunc(m, &ret, args, 2), "empty required param rejected");
    bool msgOk = !connect.errors.empty() &&
        connect.errors.back().find(u"Amount") != std::u16string::npos;
    CHECK(msgOk, "AddError mentions param name");

    // 2) Валідний виклик проходить
    args[0].vt = VTYPE_R8; args[0].dblVal = 10.5;
    connect.errors.clear();
    CHECK(comp->CallAsFunc(m, &ret, args, 2), "valid call passes");
    CHECK(connect.errors.empty(), "no AddError on valid call");
    comp->Done(); delete comp;
}

// ---- Захист індексів методів/властивостей від негативних/завеликих значень ----
static void TestIndexHardening() {
    AddInNative* comp = AddInNative::CreateObject(u"CoreProbe");
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);
    tVariant ret{}; std::memset(&ret, 0, sizeof(ret)); ret.vt = VTYPE_EMPTY;
    CHECK(!comp->CallAsFunc(-1, &ret, nullptr, 0), "negative method index rejected");
    CHECK(!comp->CallAsFunc(9999, &ret, nullptr, 0), "out-of-range method index rejected");
    CHECK(!comp->GetPropVal(-1, &ret), "negative prop index rejected");
    comp->Done(); delete comp;
}

// ---- EventBridge: потокобезпечний PostExternalEvent з відсіканням після Done ----
static void TestEventBridge() {
    AddInNative* comp = AddInNative::CreateObject(u"CoreProbe");
    CHECK(comp != nullptr, "CreateObject(CoreProbe) for EventBridge");
    if (!comp) return;
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);

    // Постинг з фонового потоку доставляє подію в IAddInDefBase
    std::thread t([&] { comp->PostExternalEvent(u"OnData", u"payload123"); });
    t.join();
    CHECK(connect.events.size() == 1, "event delivered from background thread");
    CHECK(connect.events[0].find(u"OnData") != std::u16string::npos &&
          connect.events[0].find(u"payload123") != std::u16string::npos,
          "event carries message and data");

    // Після Done() постинг безпечний і повертає false, без доставки
    comp->Done();
    CHECK(!comp->PostExternalEvent(u"OnData", u"late"), "post after Done returns false");
    CHECK(connect.events.size() == 1, "no delivery after Done");
    // AddError після Done() теж безпечний (той самий м'ютекс + null-guard)
    CHECK(!comp->AddError(u"Тест після Done"), "AddError after Done returns false");
    delete comp;
}

// ---- Реальна гонка PostExternalEvent (фон) проти Done() (головний потік) ----
// Дає connectMutex_ змістовне покриття: без м'ютекса це data-race/UAF -> креш
// під стресом; assertion (пост після Done -> false, без креша) детермінований.
static void TestEventBridgeConcurrency() {
    bool ok = true;
    for (int i = 0; i < 40; ++i) {
        AddInNative* comp = AddInNative::CreateObject(u"CoreProbe");
        MockConnect connect; MockMemory memory;
        comp->Init(&connect); comp->setMemManager(&memory);
        std::atomic<bool> stop{ false };
        std::thread poster([&] {
            while (!stop.load(std::memory_order_relaxed))
                comp->PostExternalEvent(u"OnData", u"x");
        });
        std::this_thread::yield();
        comp->Done();                                   // гонка з poster
        stop.store(true, std::memory_order_relaxed);
        poster.join();
        if (comp->PostExternalEvent(u"OnData", u"late")) ok = false;  // після Done -> false
        delete comp;
    }
    CHECK(ok, "concurrent PostExternalEvent vs Done: no post after Done, no crash");
}

// ---- Без журналу Warn і Error ідуть в OutputDebugString ----
static std::vector<std::wstring> g_debugLines;
// OutputDebugStringW доставляє рядок винятком; без зневаджувача його бачить векторний обробник.
static LONG CALLBACK CatchDebugLine(EXCEPTION_POINTERS* info) {
    constexpr DWORD kWideText = 0x4001000A;   // DBG_PRINTEXCEPTION_WIDE_C: довжина, текст
    if (info->ExceptionRecord->ExceptionCode == kWideText)
        g_debugLines.push_back(reinterpret_cast<const wchar_t*>(info->ExceptionRecord->ExceptionInformation[1]));
    return EXCEPTION_CONTINUE_SEARCH;
}

static void TestLoggingWithoutJournal() {
    TempDir dir("no_journal");
    JournalFirst first;
    void* const handler = AddVectoredExceptionHandler(1, CatchDebugLine);
    first.Say();
    first.Complain();
    first.Fail();
    first.Quote();
    const bool refused = !EnableLogging(&first, u"info", u"\\\\127.0.0.1\\" + AddInNative::MB2WCHAR(kSecret) + u"\\j.log")
        && !EnableLogging(&first, u"info", dir.path.u16string());   // тека, а не файл
    NEUTRAL_REPORT_INFO("CoreSelftest", "нейтральне");
    NEUTRAL_REPORT_WARN("CoreSelftest", "нейтральне");
    const std::vector<std::wstring> lines = std::move(g_debugLines);
    g_debugLines.clear();
    // Журнал є, але рівень не проходить: попередження не йде нікуди.
    const bool enabled = EnableLogging(&first, u"error", (dir.path / L"j.log").u16string());
    first.Complain();
    const size_t onError = ReadEvents(dir.path / L"j.log").size();
    EnableLogging(&first, u"warn", u"");
    first.Quote();
    RemoveVectoredExceptionHandler(handler);

    // Тимчасова тека буває й поза профілем користувача.
    const std::string where = Hiding::HidePath(dir.path.u8string())["place"].get<std::string>();
    const std::wstring place(where.begin(), where.end());
    CHECK(lines == (std::vector<std::wstring>{
              L"SimplyAddinConnect [warn] [JournalFirst::Complain] попередження першого\n",
              L"SimplyAddinConnect [error] [JournalFirst::Fail] Помилка друку: немає паперу\n",
              L"SimplyAddinConnect [warn] [JournalFirst::Quote] Відповідь: [приховано], код 5\n",
              L"SimplyAddinConnect, журнал: потрібен шлях на локальному диску: {\"~\":\"path\",\"place\":\"given\",\"ext\":\".log\"}\n",
              L"SimplyAddinConnect, журнал: файл не відкрито: {\"~\":\"path\",\"place\":\"" + place + L"\"}, код 5\n",
              L"SimplyAddinConnect [warn] [CoreSelftest::TestLoggingWithoutJournal] нейтральне\n" }),
          "без журналу: Warn, Error і причини відмов журналу в OutputDebugString, Info - ні; чужого й шляхів немає");
    CHECK(refused && enabled && g_debugLines.empty() && onError == 1,
          "журнал рівня error: Warn ні у файлі, ні в OutputDebugString");
    CHECK(LastEvent(dir.path / L"j.log").value("text", "") == "Відповідь: [приховано], код 5",
          "журнал: чужий фрагмент msg приховано");
}

// ==== Межові випадки ядра ====

// Межові дані конвертацій: саме тут ламаються самописні реалізації.
// Порожній рядок, кирилиця, символи поза BMP (сурогатна пара), вбудований \0.
//
// WCHAR2MB приймає basic_string_view<WCHAR_T> (WCHAR_T == wchar_t на Windows) —
// view будуємо явно з довжиною, інакше u16-літерал не конвертується, а вбудований
// нуль обрізав би рядок і перевірка стала б фіктивною.
static std::basic_string_view<WCHAR_T> WView(const std::u16string& s) {
    return std::basic_string_view<WCHAR_T>(
        reinterpret_cast<const WCHAR_T*>(s.data()), s.size());
}

static void TestStringConversionEdges() {
    // Порожній рядок в обидва боки
    CHECK(AddInNative::WCHAR2MB(WView(u"")).empty(), "WCHAR2MB: порожній -> порожній");
    CHECK(AddInNative::MB2WCHAR("").empty(),         "MB2WCHAR: порожній -> порожній");

    // Кирилиця: round-trip мусить бути точним
    const std::u16string ua = u"Підпис ЕЦП";
    const std::string    u8 = AddInNative::WCHAR2MB(WView(ua));
    CHECK(AddInNative::MB2WCHAR(u8) == ua, "Round-trip кирилиці точний");

    // Поза BMP: U+1F600 — сурогатна пара в UTF-16, 4 байти в UTF-8
    const std::u16string emoji = u"\xD83D\xDE00";
    const std::string    e8    = AddInNative::WCHAR2MB(WView(emoji));
    CHECK(e8.size() == 4, "Символ поза BMP -> 4 байти UTF-8");
    CHECK(AddInNative::MB2WCHAR(e8) == emoji, "Round-trip поза BMP точний");

    // Вбудований \0 не має обрізати рядок
    std::u16string withNul = u"a";
    withNul.push_back(u'\0');
    withNul.push_back(u'b');
    CHECK(AddInNative::WCHAR2MB(WView(withNul)).size() == 3, "Вбудований NUL не обрізає");
}

// Пошук методу за іменем МУСИТЬ бути регістронезалежним в обох мовах —
// 1С кличе так, як написав прикладний розробник.
static void TestCaseInsensitiveLookup() {
    class Probe : public AddInNative {
    public:
        Probe() { AddFunction(u"DoWork", u"Работа", Ret([]() { return int64_t(1); })); }
    };
    Probe p;
    CHECK(p.FindMethod((const WCHAR_T*)u"DoWork") >= 0, "Точний збіг EN");
    CHECK(p.FindMethod((const WCHAR_T*)u"dowork") >= 0, "Нижній регістр EN");
    CHECK(p.FindMethod((const WCHAR_T*)u"DOWORK") >= 0, "Верхній регістр EN");
    CHECK(p.FindMethod((const WCHAR_T*)u"Работа") >= 0, "Точний збіг RU");
    CHECK(p.FindMethod((const WCHAR_T*)u"работа") >= 0, "Нижній регістр RU");
    CHECK(p.FindMethod((const WCHAR_T*)u"РАБОТА") >= 0, "Верхній регістр RU");
    CHECK(p.FindMethod((const WCHAR_T*)u"NoSuchMethod") == -1, "Неіснуючий -> -1");
}

// GetParamDefValue живить механізм необов'язкових параметрів 1С.
// Покриття — для всіх типів дефолту (рядок, ціле, дійсне, булеве, дата, порожній). Дата серед
// альтернатив DefaultHelper::variant відсутня (EmptyValue/u16string/int64_t/double/bool —
// рівно 5, контракт заморожений), тож дату НЕ покриваємо; решту — так, і саме через
// TV_VT (тип), а не лише через значення, бо збіг вмісту union'а міг би пройти випадково.
static void TestParamDefaultsAllTypes() {
    class Probe : public AddInNative {
    public:
        Probe() {
            // Параметр 4 навмисно БЕЗ запису в MethDefaults — «порожній» дефолт.
            AddFunction(u"F", u"Ф",
                        Ret([](VH a, VH b, VH c, VH d, VH e) {
                            (void)a; (void)b; (void)c; (void)d; (void)e;
                            return int64_t(0);
                        }),
                        { {0, DefaultHelper(u"text")}, {1, DefaultHelper(int64_t(42))},
                          {2, DefaultHelper(3.5)},     {3, DefaultHelper(true)} });
        }
    };
    Probe p;
    // Рядковий дефолт пише через VariantHelper::operator=(u16string), яка алокує
    // через addin->AllocMemory — без менеджера пам'яті кине bad_alloc, GetParamDefValue
    // його проковтне й поверне false замість реальної перевірки.
    MockMemory memory;
    p.setMemManager(&memory);
    const long m = p.FindMethod((const WCHAR_T*)u"F");
    CHECK(m >= 0, "Метод зареєстровано");
    CHECK(p.GetNParams(m) == 5, "Арність 5");

    // Рядок (index 0)
    tVariant v; memset(&v, 0, sizeof(v));
    CHECK(p.GetParamDefValue(m, 0, &v), "Дефолт string читається");
    CHECK(TV_VT(&v) == VTYPE_PWSTR, "Дефолт string має тип VTYPE_PWSTR");
    CHECK(std::u16string(reinterpret_cast<char16_t*>(TV_WSTR(&v)), v.wstrLen) == u"text",
          "Дефолт string == \"text\"");
    memory.FreeMemory(reinterpret_cast<void**>(&v.pwstrVal));

    // Ціле (index 1)
    memset(&v, 0, sizeof(v));
    CHECK(p.GetParamDefValue(m, 1, &v), "Дефолт int читається");
    CHECK(TV_VT(&v) == VTYPE_I4, "Дефолт int має тип VTYPE_I4");
    CHECK(TV_INT(&v) == 42, "Дефолт int == 42");

    // Дійсне (index 2)
    memset(&v, 0, sizeof(v));
    CHECK(p.GetParamDefValue(m, 2, &v), "Дефолт double читається");
    CHECK(TV_VT(&v) == VTYPE_R8, "Дефолт double має тип VTYPE_R8");
    CHECK(TV_R8(&v) == 3.5, "Дефолт double == 3.5");

    // Булеве (index 3)
    memset(&v, 0, sizeof(v));
    CHECK(p.GetParamDefValue(m, 3, &v), "Дефолт bool читається");
    CHECK(TV_VT(&v) == VTYPE_BOOL, "Дефолт bool має тип VTYPE_BOOL");
    CHECK(TV_BOOL(&v) == true, "Дефолт bool == true");

    // Без дефолту (index 4): true + VTYPE_EMPTY — «порожній» тип
    memset(&v, 0, sizeof(v));
    CHECK(p.GetParamDefValue(m, 4, &v), "Параметр без дефолту -> true");
    CHECK(TV_VT(&v) == VTYPE_EMPTY, "Параметр без дефолту лишає VTYPE_EMPTY");
}

// Властивість лише для читання не має приймати запис, і навпаки.
static void TestPropertyAccessFlags() {
    class Probe : public AddInNative {
    public:
        std::u16string stored = u"init";
        Probe() {
            AddProperty(u"ReadOnly", u"ТолькоЧтение",
                        [&](VH v) { v = this->stored; });                  // без сетера
            AddProperty(u"ReadWrite", u"ЧтениеЗапись",
                        [&](VH v) { v = this->stored; },
                        [&](VH v) { this->stored = (std::u16string)v; });
        }
    };
    Probe p;
    const long ro = p.FindProp((const WCHAR_T*)u"ReadOnly");
    const long rw = p.FindProp((const WCHAR_T*)u"ReadWrite");
    CHECK(ro >= 0 && rw >= 0, "Обидві властивості знайдено");
    CHECK(p.IsPropReadable(ro),  "ReadOnly читається");
    CHECK(!p.IsPropWritable(ro), "ReadOnly НЕ пишеться");
    CHECK(p.IsPropReadable(rw),  "ReadWrite читається");
    CHECK(p.IsPropWritable(rw),  "ReadWrite пишеться");
    CHECK(p.FindProp((const WCHAR_T*)u"NoSuchProp") == -1, "Неіснуюча -> -1");
}

// GetPropName/GetMethodName віддають пам'ять, виділену менеджером 1С.
// Перевіряємо і вміст, і те, що обидві мови доступні за індексом.
//
// УВАГА: без setMemManager обидва методи віддадуть nullptr (усередині W()/AllocString
// алокація через m_iMemory провалюється) — менеджер пам'яті тут обов'язковий.
static void TestNamesByIndex() {
    class Probe : public AddInNative {
    public:
        Probe() { AddFunction(u"Alpha", u"Альфа", Ret([]() { return int64_t(1); })); }
    };
    Probe p;
    MockMemory memory;
    p.setMemManager(&memory);
    const long m = p.FindMethod((const WCHAR_T*)u"Alpha");
    const WCHAR_T* en = p.GetMethodName(m, 0);
    const WCHAR_T* ru = p.GetMethodName(m, 1);
    CHECK(en != nullptr && ru != nullptr, "Обидва імені віддані");
    CHECK(std::u16string((const char16_t*)en) == u"Alpha", "EN-ім'я збігається");
    CHECK(std::u16string((const char16_t*)ru) == u"Альфа", "RU-ім'я збігається");
}

// ---- VTYPE_R4 читається зі свого члена union'а (fltVal), а не з dblVal ----
// include/types.h:179-180: TV_R4(X) -> fltVal (float, 4 байти), TV_R8(X) -> dblVal
// (double, 8 байтів) — РІЗНІ поля. Стара реалізація Get<int64_t>()/Get<double>()
// на VTYPE_R4 читала dblVal: перші 4 байти union'а — бітовий образ float-значення,
// решта 4 — нулі (memset), і той самий шматок пам'яті інтерпретувався як 8-байтовий
// double. Для 2.5f/100.5f/1.5f це дає денормалізоване число, близьке до нуля, —
// ГРУБО відмінне від правильного значення (а не похибка округлення), тож регрес
// на старій реалізації тут гарантовано ловиться.
static double g_r4AsDouble = 0.0;
static int64_t g_r4AsInt64 = 0;
static int g_r4AsInt = 0;
static double g_r8AsDouble = 0.0;
static void TestFloatR4Conversion() {
    struct FloatProbe : public AddInNative {
        FloatProbe() {
            AddProcedure(u"ReadR4Double", u"ЧитатиR4Дійсне",
                MethFunction(std::function<void(VH)>([](VH v) { g_r4AsDouble = (double)v; })));
            AddProcedure(u"ReadR4Int64", u"ЧитатиR4Int64",
                MethFunction(std::function<void(VH)>([](VH v) { g_r4AsInt64 = (int64_t)v; })));
            AddProcedure(u"ReadR4Int", u"ЧитатиR4Int",
                MethFunction(std::function<void(VH)>([](VH v) { g_r4AsInt = (int)v; })));
            AddProcedure(u"ReadR8Double", u"ЧитатиR8Дійсне",
                MethFunction(std::function<void(VH)>([](VH v) { g_r8AsDouble = (double)v; })));
        }
    };
    AddInNative::AddComponent(u"FloatProbe", []() -> AddInNative* { return new FloatProbe; });
    AddInNative* comp = AddInNative::CreateObject(u"FloatProbe");
    MockConnect connect; MockMemory memory;
    comp->Init(&connect); comp->setMemManager(&memory);

    // VTYPE_R4 = 2.5f -> double
    tVariant v{}; std::memset(&v, 0, sizeof(v));
    TV_VT(&v) = VTYPE_R4; TV_R4(&v) = 2.5f;
    long mD = comp->FindMethod((WCHAR_T*)u"ReadR4Double");
    CHECK(mD >= 0, "FindMethod(ReadR4Double)");
    CHECK(comp->CallAsProc(mD, &v, 1), "CallAsProc(ReadR4Double)");
    CHECK(g_r4AsDouble > 2.4999 && g_r4AsDouble < 2.5001,
          "VTYPE_R4=2.5f читається як double 2.5 (з fltVal, не з dblVal)");

    // VTYPE_R4 = 100.5f -> int64_t (дробова частина відкидається, ціла має бути 100)
    std::memset(&v, 0, sizeof(v));
    TV_VT(&v) = VTYPE_R4; TV_R4(&v) = 100.5f;
    long mI64 = comp->FindMethod((WCHAR_T*)u"ReadR4Int64");
    CHECK(comp->CallAsProc(mI64, &v, 1), "CallAsProc(ReadR4Int64)");
    CHECK(g_r4AsInt64 == 100, "VTYPE_R4=100.5f читається як int64_t 100");

    // VTYPE_R4 = 1.5f -> int
    std::memset(&v, 0, sizeof(v));
    TV_VT(&v) = VTYPE_R4; TV_R4(&v) = 1.5f;
    long mI = comp->FindMethod((WCHAR_T*)u"ReadR4Int");
    CHECK(comp->CallAsProc(mI, &v, 1), "CallAsProc(ReadR4Int)");
    CHECK(g_r4AsInt == 1, "VTYPE_R4=1.5f читається як int 1");

    // Контроль регресу: VTYPE_R8 і далі читається правильно (фікс не зачепив R8-шлях)
    std::memset(&v, 0, sizeof(v));
    TV_VT(&v) = VTYPE_R8; TV_R8(&v) = 100.5;
    long mD8 = comp->FindMethod((WCHAR_T*)u"ReadR8Double");
    CHECK(comp->CallAsProc(mD8, &v, 1), "CallAsProc(ReadR8Double)");
    CHECK(g_r8AsDouble > 100.4999 && g_r8AsDouble < 100.5001,
          "VTYPE_R8=100.5 і далі читається як double 100.5 (R8-шлях не зачеплено)");

    comp->Done(); delete comp;
}

int main() {
    // Небуферизований stdout: щоб при аварійному завершенні (AV) не втратити
    // останні рядки й точно локалізувати місце падіння.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== core_selftest ===\n");
    TestSmokeLifecycle();
    TestBootFixes();
    TestRetConvention();
    TestRetViaCallAsProc();
    TestWideArity();
    TestComponentRegistry();
    TestRegisterComponentMacro();
    TestReportErrorText();
    TestBrokenForeignMarks();
    TestJournalOneFile();
    TestCallEvents();
    TestJournalChangesNothing();
    TestCallError();
    TestBaseEnableLogging();
    TestParamValidation();
    TestIndexHardening();
    TestEventBridge();
    TestEventBridgeConcurrency();
    TestLoggingWithoutJournal();
    TestStringConversionEdges();
    TestCaseInsensitiveLookup();
    TestParamDefaultsAllTypes();
    TestPropertyAccessFlags();
    TestNamesByIndex();
    TestFloatR4Conversion();
    std::printf("=== %s (failed: %d) ===\n", g_failed ? "FAIL" : "OK", g_failed);
    return g_failed ? 1 : 0;
}
