//
// @file tests/label_native_host.cpp
// @brief L-p3-харнес компоненти LabelPrinter поверх ГОЛОВНОЇ DLL.
//        Емулює платформу 1С: вантажить головну DLL через LoadLibraryW,
//        отримує IComponentBase через експорт GetClassObject, надає власні
//        IAddInDefBase та IMemoryManager і кличе КОРОТКІ імена контракту
//        «Подключаемое оборудование» — УстановитьПараметр / Подключить /
//        ТестУстройства / ИнициализацияПринтера / ПечатьЭтикеток, тобто рівно
//        ті, які кличе конфігурація, а НЕ довгі імена з таблиці ІТС
//        (маршалінг tVariant VTYPE_PWSTR і VTYPE_R8 у параметрах;
//        ИДУстройства — OUT через paParams[0]). Окремо перевіряє, що довгих імен
//        за ІТС у компоненті немає: вони маскували б помилку налаштування.
//        ZPL-принтер емулюється in-process LabelEmulator-ом.
//        Драйвер/фасад НЕ лінкуються — усе працює через головну DLL.
//
// Це окремий консольний exe; PCH головного проєкту НЕ підключається, дозволено printf.
//

#ifndef _WIN32

#include <cstdio>
int main() {
    printf("label_native_host: Windows only\n");
    return 0;
}

#else // _WIN32

#include "support/LabelEmulator.h"
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <clocale>
#include <cwchar>
#include <thread>
#include <chrono>
#include <fstream>
#include <tuple>
#include <iterator>
#include <sstream>
#include <nlohmann/json.hpp>

// SDK 1С (include/). types.h визначає WCHAR_T=wchar_t та ADDIN_API=__stdcall
// лише коли задано _WINDOWS — його задає CMake для цієї цілі (див. CMakeLists).
#include "ComponentBase.h"
#include "AddInDefBase.h"
#include "IMemoryManager.h"

// --- Архітектурний суфікс імен DLL (як у ecr_native_host.cpp) ------------
#ifdef _WIN64
#  define ARCH_W L"_x64"
#else
#  define ARCH_W L"_x86"
#endif

// --- Дефолтний каталог DLL, впаяний CMake (target_compile_definitions) --
#ifndef HOST_BIN_DIR
#  define HOST_BIN_DIR ""
#endif

// ========================================================================
// Конвертації рядків UTF-8 <-> UTF-16 (дослівно за ecr_native_host.cpp)
// ========================================================================
static std::wstring u8to16(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string u16to8(const wchar_t* p, size_t len) {
    if (!p || len == 0) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, p, (int)len, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, p, (int)len, &s[0], n, nullptr, nullptr);
    return s;
}
static std::string w2u8(const std::wstring& w) { return u16to8(w.c_str(), w.size()); }
static std::string wz2u8(const WCHAR_T* p) {
    if (!p) return std::string();
    return u16to8(reinterpret_cast<const wchar_t*>(p), wcslen(reinterpret_cast<const wchar_t*>(p)));
}

// ========================================================================
// Емуляція платформи 1С: менеджер пам'яті та об'єкт-з'єднання
// (malloc/free, щоб коректно звільнити pwstrVal, який головна DLL виділяє
//  нашим менеджером)
// ========================================================================
class HostMemoryManager : public IMemoryManager {
public:
    bool ADDIN_API AllocMemory(void** pMemory, unsigned long ulCountByte) override {
        *pMemory = malloc(ulCountByte);
        return *pMemory != nullptr;
    }
    void ADDIN_API FreeMemory(void** pMemory) override {
        if (pMemory && *pMemory) { free(*pMemory); *pMemory = nullptr; }
    }
};

class HostConnect : public IAddInDefBase {
public:
    std::string errors;   ///< тексти всіх AddError, по рядку
    bool ADDIN_API AddError(unsigned short wcode, const WCHAR_T* source,
                            const WCHAR_T* descr, long scode) override {
        printf("  [AddError] wcode=%u scode=%ld src=%s descr=%s\n",
               (unsigned)wcode, scode, wz2u8(source).c_str(), wz2u8(descr).c_str());
        errors += wz2u8(descr) + "\n";
        return true;
    }
    bool ADDIN_API Read(WCHAR_T* /*wszPropName*/, tVariant* /*pVal*/,
                        long* /*pErrCode*/, WCHAR_T** /*errDescriptor*/) override { return false; }
    bool ADDIN_API Write(WCHAR_T* /*wszPropName*/, tVariant* /*pVar*/) override { return true; }
    bool ADDIN_API RegisterProfileAs(WCHAR_T* /*wszProfileName*/) override { return true; }
    bool ADDIN_API SetEventBufferDepth(long /*lDepth*/) override { return true; }
    long ADDIN_API GetEventBufferDepth() override { return 0; }
    bool ADDIN_API ExternalEvent(WCHAR_T* /*wszSource*/, WCHAR_T* /*wszMessage*/,
                                 WCHAR_T* /*wszData*/) override { return true; }
    void ADDIN_API CleanEventBuffer() override {}
    bool ADDIN_API SetStatusLine(WCHAR_T* /*wszStatusLine*/) override { return true; }
    void ADDIN_API ResetStatusLine() override {}
};

// ========================================================================
// Тест-інфраструктура
// ========================================================================
static int g_failed = 0;
#define CHECK(c, n) do { \
    if (c) { std::printf("[PASS] %s\n", (n)); } \
    else   { std::printf("[FAIL] %s\n", (n)); ++g_failed; } \
} while (0)

// ========================================================================
// Журнал фасадів (#129): що з викликів БПО, паспортів і TestComponent видно у файлі на Trace.
// ========================================================================
using json = nlohmann::json;

/// Виклик методу за іменем 1С: аргументи - рядки й числа. texts - рядки, що лежать у параметрах після виклику.
struct Reply {
    bool ok = false;                  ///< результат - Істина
    long number = 0;                  ///< числовий результат
    std::vector<std::string> texts;
};

static Reply Invoke(IComponentBase* comp, const wchar_t* method, const std::vector<json>& args) {
    Reply reply;
    const long idx = comp->FindMethod(method);
    if (idx < 0) { std::printf("  немає методу %ls\n", method); ++g_failed; return reply; }
    std::vector<tVariant> p(args.empty() ? 1 : args.size());
    for (auto& v : p) tVarInit(&v);
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i].is_string()) {
            const std::wstring w = u8to16(args[i].get<std::string>());
            const size_t bytes = (w.size() + 1) * sizeof(wchar_t);
            p[i].vt = VTYPE_PWSTR;
            p[i].pwstrVal = (WCHAR_T*)malloc(bytes);
            memcpy(p[i].pwstrVal, w.c_str(), bytes);
            p[i].wstrLen = (uint32_t)w.size();
        } else {
            p[i].vt = VTYPE_R8;
            p[i].dblVal = args[i].get<double>();
        }
    }
    const auto text = [](tVariant& v) {
        std::string s;
        if (v.vt == VTYPE_PWSTR && v.pwstrVal) {
            s = u16to8(reinterpret_cast<const wchar_t*>(v.pwstrVal), v.wstrLen);
            free(v.pwstrVal);
            v.pwstrVal = nullptr;
        }
        return s;
    };
    tVariant ret; tVarInit(&ret);
    if (comp->HasRetVal(idx)) comp->CallAsFunc(idx, &ret, p.data(), (long)args.size());
    else comp->CallAsProc(idx, p.data(), (long)args.size());
    reply.ok = ret.vt == VTYPE_BOOL && ret.bVal;
    reply.number = ret.vt == VTYPE_I4 ? ret.lVal : 0;
    text(ret);
    for (size_t i = 0; i < args.size(); ++i) reply.texts.push_back(text(p[i]));
    return reply;
}

static std::string ReadFile(const std::wstring& path) {
    std::ifstream file(path.c_str(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

/// Останній у файлі рядок ev методу m класу cls; немає - порожній об'єкт, тож кожна перевірка має за чим впасти.
static json Last(const std::wstring& path, const char* ev, const char* m, const char* cls) {
    std::ifstream file(path.c_str(), std::ios::binary);
    json found = json::object();
    for (std::string line; std::getline(file, line);) {
        const json j = json::parse(line, nullptr, false);
        if (j.is_object() && j.value("ev", "") == ev && j.value("m", "") == m && j.value("cls", "") == cls) found = j;
    }
    return found;
}

static json At(const json& j, const char* pointer) {
    const json::json_pointer at(pointer);
    return j.contains(at) ? j.at(at) : json();
}

static bool Marked(const json& j, const char* pointer) {
    const json v = At(j, pointer);
    return v.is_object() && v.contains("~");
}

/// Чи є text у якомусь рядку чи назві поля розібраної події.
static bool HasText(const json& node, const std::string& text) {
    if (node.is_string()) return node.get_ref<const std::string&>().find(text) != std::string::npos;
    for (const auto& item : node.items()) {
        if (node.is_object() && item.key().find(text) != std::string::npos) return true;
        if (node.is_structured() && HasText(item.value(), text)) return true;
    }
    return false;
}

/// text немає ні в сирих байтах журналу, ні в розібраних подіях (там екранування знято).
static bool Absent(const std::string& raw, const std::string& text) {
    if (raw.find(text) != std::string::npos) return false;
    std::istringstream lines(raw);
    for (std::string line; std::getline(lines, line);) {
        const json j = json::parse(line, nullptr, false);
        if (!j.is_discarded() && HasText(j, text)) return false;
    }
    return true;
}

/// Текст для 1С без службових символів, якими позначають чужий фрагмент (U+FDD0, U+FDD1).
static bool NoMarks(const std::string& text) {
    return text.find("\xEF\xB7\x90") == std::string::npos && text.find("\xEF\xB7\x91") == std::string::npos;
}

static void TestJournal(GetClassObjectPtr create, DestroyObjectPtr destroy, HostConnect& conn, HostMemoryManager& mem,
                        LabelEmulator& emu) {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring dir = std::wstring(temp) + L"saj_label_MARK-dir_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring file = dir + L"\\journal.jsonl";
    const std::string path = w2u8(file);
    DeleteFileW(file.c_str());

    const auto make = [&](const wchar_t* name) {
        IComponentBase* c = nullptr;
        create(name, &c);
        if (c) { c->Init((void*)&conn); c->setMemManager((void*)&mem); }
        return c;
    };
    IComponentBase* printer = make(L"LabelPrinter");
    IComponentBase* test = make(L"AddInNative");
    IComponentBase* prro = make(L"SimplyPRRODriverInfo");
    IComponentBase* terminal = make(L"ECRPrivatBPO3004");
    CHECK(printer && test && prro && terminal, "журнал: об'єкти створено");
    if (!printer || !test || !prro || !terminal) return;
    conn.errors.clear();

    const auto last = [&](const char* ev, const char* m) { return Last(file, ev, m, "LabelPrinter"); };
    const auto set = [&](IComponentBase* c, const std::string& name, const json& value) {
        return Invoke(c, L"УстановитьПараметр", { name, value }).ok;
    };

    // ---- Подключить відкриває журнал сам ----
    set(printer, "EquipmentType", "ПринтерЭтикеток");
    set(printer, "TransportKind", "tcp");
    set(printer, "Host", "127.0.0.1");
    set(printer, "Port", (double)emu.Port());
    set(printer, "LogPath", path);
    set(printer, "LogLevel", "Trace");
    CHECK(ReadFile(file).empty(), "журнал: до Подключить файла немає");
    Reply connected = Invoke(printer, L"Подключить", { "" });
    const std::string id = connected.texts.empty() ? std::string() : connected.texts[0];
    CHECK(connected.ok && !id.empty(), "журнал: Подключить -> true");
    json ret = last("ret", "Connect");
    CHECK(At(ret, "/ok") == true && At(ret, "/args/DeviceID") == id && last("call", "Connect").empty(),
          "журнал: Подключить, що відкрив журнал, дає ret з args");

    // ---- Параметри й паспорт ----
    set(printer, "LogPath", path);
    json call = last("call", "SetParameter");
    CHECK(At(call, "/args/Name") == "LogPath" && At(call, "/args/Value/~0") == "path" && At(call, "/args/Value/ext") == ".jsonl",
          "журнал: LogPath - вид місця й розширення");
    set(printer, "PrinterName", "Принтер складу 2");
    CHECK(At(last("call", "SetParameter"), "/args/Value") == "Принтер складу 2", "журнал: ім'я черги видно");
    set(printer, "MARK-name", "MARK-value");
    call = last("call", "SetParameter");
    CHECK(Marked(call, "/args/Name") && Marked(call, "/args/Value"), "журнал: незнайомий параметр приховано з назвою");
    Invoke(printer, L"Подключить", { "" });
    CHECK(At(last("ret", "Connect"), "/out/DeviceID").is_string() && !last("call", "Connect").empty(),
          "журнал: повторний Подключить - call і ret з ИДУстройства");
    const std::string device = At(last("ret", "Connect"), "/out/DeviceID").is_string()
        ? At(last("ret", "Connect"), "/out/DeviceID").get<std::string>() : id;

    Invoke(printer, L"ПолучитьОписание", { "" });
    const json passport = At(last("ret", "GetDescription"), "/out/DriverDescription/xml/DriverDescription");
    CHECK(At(passport, "/@Name") == "Драйвер принтера этикеток (SimplyAddinConnect)"
          && At(passport, "/@EquipmentType") == "LabelPrinter" && At(passport, "/@DriverVersion").is_string()
          && At(passport, "/@Description").is_string() && At(passport, "/@LogIsEnabled") == "true"
          && At(passport, "/@LogPath/~0") == "path", "журнал: паспорт принтера - атрибути видно, шлях - вид місця");
    Invoke(printer, L"ПолучитьПараметры", { "" });
    CHECK(Marked(last("ret", "GetParameters"), "/out/DriverParameters"), "журнал: форма налаштувань - позначка");

    // ---- Друк: штрихкод, текст, картинка ----
    const std::string png = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";
    const std::string labels =
        "<Data><Formatting Width=\"60\" Height=\"40\">"
        "<Text FieldName=\"Name\" Left=\"1\" Top=\"1\" Width=\"55\" Height=\"10\" FontName=\"Arial\" FontSize=\"8\"/>"
        "<Text FieldName=\"Note\" Left=\"1\" Top=\"11\" Width=\"55\" Height=\"5\" Static=\"true\" Value=\"MARK-static\"/>"
        "<Barcode FieldName=\"Bar\" Type=\"EAN13\" Left=\"1\" Top=\"22\" Height=\"10\" PrintHRI=\"true\"/>"
        "<Image FieldName=\"Logo\" Left=\"40\" Top=\"22\" Width=\"10\" Height=\"10\" Static=\"true\" Value=\"" + png + "\"/>"
        "<UserData FieldName=\"Extra\" Value=\"MARK-user\"/>"
        "</Formatting><Labels><Label Quantity=\"2\">"
        "<Record FieldName=\"Name\" Value=\"MARK-text\"/>"
        "<Record FieldName=\"Bar\" Value=\"482000123456\"/>"
        "</Label></Labels></Data>";
    CHECK(Invoke(printer, L"ПечатьЭтикеток", { device, labels, "first" }).ok, "журнал: ПечатьЭтикеток -> true");
    call = last("call", "PrintLabels");
    const json formatting = At(call, "/args/LabelsTable/xml/Data/Formatting");
    const json label = At(call, "/args/LabelsTable/xml/Data/Labels/Label");
    CHECK(At(call, "/args/PackageStatus") == "first" && At(formatting, "/@Width") == "60" && At(formatting, "/@Height") == "40"
          && At(label, "/@Quantity") == "2" && At(formatting, "/Barcode/@Type") == "EAN13"
          && At(label, "/Record/0/@FieldName") == "Name", "журнал: розміри, кількість, тип і імена полів видно");
    CHECK(Marked(label, "/Record/0/@Value") && Marked(label, "/Record/1/@Value") && Marked(formatting, "/Image/@Value")
          && Marked(formatting, "/Text/1/@Value") && Marked(formatting, "/UserData/@Value"),
          "журнал: тексти, штрихкод і картинка - позначки");
    CHECK(At(last("ret", "PrintLabels"), "/ok") == true, "журнал: ret друку - ok");

    // ---- Чужий текст у помилці ----
    const std::string unsupported =
        "<Data><Formatting Width=\"60\" Height=\"40\">"
        "<Barcode FieldName=\"Bar\" Type=\"MARK-type\" Left=\"1\" Top=\"22\" Height=\"10\"/>"
        "</Formatting><Labels><Label Quantity=\"1\"><Record FieldName=\"Bar\" Value=\"MARK-bad\"/></Label></Labels></Data>";
    CHECK(!Invoke(printer, L"ПечатьЭтикеток", { device, unsupported, "first" }).ok, "журнал: непідтриманий штрихкод -> false");
    ret = last("ret", "PrintLabels");
    CHECK(At(ret, "/result") == false && At(ret, "/error/code") == "UNSUPPORTED_BARCODE" && Marked(ret, "/error/text"),
          "журнал: від помилки з чужим текстом лишається код");
    Reply error = Invoke(printer, L"ПолучитьОшибку", { "" });
    CHECK(error.number == 14 && error.texts[0].find("Тип штрихкоду не підтримується нативно: MARK-type") == 0
          && NoMarks(error.texts[0]), "журнал: 1С дістає повний текст без службових символів");
    ret = last("ret", "GetLastError");
    CHECK(At(ret, "/result") == 14 && Marked(ret, "/out/ErrorDescription") && !ret.contains("error"),
          "журнал: ПолучитьОшибку - код видно, текст - позначка, чужої помилки в ret немає");
    Invoke(printer, L"ИнициализацияПринтера", { device });
    ret = last("ret", "InitializePrinter");
    CHECK(At(ret, "/ok") == true && At(ret, "/result") == true && !ret.contains("error")
          && At(last("call", "InitializePrinter"), "/args/DeviceID") == device,
          "журнал: виклик після помилки її не несе");

    CHECK(!Invoke(printer, L"ПечатьЭтикеток", { device, "<Data MARK-xml", "first" }).ok, "журнал: битий XML -> false");
    ret = last("ret", "PrintLabels");
    CHECK(At(ret, "/error/code") == "BAD_INPUT"
          && At(ret, "/error/text") == "Помилка розбору XML LabelsTable: [приховано]"
          && Marked(last("call", "PrintLabels"), "/args/LabelsTable"), "журнал: битий XML - код, чужу частину тексту приховано");
    Invoke(printer, L"ПечатьЭтикеток", { "no-such-device", labels, "first" });
    error = Invoke(printer, L"ПолучитьОшибку", { "" });
    CHECK(error.texts[0] == "Невідомий ідентифікатор пристрою: no-such-device", "журнал: текст відмови для 1С незмінний");
    CHECK(Invoke(printer, L"ТестУстройства", { "", "" }).ok
          && Marked(last("ret", "EquipmentTest"), "/out/TestResult"), "журнал: РезультатТеста - позначка");

    // ---- TestComponent: порт і швидкість видно, текст - позначка ----
    Invoke(test, L"УстановитьТекст", { "MARK-settext" });
    Invoke(test, L"ПолучитьТекст", {});
    CHECK(Marked(Last(file, "call", "SetText", "AddInNative"), "/args/0")
          && Marked(Last(file, "ret", "GetText", "AddInNative"), "/result"), "журнал: текст TestComponent - позначка");
    Invoke(test, L"ОткрытьПорт", { "COM250", "9600" });
    call = Last(file, "call", "OpenPort", "AddInNative");
    CHECK(At(call, "/args/0") == "COM250" && At(call, "/args/1") == "9600"
          && At(Last(file, "ret", "OpenPort", "AddInNative"), "/result") == false, "журнал: порт, швидкість і результат видно");

    // ---- Робочий номер іншого вигляду: ні в args, ні в тексті повідомлень; 1С дістає його цілим ----
    for (const wchar_t* method : { L"ПроверитьСуществованиеПорта", L"ДоступенПорт", L"ЗакрытьПорт" })
        Invoke(test, method, { "MARK-port Іваненко" });
    Invoke(test, L"ОткрытьПорт", { "MARK-port Іваненко", "9600" });
    Invoke(test, L"ОткрытьПорт", { "4111 1111 1111 1111", "9600" });
    Invoke(test, L"ОткрытьПорт", { "COM251", "9600" });
    CHECK(conn.errors.find("MARK-port Іваненко") != std::string::npos
          && conn.errors.find("4111 1111 1111 1111") != std::string::npos, "журнал: порт у тексті помилки для 1С - цілий");
    IComponentBase* odd = make(L"LabelPrinter");
    CHECK(odd != nullptr, "журнал: другий принтер створено");
    if (odd) {
        set(odd, "EquipmentType", "ПринтерЭтикеток");
        for (const auto& [transport, name, value] : { std::tuple<const char*, const char*, const char*>
                 { "tcp", "Host", "MARK-host@x" }, { "tcp", "Host", "4111111111111111" },
                 { "spooler", "PrinterName", "MARK-queue@srv" }, { "spooler", "PrinterName", "5555 5555 5555 4444" },
                 { "spooler", "PrinterName", "Нема такої черги 77" } }) {
            set(odd, "TransportKind", transport);
            set(odd, name, value);
            const Reply test_ = Invoke(odd, L"ТестУстройства", { "", "" });
            const Reply why = Invoke(odd, L"ПолучитьОшибку", { "" });
            CHECK(!test_.ok && test_.texts[0].find(value) != std::string::npos && NoMarks(test_.texts[0])
                  && NoMarks(why.texts[0]), "журнал: РезультатТеста несе адресу цілою й без службових символів");
        }
        destroy(&odd);
    }

    // ---- SimplyPRRODriverInfo ----
    set(prro, "DriverVersion", "9.8.7.6");
    CHECK(At(Last(file, "call", "SetParameter", "SimplyPRRODriverInfo"), "/args/Value") == "9.8.7.6",
          "журнал: DriverVersion ПРРО видно");
    set(prro, "MARK-prro-name", "MARK-prro-value");
    call = Last(file, "call", "SetParameter", "SimplyPRRODriverInfo");
    CHECK(Marked(call, "/args/Name") && Marked(call, "/args/Value"), "журнал: інший параметр ПРРО приховано");
    {
        // Семипараметрова форма: параметри заповнені, щоб компонента не вважала їх пропущеними.
        Invoke(prro, L"ПолучитьОписание", { "", "", "", 2005.0, 0.0, 0.0, "" });
        const json out = At(Last(file, "ret", "GetDescription", "SimplyPRRODriverInfo"), "/out");
        CHECK(At(out, "/DriverDescription") == "simplyPRRO" && At(out, "/EquipmentType") == "ФискальныйРегистратор"
              && At(out, "/Description").is_string() && At(out, "/InterfaceRevision") == 3000,
              "журнал: паспорт ПРРО, семипараметрова форма");
        // Однопараметрова: пропущені параметри платформа бере з GetParamDefValue.
        const long idx = prro->FindMethod(L"ПолучитьОписание");
        tVariant p[7];
        for (auto& v : p) tVarInit(&v);
        for (long i = 1; i < 7; ++i) prro->GetParamDefValue(idx, i, &p[i]);
        tVariant r; tVarInit(&r);
        prro->CallAsFunc(idx, &r, p, 7);
        for (auto& v : p) if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
        const json xml = At(Last(file, "ret", "GetDescription", "SimplyPRRODriverInfo"),
                            "/out/DriverDescription/xml/DriverDescription");
        CHECK(At(xml, "/@Name") == "simplyPRRO" && At(xml, "/@DriverVersion") == "9.8.7.6"
              && At(xml, "/@Description").is_string(), "журнал: паспорт ПРРО, XML");
    }

    // ---- Фасад еквайрингу ----
    set(terminal, "Host", "10.0.0.7");
    CHECK(At(Last(file, "call", "SetParameter", "ECRPrivatBPO3004"), "/args/Value") == "10.0.0.7",
          "журнал: фасад еквайрингу - адресу термінала видно");
    set(terminal, "MARK-terminal-name", "MARK-terminal");
    call = Last(file, "call", "SetParameter", "ECRPrivatBPO3004");
    CHECK(Marked(call, "/args/Name") && Marked(call, "/args/Value"), "журнал: фасад еквайрингу - незнайомий параметр приховано");

    // ---- Адреса в тексті повідомлення: її називає невдале з'єднання ----
    {
        const DeadPort dead;
        set(printer, "Port", static_cast<double>(dead.Port()));
        CHECK(!Invoke(printer, L"ТестУстройства", { "", "" }).ok, "журнал: ТестУстройства без принтера -> false");
    }

    // ---- Увесь файл ----
    destroy(&printer);
    destroy(&test);
    destroy(&prro);
    destroy(&terminal);
    const std::string all = ReadFile(file);
    CHECK(!all.empty() && Absent(all, "MARK-") && Absent(all, "482000123456") && Absent(all, png.substr(0, 24)),
          "журнал: міток, штрихкоду й картинки у файлі немає");
    CHECK(all.find("COM251") != std::string::npos && all.find("127.0.0.1:") != std::string::npos,
          "журнал: порт і адреса дозволеного вигляду в тексті повідомлень видно");
    CHECK(all.find("Не вдалося відкрити принтер: Нема такої черги 77, код помилки") != std::string::npos,
          "журнал: черга дозволеного вигляду в тексті повідомлення видно");
    for (const char* hidden : { "Іваненко", "4111 1111 1111 1111", "4111111111111111", "5555 5555 5555 4444" })
        CHECK(Absent(all, hidden), (std::string("журнал: у файлі немає ") + hidden).c_str());
    CHECK(NoMarks(all) && NoMarks(conn.errors) && !conn.errors.empty(),
          "журнал: службових символів немає ні у файлі, ні в AddError");
    if (g_failed) std::printf("  журнал лишено для розбору: %s\n", path.c_str());
    else { DeleteFileW(file.c_str()); RemoveDirectoryW(dir.c_str()); }
}

/// Події обміну одного виду за порядком у файлі.
static std::vector<json> Exchange(const std::string& raw, const std::string& ev) {
    std::vector<json> found;
    std::istringstream lines(raw);
    for (std::string line; std::getline(lines, line);) {
        const json j = json::parse(line, nullptr, false);
        if (j.is_object() && j.value("ev", "") == ev) found.push_back(j);
    }
    return found;
}

// ========================================================================
// Обмін із принтером у журналі (#129 B3), рівень Info.
// ========================================================================
static void TestExchange(GetClassObjectPtr create, DestroyObjectPtr destroy, HostConnect& conn, HostMemoryManager& mem) {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring file = std::wstring(temp) + L"saj_label_exchange_" + std::to_wstring(GetCurrentProcessId()) + L".jsonl";
    DeleteFileW(file.c_str());

    const std::string barcode = "482000123456";
    const std::string labels =
        "<Data><Formatting Width=\"60\" Height=\"40\">"
        "<Text FieldName=\"Name\" Left=\"1\" Top=\"1\" Width=\"55\" Height=\"10\" FontName=\"Arial\" FontSize=\"8\"/>"
        "<Barcode FieldName=\"Bar\" Type=\"EAN13\" Left=\"1\" Top=\"22\" Height=\"10\" PrintHRI=\"true\"/>"
        "</Formatting><Labels><Label Quantity=\"1\"><Record FieldName=\"Name\" Value=\"MARK-text\"/>"
        "<Record FieldName=\"Bar\" Value=\"" + barcode + "\"/></Label></Labels></Data>";

    using Params = std::vector<std::pair<std::string, json>>;
    std::string id;
    const auto connect = [&](const Params& target, bool journal) {
        IComponentBase* c = nullptr;
        create(L"LabelPrinter", &c);
        c->Init((void*)&conn);
        c->setMemManager((void*)&mem);
        Params all{ { "EquipmentType", "ПринтерЭтикеток" } };
        all.insert(all.end(), target.begin(), target.end());
        if (journal) all.insert(all.end(), { { "LogPath", w2u8(file) }, { "LogLevel", "Info" } });
        for (const auto& [name, value] : all) Invoke(c, L"УстановитьПараметр", { name, value });
        id = Invoke(c, L"Подключить", { "" }).texts.at(0);
        return c;
    };
    const auto tcp = [](LabelEmulator& emu) {
        return Params{ { "TransportKind", "tcp" }, { "Host", "127.0.0.1" }, { "Port", (double)emu.Port() } };
    };
    const auto received = [](LabelEmulator& emu) {   // Send синхронний, а читання емулятора - ні
        std::string zpl;
        for (int i = 0; i < 100; ++i) {
            zpl = emu.LastZpl();
            if (zpl.size() > 3 && zpl.compare(zpl.size() - 3, 3, "^XZ") == 0) break;
            Sleep(20);
        }
        return zpl;
    };

    // ---- Друк без журналу й з ним; файл читаємо одразу після Отключить ----
    LabelEmulator plain, journaled;
    CHECK(plain.Start() && journaled.Start(), "обмін: емулятори стартували");
    IComponentBase* printer = connect(tcp(plain), false);
    CHECK(Invoke(printer, L"ПечатьЭтикеток", { id, labels, "first" }).ok, "обмін: друк без журналу -> true");
    destroy(&printer);

    printer = connect(tcp(journaled), true);
    const bool printed = Invoke(printer, L"ПечатьЭтикеток", { id, labels, "first" }).ok;
    Invoke(printer, L"Отключить", { id });
    const std::string raw = ReadFile(file);
    const std::string zpl = received(journaled);
    CHECK(printed && !zpl.empty() && zpl == received(plain), "обмін: байти друку ті самі, що без журналу");

    const auto connects = Exchange(raw, "connect"), sends = Exchange(raw, "tx"), closes = Exchange(raw, "close");
    CHECK(connects.size() == 1 && At(connects[0], "/addr") == "127.0.0.1" && At(connects[0], "/port") == journaled.Port()
          && At(connects[0], "/ms").is_number() && connects[0].contains("error") && connects[0]["error"].is_null(),
          "обмін: connect - адреса, порт, тривалість, успіх");
    const json commands = sends.size() == 1 ? At(sends[0], "/zpl") : json();
    bool barcodeSeen = false, rasterSeen = false, dataHidden = false;
    for (size_t i = 0; commands.is_array() && i < commands.size(); ++i) {
        barcodeSeen = barcodeSeen || (commands[i].is_string() && commands[i].get<std::string>().rfind("^BE", 0) == 0);
        rasterSeen = rasterSeen || At(commands[i], "/~0") == "raster";
        dataHidden = dataHidden || (commands[i] == "^FD" && i + 1 < commands.size() && At(commands[i + 1], "/len") == barcode.size());
    }
    CHECK(sends.size() == 1 && At(sends[0], "/len") == zpl.size() && barcodeSeen && rasterSeen && dataHidden,
          "обмін: tx - довжина, команди, розміри даних і растру");
    CHECK(closes.size() == 1 && At(closes[0], "/by") == "component" && Exchange(raw, "rx").empty(),
          "обмін: close у файлі одразу після Отключить, rx на успіх немає");
    CHECK(Absent(raw, barcode) && Absent(raw, "MARK-"), "обмін: тексту й штрихкоду етикетки у файлі немає");
    destroy(&printer);

    // ---- Знищення без Отключить ----
    DeleteFileW(file.c_str());
    printer = connect(tcp(journaled), true);
    Invoke(printer, L"ПечатьЭтикеток", { id, labels, "first" });
    destroy(&printer);
    std::vector<std::string> tail;
    {
        std::istringstream lines(ReadFile(file));
        for (std::string line; std::getline(lines, line);) {
            const json j = json::parse(line, nullptr, false);
            const std::string ev = j.value("ev", "");
            if (ev != "msg") tail.push_back(ev == "object" ? ev + " " + j.value("state", "") : ev);
        }
    }
    const std::vector<std::string> expected{ "connect", "tx", "close", "object done" };
    std::vector<std::string> exchange;
    for (const auto& ev : tail) if (ev != "call" && ev != "ret" && ev != "meta" && ev != "object live") exchange.push_back(ev);
    CHECK(exchange == expected && tail.back() == "object done", "обмін: знищення без Отключить - події стоять перед object done");

    // ---- Принтера немає: три спроби й Отключить ----
    DeleteFileW(file.c_str());
    printer = connect({ { "TransportKind", "spooler" }, { "PrinterName", "Нема такої черги 88" } }, true);
    int refused = 0;
    for (int i = 0; i < 3; ++i) refused += !Invoke(printer, L"ПечатьЭтикеток", { id, labels, "first" }).ok;
    Invoke(printer, L"Отключить", { id });
    const auto failures = Exchange(ReadFile(file), "connect");
    CHECK(refused == 3 && failures.size() == 2, "обмін: три невдалі спроби - два рядки connect");
    if (failures.size() == 2)
        CHECK(At(failures[0], "/addr") == "Нема такої черги 88" && At(failures[0], "/error").is_string()
              && !failures[0].contains("same") && failures[1]["error"] == failures[0]["error"]
              && failures[1].value("same", 0) == 1, "обмін: перший - як є, останній несе same = 1: пропущено одну");
    destroy(&printer);
    if (g_failed) std::printf("  журнал лишено для розбору: %s\n", w2u8(file).c_str());
    else DeleteFileW(file.c_str());
}

// ========================================================================
// Форма журналювання й попередження про пропущені поля (#129 B3).
// ========================================================================
static void TestFieldWarnings(GetClassObjectPtr create, DestroyObjectPtr destroy, HostConnect& conn, HostMemoryManager& mem) {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring file = std::wstring(temp) + L"saj_label_fields_" + std::to_wstring(GetCurrentProcessId()) + L".jsonl";
    DeleteFileW(file.c_str());
    LabelEmulator emu;
    CHECK(emu.Start(), "поля: емулятор стартував");
    IComponentBase* printer = nullptr;
    create(L"LabelPrinter", &printer);
    printer->Init((void*)&conn);
    printer->setMemManager((void*)&mem);

    // ---- Форма ----
    const Reply form = Invoke(printer, L"ПолучитьПараметры", { "" });
    const std::string xml = form.texts.empty() ? std::string() : form.texts[0];
    CHECK(xml.find("<Group Caption=\"Журналювання\"><Parameter Name=\"LogLevel\" Caption=\"Рівень деталізації\""
                   " TypeValue=\"String\" DefaultValue=\"Info\">") != std::string::npos
          && xml.find("<Item Value=\"Info\">Звичайний, з обміном</Item>") != std::string::npos
          && xml.find("<Item Value=\"Trace\">Повний, з кожним опитуванням</Item>") != std::string::npos
          && xml.find("<Parameter Name=\"LogPath\" Caption=\"Файл журналу (порожньо — журнал не ведеться)\""
                      " TypeValue=\"String\" DefaultValue=\"\"/></Group></Page></Settings>") != std::string::npos,
          "поля: форма принтера має LogLevel і LogPath");

    for (const auto& [name, value] : std::vector<std::pair<std::string, json>>{
             { "EquipmentType", "ПринтерЭтикеток" }, { "TransportKind", "tcp" }, { "Host", "127.0.0.1" },
             { "Port", (double)emu.Port() }, { "LogPath", w2u8(file) }, { "LogLevel", "Info" } })
        Invoke(printer, L"УстановитьПараметр", { name, value });
    const std::string id = Invoke(printer, L"Подключить", { "" }).texts.at(0);

    const auto label = [](const std::string& code, int quantity) {
        return "<Label Quantity=\"" + std::to_string(quantity) + "\"><Record FieldName=\"Name\" Value=\"\"/>"
               "<Record FieldName=\"Logo\" Value=\"AAAA\"/><Record FieldName=\"Code\" Value=\"" + code + "\"/></Label>";
    };
    const std::string first =
        "<Data><Formatting Width=\"60\" Height=\"40\">"
        "<Text FieldName=\"Name\" Left=\"1\" Top=\"1\" Width=\"55\" Height=\"8\" FontName=\"Arial\" FontSize=\"8\"/>"
        "<Text FieldName=\"Title\" Static=\"true\" Value=\"MARK-title\" Left=\"1\" Top=\"9\" Width=\"55\" Height=\"5\""
        " FontName=\"No Such Font\" FontSize=\"8\"/>"
        "<Text FieldName=\"Поле 1\" Left=\"1\" Top=\"14\" Width=\"55\" Height=\"5\" FontName=\"Arial\" FontSize=\"8\"/>"
        "<Image FieldName=\"Logo\" Left=\"40\" Top=\"28\" Width=\"8\" Height=\"8\"/>"
        "<Image FieldName=\"Photo\" Left=\"50\" Top=\"28\" Width=\"8\" Height=\"8\"/>"
        "<Barcode FieldName=\"Bar\" Type=\"EAN13\" Left=\"1\" Top=\"20\" Height=\"8\"/>"
        "<Barcode FieldName=\"Code\" Type=\"Code128\" Left=\"1\" Top=\"30\" Width=\"30\" Height=\"8\"/>"
        "</Formatting><Labels>" + label("12", 5) + label("12", 1) + "</Labels></Data>";
    const std::string failing = "<Data><Labels>" + label(std::string(60, 'Z'), 1) + "</Labels></Data>";
    const bool printed = Invoke(printer, L"ПечатьЭтикеток", { id, first, "first" }).ok;
    const bool refused = !Invoke(printer, L"ПечатьЭтикеток", { id, failing, "regular" }).ok;
    CHECK(printed && refused, "поля: пропущені поля друку не спиняють, задовгий штрихкод - спиняє");
    destroy(&printer);

    const std::string raw = ReadFile(file);
    std::vector<std::string> warnings, expected;
    bool rasterWarn = false;
    for (const json& msg : Exchange(raw, "msg")) {
        if (msg.value("lvl", "") != "warn") continue;
        rasterWarn = rasterWarn || msg.value("src", "") == "LabelRaster";
        const std::string text = msg.value("text", "");
        if (text.rfind("Пропущене поле", 0) == 0) warnings.push_back(text);
    }
    for (const char* count : { "2", "1" })   // перший виклик - дві етикетки (шість копій), другий - одна, невдала
        for (const char* line : { "текст Name - значення порожнє чи відсутнє",
                                  "текст Title - шрифту немає, текст не надруковано",
                                  "текст №3 [приховано] - значення порожнє чи відсутнє",
                                  "картинка Logo - картинка непридатна, не надрукована",
                                  "картинка Photo - значення порожнє чи відсутнє",
                                  "штрихкод Bar - значення порожнє чи відсутнє" })
            expected.push_back(std::string("Пропущене поле: ") + line + "; етикеток: " + count);
    std::sort(warnings.begin(), warnings.end());
    std::sort(expected.begin(), expected.end());
    CHECK(warnings == expected && !rasterWarn, "поля: один warn на (поле, причина) за виклик, з кількістю етикеток");
    CHECK(Absent(raw, "MARK-") && Absent(raw, "Поле 1"), "поля: значень і прихованого імені поля у файлі немає");
    if (g_failed) {
        for (const auto& w : warnings) std::printf("  %s\n", w.c_str());
        std::printf("  журнал лишено для розбору: %s\n", w2u8(file).c_str());
    } else DeleteFileW(file.c_str());
}

int main() {
    // %ls у діагностиці нижче конвертує wchar_t за LC_CTYPE: у дефолтній
    // локалі "C" кирилиця не конвертується й printf МОВЧКИ обриває рядок —
    // імена ненайдених методів просто зникали б зі звіту. LC_NUMERIC не чіпаємо.
    std::setlocale(LC_CTYPE, ".UTF-8");

    // 1) In-process емулятор ZPL-принтера на ефемерному порту.
    LabelEmulator emu;
    CHECK(emu.Start(), "L-p3: емулятор стартував");

    // 2) Завантажити ГОЛОВНУ DLL і створити компоненту LabelPrinter.
    std::wstring dllPath = std::wstring(L"" HOST_BIN_DIR) + L"/SimplyAddinConnectWin" ARCH_W L".dll";
    std::printf("  dllPath=%s\n", w2u8(dllPath).c_str());
    HMODULE h = LoadLibraryW(dllPath.c_str());
    CHECK(h != nullptr, "L-p3: DLL завантажено");
    if (!h) {
        std::printf("  LoadLibraryW err=%lu\n", GetLastError());
        std::printf("\nFAILED\n");
        return 1;
    }

    auto pGetClassObject = (GetClassObjectPtr)GetProcAddress(h, "GetClassObject");
    auto pDestroyObject  = (DestroyObjectPtr)GetProcAddress(h, "DestroyObject");
    CHECK(pGetClassObject != nullptr && pDestroyObject != nullptr, "L-p3: експорти GetClassObject/DestroyObject знайдено");
    if (!pGetClassObject || !pDestroyObject) { std::printf("\nFAILED\n"); return 1; }

    IComponentBase* comp = nullptr; // GetClassObject вимагає *pIntf == nullptr
    pGetClassObject(L"LabelPrinter", &comp);
    CHECK(comp != nullptr, "L-p3: компонента LabelPrinter створена через DLL");
    if (!comp) { std::printf("\nFAILED\n"); return 1; }

    // 3) Ініціалізація життєвого циклу точно як платформа 1С.
    HostConnect conn;
    HostMemoryManager mem;
    bool initOk = comp->Init((void*)&conn) && comp->setMemManager((void*)&mem);
    CHECK(initOk, "L-p3: Init + setMemManager");

    // Хелпери маршалінгу (за зразком ecr_native_host.cpp).
    auto setInStr = [](tVariant& v, const std::wstring& s) {
        tVarInit(&v);
        const size_t bytes = (s.size() + 1) * sizeof(wchar_t);
        v.vt = VTYPE_PWSTR;
        v.pwstrVal = (WCHAR_T*)malloc(bytes);
        memcpy(v.pwstrVal, s.c_str(), bytes);
        v.wstrLen = (uint32_t)s.size();
    };
    auto outStr = [](const tVariant& v) -> std::string {
        return (v.vt == VTYPE_PWSTR && v.pwstrVal)
            ? u16to8(reinterpret_cast<const wchar_t*>(v.pwstrVal), v.wstrLen)
            : std::string{};
    };
    // Виклик методу, усі аргументи якого — рядки; результат — BOOL.
    auto callBool = [&](long idx, const std::vector<std::string>& args) -> bool {
        std::vector<std::wstring> w;
        for (const auto& a : args) w.push_back(u8to16(a));
        std::vector<tVariant> p(args.empty() ? 1 : args.size());
        for (size_t i = 0; i < w.size(); ++i) setInStr(p[i], w[i]);
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(idx, &ret, p.data(), (long)w.size());
        for (auto& v : p) if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
        return ret.vt == VTYPE_BOOL && ret.bVal;
    };

    // 4) Ревізія — рівно 3004: за нею конфігурація обирає розкладку викликів.
    long idxRev = comp->FindMethod(L"ПолучитьРевизиюИнтерфейса");
    CHECK(idxRev >= 0, "L-p3: ПолучитьРевизиюИнтерфейса знайдено");
    if (idxRev >= 0) {
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(idxRev, &ret, nullptr, 0);
        long rev = (ret.vt == VTYPE_I4) ? ret.lVal : (long)ret.dblVal;
        CHECK(rev == 3004, "L-p3: ревізія інтерфейсу == 3004");
    }

    // 5) Усі імена контракту БПО зареєстровані під ТИМИ іменами, які кличе 1С.
    //    Тест кличе методи за іменами контракту, а не за довгими іменами з документа ІТС.
    {
        const wchar_t* contract[] = {
            L"ПолучитьРевизиюИнтерфейса", L"ПолучитьНомерВерсии", L"ПолучитьОписание",
            L"ПолучитьПараметры", L"УстановитьПараметр", L"Подключить", L"Отключить",
            L"ТестУстройства", L"ПолучитьОшибку", L"ПолучитьДополнительныеДействия",
            L"ВыполнитьДополнительноеДействие", L"ИнициализацияПринтера", L"ПечатьЭтикеток"
        };
        bool all = true;
        for (const wchar_t* n : contract)
            if (comp->FindMethod(n) < 0) { all = false; std::printf("  немає: %ls\n", n); }
        CHECK(all, "L-p3: усі імена контракту БПО зареєстровано");

        // Довгих імен за документом ІТС у компоненті бути не повинно: 1С їх не кличе,
        // а зареєстровані, вони маскували б помилку налаштування.
        const wchar_t* legacy[] = { L"ПодключитьОборудование", L"ПараметрыОборудования",
                                    L"ТестированиеОборудования", L"ОтключитьОборудование",
                                    L"УстановитьИнформациюПриложения" };
        bool none = true;
        for (const wchar_t* n : legacy)
            if (comp->FindMethod(n) >= 0) { none = false; std::printf("  лишилось: %ls\n", n); }
        CHECK(none, "L-p3: довгих імен за ІТС немає");
    }

    // 6) Паспорт і форма налаштувань.
    long idxDescr = comp->FindMethod(L"ПолучитьОписание");
    CHECK(idxDescr >= 0, "L-p3: ПолучитьОписание знайдено");
    if (idxDescr >= 0) {
        tVariant p; tVarInit(&p);
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(idxDescr, &ret, &p, 1);
        const std::string xml = outStr(p);
        if (p.vt == VTYPE_PWSTR && p.pwstrVal) free(p.pwstrVal);
        CHECK(xml.find("EquipmentType=\"LabelPrinter\"") != std::string::npos,
              "L-p3: паспорт оголошує EquipmentType=LabelPrinter");
    }
    long idxParams = comp->FindMethod(L"ПолучитьПараметры");
    CHECK(idxParams >= 0, "L-p3: ПолучитьПараметры знайдено");
    if (idxParams >= 0) {
        tVariant p; tVarInit(&p);
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(idxParams, &ret, &p, 1);
        const std::string xml = outStr(p);
        if (p.vt == VTYPE_PWSTR && p.pwstrVal) free(p.pwstrVal);
        // ⚠️ Корінь МАЄ бути Settings: з коренем Parameters форма БПО мовчки
        // лишається без жодного поля.
        CHECK(xml.find("<Settings>") != std::string::npos,
              "L-p3: форма налаштувань має кореневий вузол Settings");
    }

    // 7) УстановитьПараметр: тип обладнання приходить ІМЕНЕМ ЗНАЧЕННЯ ПЕРЕЛІКУ.
    long idxSetParam = comp->FindMethod(L"УстановитьПараметр");
    CHECK(idxSetParam >= 0, "L-p3: УстановитьПараметр знайдено");
    if (idxSetParam >= 0) {
        CHECK(callBool(idxSetParam, { "EquipmentType", "ПринтерЭтикеток" }),
              "L-p3: УстановитьПараметр(EquipmentType) прийнято");
        callBool(idxSetParam, { "TransportKind", "tcp" });
        callBool(idxSetParam, { "Host", "127.0.0.1" });

        // ⚠️ Port і DotsPerMm оголошені в формі як Number, тож 1С передає їх ЧИСЛОМ.
        // Пряме приведення VH до рядка на цьому кидає — саме на цьому горів
        // еквайринговий фасад.
        auto setNumber = [&](const char* name, double value) -> bool {
            std::wstring wName = u8to16(name);
            tVariant p[2];
            for (auto& v : p) tVarInit(&v);
            p[0].vt = VTYPE_PWSTR; p[0].pwstrVal = (WCHAR_T*)wName.c_str();
            p[0].wstrLen = (uint32_t)wName.size();
            p[1].vt = VTYPE_R8;    p[1].dblVal = value;
            tVariant ret; tVarInit(&ret);
            comp->CallAsFunc(idxSetParam, &ret, p, 2);
            return ret.vt == VTYPE_BOOL && ret.bVal;
        };
        CHECK(setNumber("Port", (double)emu.Port()),
              "L-p3: УстановитьПараметр приймає ЧИСЛОВЕ значення (Port)");
        CHECK(setNumber("DotsPerMm", 8.0),
              "L-p3: УстановитьПараметр приймає ЧИСЛОВЕ значення (DotsPerMm)");
        // Після параметрів: далі ТестУстройства доводить, що відхилений тип їх не зачепив (#138).
        CHECK(!callBool(idxSetParam, { "EquipmentType", "ЭквайринговыйТерминал" }),
              "L-p3: чужий тип обладнання відхилено");
    }

    // 8) ТестУстройства: реально відкриває канал до емулятора й закриває.
    long idxTest = comp->FindMethod(L"ТестУстройства");
    CHECK(idxTest >= 0, "L-p3: ТестУстройства знайдено");
    if (idxTest >= 0) {
        tVariant p[2];
        for (auto& v : p) tVarInit(&v);
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(idxTest, &ret, p, 2);
        const std::string text = outStr(p[0]);
        std::printf("  ТестУстройства: %s\n", text.c_str());
        CHECK(ret.vt == VTYPE_BOOL && ret.bVal, "L-p3: ТестУстройства -> true (емулятор досяжний)");
        CHECK(p[1].vt == VTYPE_BOOL && !p[1].bVal, "L-p3: АктивированДемоРежим == Ложь");
        CHECK(!text.empty(), "L-p3: РезультатТеста несе текст для адміністратора");
        if (p[0].vt == VTYPE_PWSTR && p[0].pwstrVal) free(p[0].pwstrVal);
    }

    // 9) Подключить: параметрів не приймає, ИДУстройства — OUT.
    std::string deviceId;
    long idxConnect = comp->FindMethod(L"Подключить");
    CHECK(idxConnect >= 0, "L-p3: Подключить знайдено");
    if (idxConnect >= 0) {
        tVariant p; tVarInit(&p);
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(idxConnect, &ret, &p, 1);
        if (p.vt == VTYPE_PWSTR && p.pwstrVal) {
            deviceId = u16to8(reinterpret_cast<const wchar_t*>(p.pwstrVal), p.wstrLen);
            free(p.pwstrVal);
        }
        CHECK(ret.vt == VTYPE_BOOL && ret.bVal, "L-p3: Подключить -> true");
        CHECK(!deviceId.empty(), "L-p3: ИДУстройства повернуто в OUT");
        std::printf("  DeviceID=%s\n", deviceId.c_str());
    }

    // 10) ИнициализацияПринтера + ПечатьЭтикеток проти емулятора.
    if (!deviceId.empty()) {
        long idxInit = comp->FindMethod(L"ИнициализацияПринтера");
        CHECK(idxInit >= 0 && callBool(idxInit, { deviceId }),
              "L-p3: ИнициализацияПринтера -> true");

        long idxPrint = comp->FindMethod(L"ПечатьЭтикеток");
        CHECK(idxPrint >= 0, "L-p3: ПечатьЭтикеток знайдено");
        if (idxPrint >= 0) {
            const char* labelsXml =
                "<?xml version=\"1.0\"?><Data>"
                "<Formatting Width=\"60\" Height=\"40\">"
                "<Text FieldName=\"Name\" Left=\"1\" Top=\"1\" Width=\"55\" Height=\"10\" FontName=\"Arial\" FontSize=\"8\"/>"
                "<Barcode FieldName=\"Bar\" Type=\"EAN13\" Left=\"1\" Top=\"22\" Height=\"10\" PrintHRI=\"true\" FontSize=\"8\"/>"
                "</Formatting>"
                "<Labels>"
                "<Label Quantity=\"2\">"
                "<Record FieldName=\"Name\" Value=\"Блокнот\"/>"
                "<Record FieldName=\"Bar\" Value=\"4008110271538\"/>"
                "</Label>"
                "</Labels></Data>";
            CHECK(callBool(idxPrint, { deviceId, labelsXml, "first" }),
                  "L-p3: ПечатьЭтикеток -> true");

            // Дочекатися, поки емулятор прийме ZPL із сокета. Чекаємо саме на ^BE,
            // а не на ^XA/^XZ: Send синхронний, а recv — ні, і перед етикеткою в
            // потік уже пішов ЦІЛИЙ кадр ИнициализацияПринтера (^XA…^XZ). Тобто
            // і ^XA, і ^XZ у буфері з'являються ЗАДОВГО до штрихкоду — очікування
            // по них давало плаваючий FAIL на перевірці ^BE (спіймано на x86).
            std::string zpl;
            for (int i = 0; i < 50; ++i) {
                zpl = emu.LastZpl();
                if (zpl.find("^BE") != std::string::npos) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            CHECK(zpl.find("^XA") != std::string::npos, "L-p3: емулятор отримав ZPL із ^XA");
            CHECK(zpl.find("^BE") != std::string::npos, "L-p3: емулятор отримав нативний EAN13 ^BE");

            // 11) Навмисна помилка: чужий ИДУстройства має дати відмову з кодом і описом.
            CHECK(!callBool(idxPrint, { "no-such-device", labelsXml, "first" }),
                  "L-p3: ПечатьЭтикеток із чужим ИДУстройства відхилено");
            long idxErr = comp->FindMethod(L"ПолучитьОшибку");
            CHECK(idxErr >= 0, "L-p3: ПолучитьОшибку знайдено");
            if (idxErr >= 0) {
                tVariant ep; tVarInit(&ep);
                tVariant eret; tVarInit(&eret);
                comp->CallAsFunc(idxErr, &eret, &ep, 1);
                long code = (eret.vt == VTYPE_I4) ? eret.lVal : (long)eret.dblVal;
                const std::string desc = outStr(ep);
                if (ep.vt == VTYPE_PWSTR && ep.pwstrVal) free(ep.pwstrVal);
                std::printf("  ПолучитьОшибку: code=%ld desc=%s\n", code, desc.c_str());
                CHECK(code != 0 && !desc.empty(), "L-p3: ПолучитьОшибку дає код і опис");
            }
        }
    }

    // 12) Прибирання.
    long idxDisc = comp->FindMethod(L"Отключить");
    if (idxDisc >= 0 && !deviceId.empty())
        CHECK(callBool(idxDisc, { deviceId }), "L-p3: Отключить -> true");

    // 13) Порожній Host при tcp — це НЕЗАПОВНЕНИЙ ПАРАМЕТР, а не недоступний
    //     принтер. Адміністратор має побачити BAD_INPUT (12) з назвою параметра,
    //     інакше він шукатиме несправність у мережі замість форми налаштувань.
    if (idxSetParam >= 0 && idxConnect >= 0) {
        // Host не передано зовсім: нова передача (EquipmentType) не бере його з попередньої (#138).
        callBool(idxSetParam, { "EquipmentType", "ПринтерЭтикеток" });
        callBool(idxSetParam, { "TransportKind", "tcp" });
        tVariant p; tVarInit(&p);
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(idxConnect, &ret, &p, 1);
        if (p.vt == VTYPE_PWSTR && p.pwstrVal) free(p.pwstrVal);
        CHECK(!(ret.vt == VTYPE_BOOL && ret.bVal),
              "L-p3: Подключить із порожнім Host відхилено");

        long idxErrBad = comp->FindMethod(L"ПолучитьОшибку");
        if (idxErrBad >= 0) {
            tVariant ep; tVarInit(&ep);
            tVariant eret; tVarInit(&eret);
            comp->CallAsFunc(idxErrBad, &eret, &ep, 1);
            long code = (eret.vt == VTYPE_I4) ? eret.lVal : (long)eret.dblVal;
            const std::string desc = outStr(ep);
            if (ep.vt == VTYPE_PWSTR && ep.pwstrVal) free(ep.pwstrVal);
            std::printf("  порожній Host: code=%ld desc=%s\n", code, desc.c_str());
            CHECK(code == 12, "L-p3: порожній Host дає код BAD_INPUT (12), а не транспортну помилку");
            CHECK(desc.find("Host") != std::string::npos,
                  "L-p3: опис помилки називає незаповнений параметр");
        }
    }

    pDestroyObject(&comp);

    // 7) SimplyPRRODriverInfo (#38) — паспорт драйвера ПРРО для картки драйвера 1С. Тут, бо цей
    //    харнес і так перевіряє контракт БПО через головну DLL без UAPKI. Перевіряється ЄДИНЕ
    //    неочевидне: дві форми ПолучитьОписание під одним іменем. Пропущені в 1С параметри
    //    платформа бере з GetParamDefValue компоненти — і лише коли там СПРАВЖНЄ значення:
    //    порожнє (VTYPE_EMPTY) вона читає як «немає» і кидає «Недостаточно фактических
    //    параметров» (виміряно на BAS УНФ 2.0.1.3, 8.3.27.2342). Тест емулює саме це: бере
    //    значення з GetParamDefValue і перевіряє, що воно не порожнє.
    {
        IComponentBase* info = nullptr;
        pGetClassObject(L"SimplyPRRODriverInfo", &info);
        CHECK(info != nullptr, "#38: компонента SimplyPRRODriverInfo створена через DLL");
        if (info) {
            CHECK(info->Init((void*)&conn) && info->setMemManager((void*)&mem), "#38: Init + setMemManager");
            auto freeStr = [](tVariant& v) { if (v.vt == VTYPE_PWSTR && v.pwstrVal) { free(v.pwstrVal); v.pwstrVal = nullptr; } };
            auto version = [&]() -> std::string {
                tVariant ret; tVarInit(&ret);
                info->CallAsFunc(info->FindMethod(L"ПолучитьНомерВерсии"), &ret, nullptr, 0);
                std::string s = outStr(ret); freeStr(ret); return s;
            };
            const long idxD = info->FindMethod(L"ПолучитьОписание");
            CHECK(idxD >= 0 && info->GetNParams(idxD) == 7, "#38: ПолучитьОписание має 7 параметрів");

            // Однопараметрова форма: ПолучитьОписание(ОписаниеДрайвераXML) — [0] = XML.
            // Параметри 1..6 — як платформа: з GetParamDefValue.
            tVariant p[7];
            for (auto& v : p) tVarInit(&v);
            bool allDefaults = true;
            for (long i = 1; i < 7; ++i) {
                if (!info->GetParamDefValue(idxD, i, &p[i]) || p[i].vt == VTYPE_EMPTY) allDefaults = false;
            }
            CHECK(allDefaults, "#38: параметри 2..7 мають справжні значення за замовчуванням (інакше 1С не прийме пропуск)");
            tVariant ret; tVarInit(&ret);
            info->CallAsFunc(idxD, &ret, p, 7);
            const std::string xml = outStr(p[0]);
            for (auto& v : p) freeStr(v);
            std::printf("  1-форма [0]: %s\n", xml.c_str());
            CHECK(ret.vt == VTYPE_BOOL && ret.bVal, "#38: 1-форма повертає Истина");
            CHECK(xml.rfind("<?", 0) == 0, "#38: 1-форма — [0] починається з \"<?\" (так БПО розпізнає XML)");
            CHECK(xml.find(u8"EquipmentType=\"ФискальныйРегистратор\"") != std::string::npos,
                  "#38: EquipmentType=ФискальныйРегистратор");
            CHECK(xml.find("IntegrationComponentVersion=\"\"") != std::string::npos,
                  "#38/#37: IntegrationComponentVersion порожній");
            CHECK(xml.find("DriverVersion=\"" + version() + "\"") != std::string::npos,
                  "#38: DriverVersion у XML = ПолучитьНомерВерсии");

            // Семипараметрова форма — ті значення, які передає картка ua перед викликом.
            for (auto& v : p) tVarInit(&v);
            setInStr(p[0], L""); setInStr(p[1], L""); setInStr(p[2], L"");
            p[3].vt = VTYPE_I4; p[3].lVal = 2005;
            p[4].vt = VTYPE_BOOL; p[4].bVal = false;
            p[5].vt = VTYPE_BOOL; p[5].bVal = false;
            setInStr(p[6], L"");
            tVarInit(&ret);
            info->CallAsFunc(idxD, &ret, p, 7);
            const std::string n0 = outStr(p[0]), n2 = outStr(p[2]);
            const long rev = (p[3].vt == VTYPE_I4) ? p[3].lVal : -1;
            const bool integ = p[4].vt == VTYPE_BOOL && p[4].bVal;
            const bool mainInst = p[5].vt == VTYPE_BOOL && p[5].bVal;
            for (auto& v : p) freeStr(v);
            std::printf("  7-форма: [0]=%s [2]=%s [3]=%ld [4]=%d [5]=%d\n", n0.c_str(), n2.c_str(), rev, integ, mainInst);
            CHECK(n0 == "simplyPRRO", "#38: 7-форма — [0] = Наименование, а не XML");
            CHECK(n2 == u8"ФискальныйРегистратор", "#38: 7-форма — [2] = ТипОборудования");
            CHECK(rev == 3000, "#38: 7-форма — [3] = ревізія 3000");
            CHECK(!integ && mainInst, "#38: 7-форма — ИнтеграционныйКомпонент=Ложь, ОсновнойДрайверУстановлен=Истина");

            // Версію задає 1С (драйвер ПРРО — код розширення, а не компонента).
            const long idxSet = info->FindMethod(L"УстановитьПараметр");
            tVariant sp[2];
            setInStr(sp[0], L"DriverVersion"); setInStr(sp[1], L"1.2.3.4");
            tVarInit(&ret);
            info->CallAsFunc(idxSet, &ret, sp, 2);   // callBool кличе comp, а не info
            freeStr(sp[0]); freeStr(sp[1]);
            CHECK(idxSet >= 0 && ret.vt == VTYPE_BOOL && ret.bVal, "#38: УстановитьПараметр(DriverVersion)");
            CHECK(version() == "1.2.3.4", "#38: ПолучитьНомерВерсии віддає задану 1С версію");
            pDestroyObject(&info);
        }
    }

    TestJournal(pGetClassObject, pDestroyObject, conn, mem, emu);   // останніми: журнал один на процес
    TestExchange(pGetClassObject, pDestroyObject, conn, mem);
    TestFieldWarnings(pGetClassObject, pDestroyObject, conn, mem);

    FreeLibrary(h);
    emu.Stop();

    std::printf(g_failed ? "\nFAILED: %d\n" : "\nOK\n", g_failed);
    return g_failed ? 1 : 0;
}

#endif // _WIN32
