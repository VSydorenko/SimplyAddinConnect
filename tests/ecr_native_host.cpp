//
// @file tests/ecr_native_host.cpp
// @brief L3-харнес компоненти ECRPrivatJSON поверх ГОЛОВНОЇ DLL.
//        Емулює платформу 1С: вантажить головну DLL через LoadLibraryW,
//        отримує IComponentBase через експорт GetClassObject, надає власні
//        IAddInDefBase та IMemoryManager і викликає методи "Подключить"/"Оплата"
//        точно так, як платформа (маршалінг tVariant VTYPE_PWSTR у параметрах і
//        в результаті). Термінал емулюється in-process TerminalEmulator-ом.
//        Драйвер/крипто-ядро НЕ лінкуються — усе працює через головну DLL.
//
// Це окремий консольний exe; PCH головного проєкту НЕ підключається, дозволено printf.
//

#ifndef _WIN32

#include <cstdio>
int main() {
    printf("ecr_native_host: Windows only\n");
    return 0;
}

#else // _WIN32

#include <windows.h>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <atomic>
#include <fstream>
#include <iterator>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

#include <nlohmann/json.hpp>

// SDK 1С (include/). types.h визначає WCHAR_T=wchar_t та ADDIN_API=__stdcall
// лише коли задано _WINDOWS — його задає CMake для цієї цілі (див. CMakeLists).
// GetClassObjectPtr/DestroyObjectPtr оголошені у ComponentBase.h — НЕ переоголошуємо.
#include "ComponentBase.h"
#include "AddInDefBase.h"
#include "IMemoryManager.h"

#include "support/TerminalEmulator.h"

using nlohmann::json;

// --- Архітектурний суфікс імен DLL (як у native_host.cpp) ---------------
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
// Конвертації рядків UTF-8 <-> UTF-16 (дослівно за native_host.cpp)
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
// (дослівно за native_host.cpp — malloc/free, щоб коректно звільнити
//  ret.pwstrVal, який головна DLL виділяє нашим менеджером)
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
    bool ADDIN_API AddError(unsigned short wcode, const WCHAR_T* source,
                            const WCHAR_T* descr, long scode) override {
        printf("  [AddError] wcode=%u scode=%ld src=%s descr=%s\n",
               (unsigned)wcode, scode, wz2u8(source).c_str(), wz2u8(descr).c_str());
        lastReported = wz2u8(descr);
        return true;
    }
    std::string lastReported;   ///< останній REPORT_ERROR: той самий рядок іде в журнал
    bool ADDIN_API Read(WCHAR_T* /*wszPropName*/, tVariant* /*pVal*/,
                        long* /*pErrCode*/, WCHAR_T** /*errDescriptor*/) override { return false; }
    bool ADDIN_API Write(WCHAR_T* /*wszPropName*/, tVariant* /*pVar*/) override { return true; }
    bool ADDIN_API RegisterProfileAs(WCHAR_T* /*wszProfileName*/) override { return true; }
    bool ADDIN_API SetEventBufferDepth(long /*lDepth*/) override { return true; }
    long ADDIN_API GetEventBufferDepth() override { return 0; }
    bool ADDIN_API ExternalEvent(WCHAR_T* /*wszSource*/, WCHAR_T* wszMessage, WCHAR_T* wszData) override {
        if (wz2u8(wszMessage) != "result") return true;
        std::lock_guard<std::mutex> lk(eventMutex);   // подію шле робочий потік
        resultEvents.push_back(wz2u8(wszData));
        return true;
    }
    std::mutex               eventMutex;
    std::vector<std::string> resultEvents;   ///< дані подій result прямого класу
    void ADDIN_API CleanEventBuffer() override {}
    bool ADDIN_API SetStatusLine(WCHAR_T* /*wszStatusLine*/) override { return true; }
    void ADDIN_API ResetStatusLine() override {}
};

// ========================================================================
// Тест-інфраструктура
// ========================================================================
static std::atomic<int> g_failed{ 0 };   // сценарії SSI йдуть паралельно
// Термінал без getMaskList: емулятор відповідає methodNotImplemented (гілка контракту «Истина + порожній номер»).
static std::atomic<bool> g_maskListUnsupported{ false };
#define CHECK(c, n) do { \
    if (c) { std::printf("[PASS] %s\n", (n)); } \
    else   { std::printf("[FAIL] %s\n", (n)); ++g_failed; } \
} while (0)

// Виклик методу-функції: усі параметри — рядки (VTYPE_PWSTR); результат
// повертається у ret (VTYPE_BOOL або VTYPE_PWSTR). retStr/retBool — вихідні.
static bool callFunc(IComponentBase* comp, long idx,
                     const std::vector<std::string>& args,
                     bool& retBool, std::string& retStr, bool& gotStr) {
    std::vector<std::wstring> wargs;
    wargs.reserve(args.size());
    for (const auto& a : args) wargs.push_back(u8to16(a));

    std::vector<tVariant> params(args.empty() ? 1 : args.size());
    for (size_t i = 0; i < wargs.size(); ++i) {
        tVarInit(&params[i]);
        params[i].vt       = VTYPE_PWSTR;
        params[i].pwstrVal = (WCHAR_T*)wargs[i].c_str();
        params[i].wstrLen  = (uint32_t)wargs[i].size();
    }

    tVariant ret;
    tVarInit(&ret);
    bool ok = comp->CallAsFunc(idx, &ret, params.data(), (long)wargs.size());

    retBool = false;
    retStr.clear();
    gotStr = false;
    if (ret.vt == VTYPE_PWSTR && ret.pwstrVal) {
        retStr = u16to8(reinterpret_cast<const wchar_t*>(ret.pwstrVal), ret.wstrLen);
        gotStr = true;
        free(ret.pwstrVal); // виділено нашим HostMemoryManager через malloc
    } else if (ret.vt == VTYPE_BOOL) {
        retBool = ret.bVal;
    }
    return ok;
}

// ==================== вихідні реквізити повернення й скасування (ADR-0017) ====================
// Крізь DLL, на обох ревізіях: позиції трьох вхідних параметрів, пріоритет і одноразовість сеттера.
// ПриватБанк на дріт кладе лише rrn, тож позиції НомерЧека й КодАвторизации доводить СУПЕРЕЧНІСТЬ:
// чуже значення в сеттері дає 12 лише тоді, коли фасад прочитав саме цей параметр.
static void TestOriginalRef(GetClassObjectPtr getClass, DestroyObjectPtr destroy, TerminalEmulator& emu, int rev) {
    const std::string tag = "L3-ref" + std::to_string(rev) + ": ";
    auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };

    std::mutex m; int refunds = 0; std::string wireRrn;
    emu.OnRequest("Refund", [&](const json& q) {
        std::lock_guard<std::mutex> lk(m);
        ++refunds;
        wireRrn = q.contains("params") ? q["params"].value("rrn", std::string{}) : std::string{};
        return std::string(R"({"method":"Refund","params":{"responseCode":"0000","invoiceNumber":"78","rrn":"9","amount":"1.00"},"error":false})");
    });
    emu.OnRequest("Purchase", [](const json&) {
        return std::string(R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"77","amount":"1.00"},"error":false})");
    });
    auto wire = [&] { std::lock_guard<std::mutex> lk(m); return std::make_pair(refunds, wireRrn); };

    IComponentBase* bpo = nullptr;
    getClass(rev == 3004 ? L"ECRPrivatBPO3004" : L"ECRPrivatBPO4000", &bpo);
    if (!bpo) { check(false, "компонента створена"); return; }
    HostConnect conn; HostMemoryManager mem;
    bpo->Init((void*)&conn);
    bpo->setMemManager((void*)&mem);

    auto call = [&](const wchar_t* name, const std::vector<std::string>& args) {
        bool rb = false; std::string rs; bool gs = false;
        callFunc(bpo, bpo->FindMethod(name), args, rb, rs, gs);
        return rb;
    };
    call(L"SetParameter", { "EquipmentType", "ЭквайринговыйТерминал" });
    call(L"SetParameter", { "TransportKind", "tcp" });
    call(L"SetParameter", { "Host", "127.0.0.1" });
    call(L"SetParameter", { "Port", std::to_string(emu.Port()) });
    std::string id;
    {
        tVariant p, ret; tVarInit(&p); tVarInit(&ret);
        bpo->CallAsFunc(bpo->FindMethod(L"Connect"), &ret, &p, 1);
        if (p.vt == VTYPE_PWSTR && p.pwstrVal) {
            id = u16to8(reinterpret_cast<const wchar_t*>(p.pwstrVal), p.wstrLen);
            free(p.pwstrVal);
        }
        check(ret.vt == VTYPE_BOOL && ret.bVal && !id.empty(), "Подключить");
    }
    // Кириличне ім'я: /utf-8 під контролем.
    check(bpo->FindMethod(L"УстановитьРеквизитыИсходнойОперации") >= 0, "сеттер зареєстровано");

    enum Kind { Pay, Refund, Void };
    // Платіжний метод за розкладкою ревізії; повертає Булево методу.
    auto cmd = [&](Kind k, const std::string& dev, const std::string& receipt, const std::string& rrn, const std::string& auth) {
        const wchar_t* name = k == Pay ? L"PayByPaymentCard" : k == Refund ? L"ReturnPaymentByPaymentCard" : L"CancelPaymentByPaymentCard";
        const int n = rev == 3004 ? 7 : k == Void ? 10 : 9;
        const int amount = rev == 3004 ? 2 : 3;
        const int first = rev == 3004 ? 3 : k == Void ? 6 : 5;   // НомерЧека; далі RRN і код авторизації
        tVariant p[10];
        for (auto& v : p) tVarInit(&v);
        auto put = [&](int i, const std::string& s) {
            if (s.empty()) return;                               // як 1С: незаповнений параметр - VTYPE_EMPTY
            const std::wstring w = u8to16(s);
            p[i].vt = VTYPE_PWSTR;
            p[i].pwstrVal = (WCHAR_T*)malloc((w.size() + 1) * sizeof(wchar_t));
            memcpy(p[i].pwstrVal, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
            p[i].wstrLen = (uint32_t)w.size();
        };
        put(0, dev); put(first, receipt); put(first + 1, rrn); put(first + 2, auth);
        p[amount].vt = VTYPE_R8; p[amount].dblVal = 1.00;
        tVariant ret; tVarInit(&ret);
        bpo->CallAsFunc(bpo->FindMethod(name), &ret, p, n);
        for (auto& v : p) if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
        return ret.vt == VTYPE_BOOL && ret.bVal;
    };
    auto lastError = [&] {
        tVariant ep, eret; tVarInit(&ep); tVarInit(&eret);
        bpo->CallAsFunc(bpo->FindMethod(L"GetLastError"), &eret, &ep, 1);
        if (ep.vt == VTYPE_PWSTR && ep.pwstrVal) free(ep.pwstrVal);
        return eret.vt == VTYPE_I4 ? (long)eret.lVal : -100L;
    };
    auto set = [&](const std::string& j) { return call(L"SetOriginalRef", { j }); };

    for (Kind k : { Refund, Void }) {
        const std::string what = k == Refund ? "повернення" : "скасування";
        // Параметр БПО порожній - RRN дає сеттер.
        check(set(R"({"rrn":"R-SET","approvalCode":"A1","invoiceNumber":"000077"})"), what + ": сеттер прийняв JSON");
        check(cmd(k, id, "", "", "") && wire().second == "R-SET", what + ": порожній RRN узято із сеттера");
        // Одноразовість: друга команда без сеттера лишається без RRN.
        int before = wire().first;
        if (k == Void)
            check(!cmd(k, id, "", "", "") && lastError() == 12 && wire().first == before,
                  what + ": сеттер одноразовий; порожній RRN -> 12, на дроті нічого");
        else   // повернення без RRN протокол не забороняє: іде на дріт, але вже без значення сеттера
            check(cmd(k, id, "", "", "") && wire().second.empty(), what + ": сеттер одноразовий");
        // Однакові значення в обох джерелах - не суперечність.
        set(R"({"rrn":"R1","approvalCode":"A1","invoiceNumber":"77"})");
        check(cmd(k, id, "77", "R1", "A1") && wire().second == "R1", what + ": однакові реквізити проходять");
        // Кожен параметр читається зі своєї позиції: розбіжність в одному полі -> 12, на дроті нічого.
        for (const char* j : { R"({"rrn":"X"})", R"({"approvalCode":"X"})", R"({"invoiceNumber":"X"})" }) {
            set(j);
            before = wire().first;
            check(!cmd(k, id, "77", "R1", "A1") && lastError() == 12 && wire().first == before,
                  what + ": суперечність " + j + " -> 12, на дроті нічого");
        }
        // Команда, відбита CheckDeviceId, сеттер спалює: до чужої команди він не доживає.
        set(R"({"rrn":"STALE"})");
        check(!cmd(k, "НЕ-ТОЙ", "", "", "") && lastError() == 1, what + ": чужий ИДУстройства відбито");
        check(cmd(k, id, "", "R1", "") && wire().second == "R1", what + ": відбита команда сеттер спалила");
    }
    // Оплата теж спалює.
    set(R"({"rrn":"STALE"})");
    check(cmd(Pay, id, "", "", ""), "оплата проходить");
    check(cmd(Refund, id, "", "R1", "") && wire().second == "R1", "оплата сеттер спалила");
    // Непридатний JSON: Ложь, попереднє значення скинуто, lastError не змінено.
    set(R"({"rrn":"STALE"})");
    check(lastError() == 0 && !set("{не json") && !set(R"({"invoiceNumber":77})") && lastError() == 0,
          "непридатний JSON -> Ложь, lastError не чіпає");
    check(!cmd(Refund, id, "", "R1", "") && lastError() == 12, "після Ложь сеттера власний RRN команди не рятує");
    // Ложь на непорожній рядок - реквізити передавали: повернення пішло б на дріт без них. Порожній рядок лише скидає.
    for (const char* j : { "{не json", R"({"rrn":555})", "", " " }) {
        set(R"({"rrn":"STALE"})");
        const bool blank = std::string(j).find_first_not_of(' ') == std::string::npos;
        const int was = wire().first;
        const bool accepted = set(j);
        const bool done = cmd(Refund, id, "", "", "");
        check(!accepted && done == blank && lastError() == (blank ? 0 : 12)
                  && wire().first == was + (blank ? 1 : 0) && (!blank || wire().second.empty()),
              std::string("повернення без RRN після «") + j + (blank ? "» іде на дріт" : "» -> 12, на дроті нічого"));
    }
    set("{не json");
    check(cmd(Pay, id, "", "", "") && cmd(Refund, id, "", "R1", ""), "оплату непридатний JSON не зупиняє, а значення вона спалює");
    // Асинхронне повернення: суперечність до дроту.
    set(R"({"rrn":"X"})");
    const int before = wire().first;
    tVariant refund[2], started; tVarInit(&refund[0]); tVarInit(&refund[1]); tVarInit(&started);
    refund[0].vt = VTYPE_R8; refund[0].dblVal = 1.00;
    const std::wstring r1 = u8to16("R1");
    refund[1].vt = VTYPE_PWSTR;
    refund[1].pwstrVal = (WCHAR_T*)malloc((r1.size() + 1) * sizeof(wchar_t));
    memcpy(refund[1].pwstrVal, r1.c_str(), (r1.size() + 1) * sizeof(wchar_t));
    refund[1].wstrLen = (uint32_t)r1.size();
    bpo->CallAsFunc(bpo->FindMethod(L"StartRefund"), &started, refund, 2);
    if (refund[1].vt == VTYPE_PWSTR && refund[1].pwstrVal) free(refund[1].pwstrVal);
    check(!(started.vt == VTYPE_BOOL && started.bVal) && lastError() == 12 && wire().first == before,
          "НачатьВозврат: суперечність -> 12, на дроті нічого");

    // Порожній (VTYPE_EMPTY) параметр не сміє відбити виклик до того, як значення сеттера спалено.
    auto callEmpty = [&](const wchar_t* name, long n) {
        tVariant p[2], ret; tVarInit(&p[0]); tVarInit(&p[1]); tVarInit(&ret);
        bpo->CallAsFunc(bpo->FindMethod(name), &ret, p, n);
        return ret.vt == VTYPE_BOOL && ret.bVal;
    };
    const std::pair<const wchar_t*, long> burners[] = { { L"StartRefund", 2L }, { L"StartPurchase", 1L }, { L"SetOriginalRef", 1L } };
    for (const auto& b : burners) {
        set(R"({"rrn":"STALE"})");
        const int was = wire().first;
        check(!callEmpty(b.first, b.second) && wire().first == was
                  && cmd(Refund, id, "", "R1", "") && wire().second == "R1",
              w2u8(b.first) + " з порожнім параметром значення сеттера спалює");
    }

    call(L"Disconnect", { id });
    destroy(&bpo);
}

// ==================== видимість асинхронного результату (#100, #90, #105) ====================
// Н8, прямий клас і БПО: поки оплата йде, старий результат за її результат не видається; синхронна команда,
// відбита CONCURRENT, нічого не ховає; прочитаний результат після нової оплати не повертається.
static void TestAsyncResultVisibility(GetClassObjectPtr getClass, DestroyObjectPtr destroy, TerminalEmulator& emu, bool direct) {
    const std::string tag = direct ? "L3-async(прямий): " : "L3-async(БПО): ";
    auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };

    std::atomic<int> purchases{ 0 };
    std::atomic<bool> release{ false };
    emu.OnRequest("Purchase", [&](const json&) {
        const bool first = purchases.fetch_add(1) == 0;
        for (int i = 0; first && i < 500 && !release.load(); ++i) Sleep(20);
        return std::string(R"({"method":"Purchase","params":{"responseCode":"0000","amount":"1.00","invoiceNumber":")")
             + (first ? "ASYNC" : "SYNC") + R"("},"error":false})";
    });

    IComponentBase* comp = nullptr;
    getClass(direct ? L"ECRPrivatJSON" : L"ECRPrivatBPO3004", &comp);
    if (!comp) { check(false, "компонента створена"); return; }
    HostConnect conn; HostMemoryManager mem;
    comp->Init((void*)&conn);
    comp->setMemManager((void*)&mem);

    std::string text; bool flag = false;
    auto call = [&](const wchar_t* name, const std::vector<std::string>& args) {
        bool gs = false;
        callFunc(comp, comp->FindMethod(name), args, flag, text, gs);
        return flag;
    };
    std::string id;
    if (direct) {
        check(call(L"Connect", { "tcp://127.0.0.1:" + std::to_string(emu.Port()) }), "Подключить");
    } else {
        call(L"SetParameter", { "EquipmentType", "ЭквайринговыйТерминал" });
        call(L"SetParameter", { "TransportKind", "tcp" });
        call(L"SetParameter", { "Host", "127.0.0.1" });
        call(L"SetParameter", { "Port", std::to_string(emu.Port()) });
        tVariant p, ret; tVarInit(&p); tVarInit(&ret);
        comp->CallAsFunc(comp->FindMethod(L"Connect"), &ret, &p, 1);
        if (p.vt == VTYPE_PWSTR && p.pwstrVal) {
            id = u16to8(reinterpret_cast<const wchar_t*>(p.pwstrVal), p.wstrLen);
            free(p.pwstrVal);
        }
        check(ret.vt == VTYPE_BOOL && ret.bVal, "Подключить");
    }
    // Синхронна оплата: "OK", "CONCURRENT" або інше.
    auto pay = [&]() -> std::string {
        if (direct) {
            call(L"Purchase", { "1.00" });
            const json j = json::parse(text, nullptr, false);
            return j.is_object() ? j.value("code", std::string{}) : text;
        }
        tVariant p[7];
        for (auto& v : p) tVarInit(&v);
        const std::wstring w = u8to16(id);
        p[0].vt = VTYPE_PWSTR;
        p[0].pwstrVal = (WCHAR_T*)malloc((w.size() + 1) * sizeof(wchar_t));
        memcpy(p[0].pwstrVal, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        p[0].wstrLen = (uint32_t)w.size();
        p[2].vt = VTYPE_R8; p[2].dblVal = 1.00;
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(comp->FindMethod(L"PayByPaymentCard"), &ret, p, 7);
        for (auto& v : p) if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
        if (ret.vt == VTYPE_BOOL && ret.bVal) return "OK";
        tVariant ep, eret; tVarInit(&ep); tVarInit(&eret);
        comp->CallAsFunc(comp->FindMethod(L"GetLastError"), &eret, &ep, 1);
        if (ep.vt == VTYPE_PWSTR && ep.pwstrVal) free(ep.pwstrVal);
        return eret.vt == VTYPE_I4 && eret.lVal == 8 ? "CONCURRENT" : "інша помилка";
    };
    auto state = [&] {
        tVariant ret; tVarInit(&ret);
        comp->CallAsFunc(comp->FindMethod(L"OperationState"), &ret, nullptr, 0);
        return ret.vt == VTYPE_I4 ? (long)ret.lVal : (long)ret.dblVal;
    };
    auto result = [&] { call(L"OperationResult", {}); return text; };
    auto waitFor = [](const std::function<bool()>& ready) {
        for (int i = 0; i < 500 && !ready(); ++i) Sleep(20);
        return ready();
    };

    if (direct) {
        call(L"StartPurchase", { "1.00" });
    } else {   // БПО бере суму лише числом
        tVariant p, ret; tVarInit(&p); tVarInit(&ret);
        p.vt = VTYPE_R8; p.dblVal = 1.00;
        comp->CallAsFunc(comp->FindMethod(L"StartPurchase"), &ret, &p, 1);
        flag = ret.vt == VTYPE_BOOL && ret.bVal;
    }
    check(flag && waitFor([&] { return purchases.load() == 1; }) && state() == 1, "стан - НачатьОплату на дроті, операція йде");
    check(pay() == "CONCURRENT" && purchases.load() == 1, "синхронна оплата під час неї -> CONCURRENT, на дріт не пішла");
    const std::string during = result();
    check(state() == 1 && during == "{}", "РезультатОперацииJSON, поки операція йде -> {} (" + during + ")");
    release.store(true);
    check(waitFor([&] { return state() == 3; }), "відбита команда стану не ховає: СостояниеОперации = 3");
    check(result().find("\"ASYNC\"") != std::string::npos, "результат - саме асинхронної оплати");
    check(pay() == "OK" && purchases.load() == 2, "наступна синхронна оплата проходить");
    const std::string after = result();
    check(state() == 0 && (direct ? after.find("\"SYNC\"") != std::string::npos : after == "{}"),
          direct ? "після неї РезультатОперацииJSON - її результат, стан 0" : "після неї РезультатОперацииJSON -> {}, стан 0");

    if (direct) comp->CallAsProc(comp->FindMethod(L"Disconnect"), nullptr, 0);
    else call(L"Disconnect", { id });
    destroy(&comp);
}

#include "ecr_native_host_ssi.h"
#include "ecr_native_host_standard.h"

int main(int argc, char** argv) {
    // 1) Емулятор термінала в цьому процесі.
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const json&) {
        return std::string(R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})");
    });
    emu.OnRequest("ServiceMessage", [](const json& q) -> std::string {
        auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode")
            return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        // Маски мерчантів (протокол §6.5) - межа маски в version для ПолучитьСерийныйНомерТерминала.
        if (mt == "getMaskList")
            return g_maskListUnsupported.load()
                ? R"({"method":"ServiceMessage","params":{"msgType":"methodNotImplemented"},"error":true,"errorDescription":"Not implemented"})"
                : R"({"method":"ServiceMessage","params":{"1":"TESTKKM0","2":"TESTKKM1","msgType":"getMaskList"},"error":false})";
        return "";
    });
    // Коротка перевірка зв'язку, якою ProbeDevice обслуговує ТестУстройства; version - приклад
    // протоколу §5.8 («ПЗ» + «маска TESTKKM0 + с/н 00CT22927302»).
    emu.OnRequest("GetTerminalInfo", [](const json&) {
        return std::string(R"({"method":"GetTerminalInfo","params":{"responseCode":"0000","version":"TE7E132 TESTKKM000CT22927302"},"error":false})");
    });
    // Повний набір полів, як віддає реальний термінал: БПО-фасад розкладає їх
    // по OUT-параметрах, і саме це перевіряє крок 7.
    emu.OnRequest("Purchase", [](const json&) {
        return std::string(R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"77",)"
                           R"("rrn":"555000111","approvalCode":"A12345","pan":"444455**1234",)"
                           R"("amount":"100.50","receiptText":"СЛІП\nрядок 2"},"error":false})");
    });
    // Потрібен для перевірки скасування-через-повернення (VoidAsRefund).
    emu.OnRequest("Refund", [](const json&) {
        return std::string(R"({"method":"Refund","params":{"responseCode":"0000","invoiceNumber":"78",)"
                           R"("rrn":"555000222","approvalCode":"B67890","pan":"444455**1234",)"
                           R"("amount":"100.50","receiptText":"ПОВЕРНЕННЯ"},"error":false})");
    });
    // Скасування часткового схвалення (Withdrawal) і звіти (Audit/Verify). Ключі реєструємо ДО
    // Start: тести нижче лише міняють відповідь на наявному ключі, а не додають нові на ходу.
    emu.OnRequest("Withdrawal", [](const json&) {
        return std::string(R"({"method":"Withdrawal","params":{"responseCode":"0000","invoiceNumber":"91"},"error":false})");
    });
    emu.OnRequest("Audit", [](const json&) {
        return std::string(R"({"method":"Audit","params":{"responseCode":"0000","receipt":"X"},"error":false})");
    });
    emu.OnRequest("Verify", [](const json&) {
        return std::string(R"({"method":"Verify","params":{"responseCode":"0000","receipt":"Z"},"error":false})");
    });
    CHECK(emu.Start(), "L3: емулятор стартував");

    // 2) Завантажити ГОЛОВНУ DLL і створити компоненту ECRPrivatJSON.
    std::wstring dllPath = std::wstring(L"" HOST_BIN_DIR) + L"/SimplyAddinConnectWin" ARCH_W L".dll";
    std::printf("  dllPath=%s\n", w2u8(dllPath).c_str());
    HMODULE h = LoadLibraryW(dllPath.c_str());
    CHECK(h != nullptr, "L3: DLL завантажено");
    if (!h) {
        std::printf("  LoadLibraryW err=%lu\n", GetLastError());
        std::printf("\nFAILED\n");
        return 1;
    }

    auto pGetClassObject = (GetClassObjectPtr)GetProcAddress(h, "GetClassObject");
    auto pDestroyObject  = (DestroyObjectPtr)GetProcAddress(h, "DestroyObject");
    CHECK(pGetClassObject != nullptr && pDestroyObject != nullptr, "L3: експорти GetClassObject/DestroyObject знайдено");
    if (!pGetClassObject || !pDestroyObject) { std::printf("\nFAILED\n"); return 1; }

    TestJournalFacades(pGetClassObject, pDestroyObject);   // до всього іншого: журнал один на процес

    if (argc > 1 && std::string(argv[1]) == "--standard") {   // лише стандарт стику
        TestStandard(pGetClassObject, pDestroyObject);
        std::printf(g_failed ? "\nFAILED: %d\n" : "\nOK\n", g_failed.load());
        return g_failed ? 1 : 0;
    }

    IComponentBase* comp = nullptr; // GetClassObject вимагає *pIntf == nullptr
    pGetClassObject(L"ECRPrivatJSON", &comp);
    CHECK(comp != nullptr, "L3: компонента ECRPrivatJSON створена через DLL");
    if (!comp) { std::printf("\nFAILED\n"); return 1; }

    // 3) Ініціалізація життєвого циклу точно як платформа 1С.
    HostConnect conn;
    HostMemoryManager mem;
    bool initOk = comp->Init((void*)&conn) && comp->setMemManager((void*)&mem);
    CHECK(initOk, "L3: Init + setMemManager");

    // 4) Подключить(tcp://127.0.0.1:<emuPort>) → bool true.
    long idxConnect = comp->FindMethod(L"Connect"); // англ. і рос. аліаси обидва зареєстровані
    CHECK(idxConnect >= 0, "L3: метод Connect/Подключить знайдено");
    if (idxConnect >= 0) {
        std::string url = std::string("tcp://127.0.0.1:") + std::to_string(emu.Port());
        bool rb = false; std::string rs; bool gotStr = false;
        bool ok = callFunc(comp, idxConnect, { url }, rb, rs, gotStr);
        CHECK(ok && !gotStr && rb, "L3: Подключить → true");
    }

    // 5) Оплата("100.50") → JSON-рядок; звірити responseCode 0000 + invoiceNumber 77.
    long idxPurchase = comp->FindMethod(L"Purchase");
    CHECK(idxPurchase >= 0, "L3: метод Purchase/Оплата знайдено");
    if (idxPurchase >= 0) {
        bool rb = false; std::string rs; bool gotStr = false;
        bool ok = callFunc(comp, idxPurchase, { "100.50" }, rb, rs, gotStr);
        std::printf("  Оплата result: %s\n", rs.c_str());
        CHECK(ok && gotStr && !rs.empty(), "L3: Оплата повернула JSON-рядок");
        if (gotStr && !rs.empty()) {
            json j;
            bool parsed = false;
            try { j = json::parse(rs); parsed = true; }
            catch (...) { std::printf("  [json] не розпарсено: %s\n", rs.c_str()); }
            CHECK(parsed, "L3: результат Оплата — валідний JSON");
            if (parsed) {
                // ResultEnvelope::ToJson: code/payload на верхньому рівні.
                std::string code = j.value("code", std::string{});
                std::string invoice;
                if (j.contains("payload") && j["payload"].is_object())
                    invoice = j["payload"].value("invoiceNumber", std::string{});
                CHECK(code == "OK", "L3: Оплата code == OK");
                CHECK(invoice == "77", "L3: Оплата invoiceNumber == 77");
            }
        }
    }

    // 5-біс) Прямий API: знімок долі доступний і тут, тими самими іменами.
    {
        long idxSetId = comp->FindMethod(L"SetRequestId");
        CHECK(idxSetId >= 0, "L3: метод УстановитьИдентификаторЗапроса знайдено в ECRPrivatJSON");
        long idxOutcome = comp->FindMethod(L"InquireLastOutcome");
        CHECK(idxOutcome >= 0, "L3: метод ИсходПоследнейОперацииJSON знайдено в ECRPrivatJSON");
        if (idxOutcome >= 0) {
            bool rb = false; std::string rs; bool gotStr = false;
            callFunc(comp, idxOutcome, {}, rb, rs, gotStr);
            CHECK(gotStr && !rs.empty(), "L3: ИсходПоследнейОперацииJSON повернув рядок");
            json j = json::parse(rs, nullptr, false);
            // Оплата на кроці 5 пройшла успішно, тож питання про долю не стояло взагалі.
            CHECK(!j.is_discarded() && j.value("ok", false) == true &&
                  j.value("code", std::string{}) == "OK",
                  "L3: після успішної оплати знімок - ok/OK, не помилка");
            CHECK(j["payload"]["outcome"].value("state", std::string{}) == "none",
                  "L3: state=none - з'ясовувати нема чого");
        }
    }

    // 6) Відключити прямий клас — доступ до термінала монопольний, і БПО-фасад
    //    нижче має підключитися сам.
    comp->FindMethod(L"Disconnect") >= 0
        ? (void)comp->CallAsProc(comp->FindMethod(L"Disconnect"), nullptr, 0)
        : (void)0;

    // ================= 7) БПО-фасад ревізії 3004 через ту саму DLL =================
    // Перевіряє найризикованіше: диспетчеризацію семи параметрів, IN/OUT-запис у
    // слоти платформи, числову СуммаОперации (VTYPE_R8) і чесну відмову там, де
    // драйвер операції не має. Контракт — docs/architecture/bpo-contract.md §2.4.
    {
        IComponentBase* bpo = nullptr;
        pGetClassObject(L"ECRPrivatBPO3004", &bpo);
        CHECK(bpo != nullptr, "L3-bpo: компонента ECRPrivatBPO3004 створена через DLL");

        if (bpo) {
            HostConnect bconn;
            HostMemoryManager bmem;
            CHECK(bpo->Init((void*)&bconn) && bpo->setMemManager((void*)&bmem),
                  "L3-bpo: Init + setMemManager");

            // Ревізія — рівно 3004, інакше 1С візьме іншу розкладку параметрів.
            long idxRev = bpo->FindMethod(L"GetInterfaceRevision");
            CHECK(idxRev >= 0, "L3-bpo: ПолучитьРевизиюИнтерфейса знайдено");
            if (idxRev >= 0) {
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxRev, &ret, nullptr, 0);
                long rev = (ret.vt == VTYPE_I4) ? ret.lVal : (long)ret.dblVal;
                CHECK(rev == 3004, "L3-bpo: ревізія інтерфейсу == 3004");
            }

            // EquipmentType приходить ІМЕНЕМ ЗНАЧЕННЯ ПЕРЕЛІКУ, не англійським рядком.
            long idxSetParam = bpo->FindMethod(L"SetParameter");
            CHECK(idxSetParam >= 0, "L3-bpo: УстановитьПараметр знайдено");
            auto setParam = [&](const char* name, const std::string& value) -> bool {
                bool rb = false; std::string rs; bool gotStr = false;
                callFunc(bpo, idxSetParam, { name, value }, rb, rs, gotStr);
                return rb;
            };
            if (idxSetParam >= 0) {
                CHECK(setParam("EquipmentType", "ЭквайринговыйТерминал"),
                      "L3-bpo: УстановитьПараметр(EquipmentType) прийнято");
                CHECK(!setParam("EquipmentType", "BarcodeScanner"),
                      "L3-bpo: чужий тип обладнання відхилено");
                setParam("EquipmentType", "ЭквайринговыйТерминал");
                setParam("TransportKind", "tcp");
                setParam("Host", "127.0.0.1");

                // ⚠️ Port оголошено в формі налаштувань як Number, тож 1С передає
                // його ЧИСЛОМ, а не рядком. Пряме приведення VH до рядка на цьому
                // кидає — саме тому подаємо число, а не std::to_string(port).
                std::wstring wName = u8to16("Port");
                tVariant pp[2];
                for (auto& v : pp) tVarInit(&v);
                pp[0].vt = VTYPE_PWSTR; pp[0].pwstrVal = (WCHAR_T*)wName.c_str();
                pp[0].wstrLen = (uint32_t)wName.size();
                pp[1].vt = VTYPE_R8;    pp[1].dblVal = (double)emu.Port();
                tVariant pret; tVarInit(&pret);
                bpo->CallAsFunc(idxSetParam, &pret, pp, 2);
                CHECK(pret.vt == VTYPE_BOOL && pret.bVal,
                      "L3-bpo: УстановитьПараметр приймає ЧИСЛОВЕ значення (Port)");
            }

            // Подключить: параметрів не приймає, ИДУстройства — OUT.
            std::string deviceId;
            long idxBpoConnect = bpo->FindMethod(L"Connect");
            CHECK(idxBpoConnect >= 0, "L3-bpo: Подключить знайдено");
            if (idxBpoConnect >= 0) {
                tVariant p; tVarInit(&p);
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxBpoConnect, &ret, &p, 1);
                bool rb = (ret.vt == VTYPE_BOOL) && ret.bVal;
                if (p.vt == VTYPE_PWSTR && p.pwstrVal) {
                    deviceId = u16to8(reinterpret_cast<const wchar_t*>(p.pwstrVal), p.wstrLen);
                    free(p.pwstrVal);
                }
                CHECK(rb, "L3-bpo: Подключить → true");
                CHECK(!deviceId.empty(), "L3-bpo: ИДУстройства повернуто в OUT");
            }

            // ⚠️ Вхідний рядок IN/OUT-параметра ОБОВ'ЯЗКОВО виділяти через malloc:
            // компонента перед перезаписом кличе FreeMemory на ньому (шлях
            // VariantHelper::clear()). У реальній 1С пам'ять виділяє платформа своїм
            // менеджером, тож це коректно; у харнесі вказівник на c_str() дав би
            // STATUS_HEAP_CORRUPTION. Той самий malloc, що й у HostMemoryManager.
            auto setInStr = [](tVariant& v, const std::wstring& s) {
                tVarInit(&v);
                const size_t bytes = (s.size() + 1) * sizeof(wchar_t);
                v.vt = VTYPE_PWSTR;
                v.pwstrVal = (WCHAR_T*)malloc(bytes);
                memcpy(v.pwstrVal, s.c_str(), bytes);
                v.wstrLen = (uint32_t)s.size();
            };

            // ⚠️ РЕГРЕСІЯ ПРО ГРОШІ: ТестУстройства НЕ СМІЄ рвати активне з'єднання.
            // ProbeDevice раніше безумовно робив Open → Probe → Close, тож на вже
            // підключеному об'єкті лишав драйвер роз'єднаним, а ИДУстройства на
            // фасаді — виданим. Каса вважала термінал підключеним (тест же щойно
            // сказав «на зв'язку»), і перша ж оплата падала з NOT_CONNECTED, доки
            // обладнання не перепідключать вручну. Відтворюємо шлях адміністратора:
            // «Тест устройства» на підключеному об'єкті, одразу після нього — оплата.
            long idxTest = bpo->FindMethod(L"EquipmentTest");
            long idxPayCheck = bpo->FindMethod(L"PayByPaymentCard");
            CHECK(idxTest >= 0, "L3-bpo: ТестУстройства знайдено");
            if (idxTest >= 0 && idxPayCheck >= 0 && !deviceId.empty()) {
                tVariant t[2];
                for (auto& v : t) tVarInit(&v);
                tVariant tret; tVarInit(&tret);
                bpo->CallAsFunc(idxTest, &tret, t, 2);
                const std::string testText = (t[0].vt == VTYPE_PWSTR && t[0].pwstrVal)
                    ? u16to8(reinterpret_cast<const wchar_t*>(t[0].pwstrVal), t[0].wstrLen)
                    : std::string{};
                std::printf("  РезультатТеста: %s\n", testText.c_str());
                CHECK(tret.vt == VTYPE_BOOL && tret.bVal,
                      "L3-bpo: ТестУстройства на підключеному об'єкті -> true");
                for (auto& v : t)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);

                // Ось воно: якби тест закрив канал, оплата віддала б NOT_CONNECTED.
                tVariant p[7];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[2].vt = VTYPE_R8; p[2].dblVal = 100.50;
                tVariant pret; tVarInit(&pret);
                bpo->CallAsFunc(idxPayCheck, &pret, p, 7);
                CHECK(pret.vt == VTYPE_BOOL && pret.bVal,
                      "L3-bpo: ТестУстройства не рве активне з'єднання (оплата після тесту проходить)");
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            // ПолучитьСерийныйНомерТерминала - контракт із розширенням 1С (ecr-privatjson.md §8, п.17):
            // ім'я, дві OUT-позиції, серійний номер без маски мерчанта. І та сама вимога, що до
            // ТестУстройства: на підключеному об'єкті канал не рветься - оплата після виклику проходить.
            long idxSerial = bpo->FindMethod(L"GetTerminalSerialNumber");
            CHECK(idxSerial >= 0 && idxSerial == bpo->FindMethod(L"ПолучитьСерийныйНомерТерминала"),
                  "L3-bpo: ПолучитьСерийныйНомерТерминала знайдено (EN і RU)");
            CHECK(idxSerial >= 0 && bpo->GetNParams(idxSerial) == 2,
                  "L3-bpo: ПолучитьСерийныйНомерТерминала - два параметри");
            if (idxSerial >= 0 && idxPayCheck >= 0 && !deviceId.empty()) {
                tVariant s[2];
                for (auto& v : s) tVarInit(&v);
                tVariant sret; tVarInit(&sret);
                bpo->CallAsFunc(idxSerial, &sret, s, 2);
                auto outStr = [](const tVariant& v) {
                    return (v.vt == VTYPE_PWSTR && v.pwstrVal)
                        ? u16to8(reinterpret_cast<const wchar_t*>(v.pwstrVal), v.wstrLen) : std::string{};
                };
                const std::string serial = outStr(s[0]);
                const std::string version = outStr(s[1]);
                std::printf("  СерийныйНомер: %s | ВерсияПО: %s\n", serial.c_str(), version.c_str());
                CHECK(sret.vt == VTYPE_BOOL && sret.bVal, "L3-bpo: ПолучитьСерийныйНомерТерминала -> true");
                CHECK(serial == "00CT22927302", "L3-bpo: СерийныйНомер - хвіст version без маски мерчанта");
                CHECK(version == "TE7E132 TESTKKM000CT22927302", "L3-bpo: ВерсияПО - сирий version термінала");
                for (auto& v : s)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);

                // Термінал не знає getMaskList: межу маски підтвердити нічим. Контракт - Истина,
                // ПОРОЖНІЙ номер (не хвіст за фіксованою шириною) і сирий version для адміністратора.
                g_maskListUnsupported.store(true);
                tVariant u[2];
                for (auto& v : u) tVarInit(&v);
                tVariant uret; tVarInit(&uret);
                bpo->CallAsFunc(idxSerial, &uret, u, 2);
                g_maskListUnsupported.store(false);
                CHECK(uret.vt == VTYPE_BOOL && uret.bVal && outStr(u[0]).empty()
                          && outStr(u[1]) == "TE7E132 TESTKKM000CT22927302",
                      "L3-bpo: без getMaskList -> Истина, СерийныйНомер порожній, ВерсияПО сирий");
                for (auto& v : u)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);

                tVariant p[7];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[2].vt = VTYPE_R8; p[2].dblVal = 100.50;
                tVariant pret; tVarInit(&pret);
                bpo->CallAsFunc(idxPayCheck, &pret, p, 7);
                CHECK(pret.vt == VTYPE_BOOL && pret.bVal,
                      "L3-bpo: ПолучитьСерийныйНомерТерминала не рве активне з'єднання (оплата після нього проходить)");
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            // ⚠️ ДРУГА ПОЛОВИНА ТІЄЇ САМОЇ ВИМОГИ: перевикористання живого каналу
            // дозволене, тільки поки параметри ведуть НА ТУ САМУ ЦІЛЬ. Сценарій
            // адміністратора: термінал підключений на робочій адресі, у формі
            // налаштувань міняють адресу (тут — порт) і тиснуть «Тест устройства».
            // Перевірка старого каналу відрапортувала б «Термінал на зв'язку» про
            // адресу, якої ніхто не чіпав. Сусідній фасад AddinLabelPrinter цей
            // сценарій ловить — еквайринговий зобов'язаний ловити так само.
            if (idxTest >= 0 && idxSetParam >= 0 && !deviceId.empty()) {
                // Port оголошено Number — шлемо ЧИСЛОМ, як платформа (див. вище).
                auto setPortNumber = [&](double port) {
                    std::wstring wn = u8to16("Port");
                    tVariant pp[2];
                    for (auto& v : pp) tVarInit(&v);
                    pp[0].vt = VTYPE_PWSTR; pp[0].pwstrVal = (WCHAR_T*)wn.c_str();
                    pp[0].wstrLen = (uint32_t)wn.size();
                    pp[1].vt = VTYPE_R8;    pp[1].dblVal = port;
                    tVariant r; tVarInit(&r);
                    bpo->CallAsFunc(idxSetParam, &r, pp, 2);
                };
                // Порт 1: на ньому свідомо ніхто не слухає, з'єднання відхиляється
                // одразу — нова ціль недосяжна, і чесна відповідь тесту тільки одна.
                setPortNumber(1.0);

                tVariant t[2];
                for (auto& v : t) tVarInit(&v);
                tVariant tret; tVarInit(&tret);
                bpo->CallAsFunc(idxTest, &tret, t, 2);
                const std::string movedText = (t[0].vt == VTYPE_PWSTR && t[0].pwstrVal)
                    ? u16to8(reinterpret_cast<const wchar_t*>(t[0].pwstrVal), t[0].wstrLen)
                    : std::string{};
                std::printf("  РезультатТеста (ціль змінено): %s\n", movedText.c_str());
                CHECK(!(tret.vt == VTYPE_BOOL && tret.bVal),
                      "L3-bpo: ТестУстройства перевіряє НОВУ ціль, а не старий канал");
                for (auto& v : t)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);

                // Повертаємо робочу ціль. Живий канал перевірка чужої адреси чіпати
                // не мала права — це доводять перевірки нижче, які йдуть по ньому ж.
                setPortNumber((double)emu.Port());
            }

            // ПараметрыТерминала: за цими прапорцями конфігурація вирішує, які операції
            // показати касиру. Після переїзду прапорців у Capabilities() драйвера цей
            // рядок не мав змінитись — для ПриватБанку друк сліпа на терміналі увімкнено,
            // решта шість можливостей вимкнені.
            long idxTermParams = bpo->FindMethod(L"TerminalParameters");
            CHECK(idxTermParams >= 0, "L3-bpo: ПараметрыТерминала знайдено");
            if (idxTermParams >= 0 && !deviceId.empty()) {
                tVariant p[2];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxTermParams, &ret, p, 2);
                const std::string xml = (p[1].vt == VTYPE_PWSTR && p[1].pwstrVal)
                    ? u16to8(reinterpret_cast<const wchar_t*>(p[1].pwstrVal), p[1].wstrLen)
                    : std::string{};
                std::printf("  ПараметрыТерминала: %s\n", xml.c_str());
                CHECK(ret.vt == VTYPE_BOOL && ret.bVal, "L3-bpo: ПараметрыТерминала -> true");
                CHECK(xml.find("PrintSlipOnTerminal=\"true\"") != std::string::npos,
                      "L3-bpo: PrintSlipOnTerminal=true (термінал друкує квитанції сам)");
                CHECK(xml.find("PartialCancellation=\"false\"") != std::string::npos,
                      "L3-bpo: PartialCancellation=false");
                CHECK(xml.find("CashWithdrawal=\"false\"") != std::string::npos,
                      "L3-bpo: CashWithdrawal=false");
                CHECK(xml.find("ConsumerPresentedQR=\"false\"") != std::string::npos,
                      "L3-bpo: ConsumerPresentedQR=false");
                CHECK(xml.find("ElectronicCertificates=\"false\"") != std::string::npos,
                      "L3-bpo: ElectronicCertificates=false");
                CHECK(xml.find("ListCardTransactions=\"false\"") != std::string::npos,
                      "L3-bpo: ListCardTransactions=false");
                CHECK(xml.find("ShortSlip=\"false\"") != std::string::npos,
                      "L3-bpo: ShortSlip=false");
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            // ОплатитьПлатежнойКартой: сімка, позиція 2 — ЧИСЛО, решта після
            // ИДУстройства — IN/OUT. Перевіряємо саме запис назад у слоти.
            long idxPay = bpo->FindMethod(L"PayByPaymentCard");
            CHECK(idxPay >= 0, "L3-bpo: ОплатитьПлатежнойКартой знайдено");
            if (idxPay >= 0 && !deviceId.empty()) {
                tVariant p[7];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[2].vt = VTYPE_R8;    p[2].dblVal = 100.50;
                // 1,3..6 лишаються VTYPE_EMPTY — саме так 1С шле незаповнені IN/OUT.

                tVariant ret; tVarInit(&ret);
                bool ok = bpo->CallAsFunc(idxPay, &ret, p, 7);
                bool rb = (ret.vt == VTYPE_BOOL) && ret.bVal;
                CHECK(ok && rb, "L3-bpo: ОплатитьПлатежнойКартой → true");

                auto outStr = [](const tVariant& v) -> std::string {
                    return (v.vt == VTYPE_PWSTR && v.pwstrVal)
                        ? u16to8(reinterpret_cast<const wchar_t*>(v.pwstrVal), v.wstrLen)
                        : std::string{};
                };
                const std::string card = outStr(p[1]);
                const std::string receipt = outStr(p[3]);
                const std::string rrn = outStr(p[4]);
                const std::string auth = outStr(p[5]);
                const std::string slip = outStr(p[6]);
                std::printf("  bpo OUT: card=%s amount=%.2f receipt=%s rrn=%s auth=%s slipLen=%zu\n",
                            card.c_str(), p[2].dblVal, receipt.c_str(), rrn.c_str(),
                            auth.c_str(), slip.size());

                CHECK(card == "444455**1234", "L3-bpo: НомерКарты записано в OUT");
                CHECK(receipt == "77",        "L3-bpo: НомерЧека записано в OUT");
                CHECK(rrn == "555000111",     "L3-bpo: СсылочныйНомер записано в OUT");
                CHECK(auth == "A12345",       "L3-bpo: КодАвторизации записано в OUT");
                CHECK(!slip.empty() && slip.find('\n') != std::string::npos,
                      "L3-bpo: ТекстСлипЧека багаторядковий, записано в OUT");
                CHECK(p[2].vt == VTYPE_R8 && p[2].dblVal > 100.49 && p[2].dblVal < 100.51,
                      "L3-bpo: СуммаОперации лишилась числом і не втратила дріб");

                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            // Скасування (сторно). Власної операції void термінал не має, тож за
            // дефолтним VoidAsRefund воно має піти ПОВЕРНЕННЯМ за RRN і вдатися;
            // зі знятим параметром — чесно відмовити.
            long idxVoid = bpo->FindMethod(L"CancelPaymentByPaymentCard");
            CHECK(idxVoid >= 0, "L3-bpo: ОтменитьПлатежПоПлатежнойКарте зареєстровано");

            auto callVoid = [&](const std::string& rrnIn, bool& retBool,
                                std::string& outSlip) {
                tVariant p[7];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[2].vt = VTYPE_R8; p[2].dblVal = 100.50;
                setInStr(p[4], u8to16(rrnIn));

                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxVoid, &ret, p, 7);
                retBool = (ret.vt == VTYPE_BOOL) && ret.bVal;
                outSlip = (p[6].vt == VTYPE_PWSTR && p[6].pwstrVal)
                    ? u16to8(reinterpret_cast<const wchar_t*>(p[6].pwstrVal), p[6].wstrLen)
                    : std::string{};
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            };

            if (idxVoid >= 0 && !deviceId.empty()) {
                bool rb = false; std::string slip;
                callVoid("555000111", rb, slip);
                CHECK(rb, "L3-bpo: скасування виконано поверненням за RRN (VoidAsRefund)");
                CHECK(slip.find("ПОВЕРНЕННЯ") != std::string::npos,
                      "L3-bpo: сліп скасування — від операції повернення");

                // Порожній RRN: повертати нема за чим — має бути відмова, не тиша.
                bool rbEmpty = false; std::string slipEmpty;
                callVoid("", rbEmpty, slipEmpty);
                CHECK(!rbEmpty, "L3-bpo: скасування без RRN відхилено");

                // Вимикаємо VoidAsRefund → має спрацювати чесна відмова (ІТС §1.3).
                if (idxSetParam >= 0) {
                    bool sb = false; std::string ss; bool sg = false;
                    callFunc(bpo, idxSetParam, { "VoidAsRefund", "false" }, sb, ss, sg);
                }
                bool rbOff = false; std::string slipOff;
                callVoid("555000111", rbOff, slipOff);
                CHECK(!rbOff, "L3-bpo: зі знятим VoidAsRefund скасування відмовило");

                long idxErr = bpo->FindMethod(L"GetLastError");
                if (idxErr >= 0) {
                    tVariant ep; tVarInit(&ep);
                    tVariant eret; tVarInit(&eret);
                    bpo->CallAsFunc(idxErr, &eret, &ep, 1);
                    long code = (eret.vt == VTYPE_I4) ? eret.lVal : (long)eret.dblVal;
                    std::string desc;
                    if (ep.vt == VTYPE_PWSTR && ep.pwstrVal) {
                        desc = u16to8(reinterpret_cast<const wchar_t*>(ep.pwstrVal), ep.wstrLen);
                        free(ep.pwstrVal);
                    }
                    std::printf("  bpo GetLastError: code=%ld desc=%s\n", code, desc.c_str());
                    CHECK(code == 3, "L3-bpo: ПолучитьОшибку код UNSUPPORTED == 3");
                    CHECK(desc.find("не підтримується") != std::string::npos,
                          "L3-bpo: опис помилки каже, що операція не підтримується");
                }
            }

            // Асинхронна трійця ПОВЕРХ БПО: штатний обробник її не кличе, її бере
            // розширення з точки розширення РМК, щоб показати живий статус.
            {
                const wchar_t* asyncNames[] = { L"StartPurchase", L"StartRefund",
                                                L"OperationState", L"OperationResult",
                                                L"LastStatus", L"CancelOperation" };
                bool allFound = true;
                for (const wchar_t* n : asyncNames)
                    if (bpo->FindMethod(n) < 0) { allFound = false; std::printf("  немає: %ls\n", n); }
                CHECK(allFound, "L3-bpo: асинхронна трійця зареєстрована на фасаді");

                long idxState = bpo->FindMethod(L"OperationState");
                if (idxState >= 0) {
                    tVariant ret; tVarInit(&ret);
                    bpo->CallAsFunc(idxState, &ret, nullptr, 0);
                    long st = (ret.vt == VTYPE_I4) ? ret.lVal : (long)ret.dblVal;
                    CHECK(st == 0, "L3-bpo: СостояниеОперации == 0 (Idle) без активної операції");
                }
            }

            // ---- Таксономія 19..24 і автоскасування часткового схвалення (docs/architecture/bpo-contract.md §4.3) ----
            // Стоїть ДО блоку обриву з 17: там лишається намір, гейт якого відбив би оплати тут.
            if (idxPay >= 0 && !deviceId.empty()) {
                long idxLastErr = bpo->FindMethod(L"GetLastError");
                const long idxBpoConnM = bpo->FindMethod(L"Connect");
                const long idxBpoDiscM = bpo->FindMethod(L"Disconnect");
                long idxLastErrJson = bpo->FindMethod(L"ПоследняяОшибкаJSON");   // кириличне ім'я: /utf-8 під контролем
                long idxRefund = bpo->FindMethod(L"ReturnPaymentByPaymentCard");
                long idxOc = bpo->FindMethod(L"InquireLastOutcome");
                auto pay = [&](double amount) -> bool {
                    tVariant p[7];
                    for (auto& v : p) tVarInit(&v);
                    setInStr(p[0], u8to16(deviceId));
                    p[2].vt = VTYPE_R8; p[2].dblVal = amount;
                    tVariant ret; tVarInit(&ret);
                    bpo->CallAsFunc(idxPay, &ret, p, 7);
                    for (auto& v : p)
                        if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
                    return ret.vt == VTYPE_BOOL && ret.bVal;
                };
                auto refund = [&](double amount, const std::string& rrnIn) -> bool {
                    tVariant p[7];
                    for (auto& v : p) tVarInit(&v);
                    setInStr(p[0], u8to16(deviceId));
                    p[2].vt = VTYPE_R8; p[2].dblVal = amount;
                    setInStr(p[4], u8to16(rrnIn));
                    tVariant ret; tVarInit(&ret);
                    bpo->CallAsFunc(idxRefund, &ret, p, 7);
                    for (auto& v : p)
                        if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
                    return ret.vt == VTYPE_BOOL && ret.bVal;
                };
                auto lastErr = [&]() -> long {
                    tVariant ep, eret; tVarInit(&ep); tVarInit(&eret);
                    bpo->CallAsFunc(idxLastErr, &eret, &ep, 1);
                    std::string desc;
                    if (ep.vt == VTYPE_PWSTR && ep.pwstrVal) {
                        desc = u16to8(reinterpret_cast<const wchar_t*>(ep.pwstrVal), ep.wstrLen);
                        free(ep.pwstrVal);
                    }
                    const long code = (eret.vt == VTYPE_I4) ? eret.lVal : -100;
                    std::printf("  bpo ПолучитьОшибку: %ld %s\n", code, desc.c_str());
                    return code;
                };
                auto lastErrJson = [&]() -> json {
                    bool rb = false; std::string rs; bool gs = false;
                    callFunc(bpo, idxLastErrJson, {}, rb, rs, gs);
                    std::printf("  bpo ПоследняяОшибкаJSON: %s\n", rs.c_str());
                    json j = json::parse(rs, nullptr, false);
                    return j.is_object() ? j : json::object();
                };
                auto outcome = [&]() -> json {
                    bool rb = false; std::string rs; bool gs = false;
                    callFunc(bpo, idxOc, {}, rb, rs, gs);
                    json j = json::parse(rs, nullptr, false);
                    if (j.is_object() && j.contains("payload") && j["payload"].is_object()
                        && j["payload"].contains("outcome") && j["payload"]["outcome"].is_object())
                        return j["payload"]["outcome"];
                    return json::object();
                };
                CHECK(idxLastErr >= 0 && idxLastErrJson >= 0 && idxRefund >= 0 && idxOc >= 0,
                      "L3-bpo: ПолучитьОшибку/ПоследняяОшибкаJSON/Возврат/ИсходПоследнейОперацииJSON знайдено");

                // Відмова банку за протоколом (error:true) -> 19, код пристрою - у JSON.
                emu.OnRequest("Purchase", [](const json&) {
                    return std::string(R"({"method":"Purchase","params":{"responseCode":"0005","invoiceNumber":"90"},"error":true,"errorDescription":"Declined"})");
                });
                {
                    const bool rb = pay(100.50);
                    const long code = lastErr();
                    const json j = lastErrJson();
                    CHECK(!rb && code == 19 && j.value("deviceCode", std::string{}) == "0005",
                          "L3-bpo: відмова 0005 -> Ложь, 19, deviceCode 0005 у ПоследняяОшибкаJSON");
                    CHECK(!j.contains("protocolViolation"), "L3-bpo: звичайна відмова protocolViolation не несе");
                }
                // Колізія: відмова банку з кодом 0017 не стає 17 (UNKNOWN_OUTCOME).
                emu.OnRequest("Purchase", [](const json&) {
                    return std::string(R"({"method":"Purchase","params":{"responseCode":"0017"},"error":true,"errorDescription":""})");
                });
                {
                    const bool rb = pay(100.50);
                    CHECK(!rb && lastErr() == 19, "L3-bpo: відмова 0017 -> 19, не 17");
                }
                // Порушення протоколу: відмова з error:false - теж відмова, не успіх.
                emu.OnRequest("Purchase", [](const json&) {
                    return std::string(R"({"method":"Purchase","params":{"responseCode":"05"},"error":false})");
                });
                {
                    const bool rb = pay(100.50);
                    CHECK(!rb && lastErr() == 19, "L3-bpo: error:false + 05 -> Ложь, 19");
                    CHECK(lastErrJson().value("protocolViolation", false),
                          "L3-bpo: error:false + 05 -> protocolViolation у ПоследняяОшибкаJSON");
                }

                // Часткове схвалення: 30.00 з 100.50, чек 91.
                emu.OnRequest("Purchase", [](const json&) {
                    return std::string(R"({"method":"Purchase","params":{"responseCode":"0010","amount":"30.00",)"
                                       R"("invoiceNumber":"91","rrn":"555000333"},"error":false})");
                });
                emu.OnRequest("Withdrawal", [](const json&) {
                    return std::string(R"({"method":"Withdrawal","params":{"responseCode":"0000","invoiceNumber":"91"},"error":false})");
                });
                {
                    const bool rb = pay(100.50);
                    CHECK(!rb && lastErr() == 22, "L3-bpo: часткове + Withdrawal 0000 -> 22 (скасовано)");
                }
                emu.OnRequest("Withdrawal", [](const json&) {
                    return std::string(R"({"method":"Withdrawal","params":{"responseCode":"0005","invoiceNumber":"91"},"error":true,"errorDescription":"Declined"})");
                });
                {
                    const bool rb = pay(100.50);
                    const long first = lastErr();
                    const json j = lastErrJson();
                    const long second = lastErr();
                    CHECK(!rb && first == 23 && j.value("invoiceNumber", std::string{}) == "91",
                          "L3-bpo: часткове + Withdrawal error:true 0005 -> 23, invoiceNumber у ПоследняяОшибкаJSON");
                    CHECK(second == first && j.value("code", -1) == first,
                          "L3-bpo: ПолучитьОшибку ПІСЛЯ ПоследняяОшибкаJSON - те саме число");
                }
                emu.OnRequest("Withdrawal", [](const json&) {
                    return std::string(R"({"method":"Withdrawal","params":{"responseCode":"05","invoiceNumber":"91"},"error":false})");
                });
                {
                    const bool rb = pay(100.50);
                    CHECK(!rb && lastErr() == 24, "L3-bpo: часткове + Withdrawal error:false 05 -> 24 (порушення протоколу)");
                }
                emu.OnRequest("Withdrawal", [](const json&) {
                    return std::string(R"({"method":"Withdrawal","params":{"responseCode":"1000"},"error":true,"errorDescription":""})");
                });
                {
                    const bool rb = pay(100.50);
                    CHECK(!rb && lastErr() == 24, "L3-bpo: часткове + Withdrawal 1000 -> 24");
                }
                // Обрив на Withdrawal: 24, а не 17 і не 23; намір не створюється (generation не росте).
                emu.OnRequest("Withdrawal", [&emu](const json&) -> std::string {
                    emu.DropConnection();
                    return "";
                });
                {
                    const json gen0 = outcome().value("generation", json());
                    tVariant id; tVarInit(&id); setInStr(id, L"withdraw-cut");
                    bpo->CallAsProc(bpo->FindMethod(L"SetRequestId"), &id, 1);
                    if (id.vt == VTYPE_PWSTR && id.pwstrVal) free(id.pwstrVal);
                    const bool rb = pay(100.50);
                    const long code = lastErr();
                    const json j = lastErrJson();
                    const json gen1 = outcome().value("generation", json());
                    bool sb = false; std::string summary; bool sg = false;
                    callFunc(bpo, bpo->FindMethod(L"ИтогОперацииJSON"), { "withdraw-cut" }, sb, summary, sg);
                    const json s = json::parse(summary, nullptr, false);
                    CHECK(s.is_object() && s.value("verdict", std::string{}) == "review" && !s.value("cashierMayConfirm", true)
                          && s["amount"] == 30.00 && s["rrn"] == "555000333",
                          ("L3-bpo: часткове + обрив на Withdrawal -> review, оператор: " + summary).c_str());
                    std::printf("  generation: %s -> %s\n", gen0.dump().c_str(), gen1.dump().c_str());
                    CHECK(!rb && code == 24 && j.value("cancelCode", std::string{}) == "DISCONNECTED"
                          && !gen0.is_null() && gen1 == gen0,
                          "L3-bpo: часткове + обрив на Withdrawal -> 24, cancelCode DISCONNECTED, generation не зріс");
                }
                emu.OnRequest("Purchase", [](const json&) {
                    return std::string(R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"77",)"
                                       R"("rrn":"555000111","approvalCode":"A12345","pan":"444455**1234",)"
                                       R"("amount":"100.50","receiptText":"СЛІП\nрядок 2"},"error":false})");
                });
                emu.OnRequest("Withdrawal", [](const json&) {
                    return std::string(R"({"method":"Withdrawal","params":{"responseCode":"0000","invoiceNumber":"91"},"error":false})");
                });
                // Доказ стану перед оплатою (правило 2): зв'язок відновлено, наміру немає.
                {
                    bool ready = false;
                    for (int i = 0; i < 1000 && !ready; ++i) {
                        const json oc = outcome();
                        ready = oc.value("linkState", std::string{}) == "ready" && oc.value("state", std::string{}) == "none";
                        if (!ready) Sleep(20);
                    }
                    CHECK(ready, "L3-bpo: після обриву на Withdrawal зв'язок ready, наміру немає");
                    CHECK(pay(100.50), "L3-bpo: після реконекту Оплата -> true");
                }

                // Повернення з частковим схваленням -> 23; той самий шлях і для відкату «Отмена».
                emu.OnRequest("Refund", [](const json&) {
                    return std::string(R"({"method":"Refund","params":{"responseCode":"0010","amount":"40.00",)"
                                       R"("invoiceNumber":"92","rrn":"555000444"},"error":false})");
                });
                CHECK(!refund(100.50, "555000111") && lastErr() == 23, "L3-bpo: Возврат з 0010 -> 23");
                {
                    bool sb = false; std::string ss; bool sg = false;
                    callFunc(bpo, idxSetParam, { "VoidAsRefund", "true" }, sb, ss, sg);
                    bool rb = false; std::string slip;
                    callVoid("555000111", rb, slip);
                    CHECK(!rb && lastErr() == 23, "L3-bpo: Отмена (відкат на Refund) з 0010 -> 23");
                }
                // Запобіжник MapEnvToBool: часткова відповідь не з оплати/повернення -> 24, не успіх.
                emu.OnRequest("Verify", [](const json&) {
                    return std::string(R"({"method":"Verify","params":{"responseCode":"0010","receipt":"Z"},"error":false})");
                });
                {
                    long idxTotals = bpo->FindMethod(L"CardDayTotals");
                    tVariant p[2];
                    for (auto& v : p) tVarInit(&v);
                    setInStr(p[0], u8to16(deviceId));
                    tVariant ret; tVarInit(&ret);
                    if (idxTotals >= 0) bpo->CallAsFunc(idxTotals, &ret, p, 2);
                    for (auto& v : p)
                        if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
                    CHECK(idxTotals >= 0 && ret.vt == VTYPE_BOOL && !ret.bVal && lastErr() == 24,
                          "L3-bpo: ИтогиДняПоКартам (Verify) з 0010 -> Ложь, 24");
                }
                emu.OnRequest("Verify", [](const json&) {
                    return std::string(R"({"method":"Verify","params":{"responseCode":"0000","receipt":"Z"},"error":false})");
                });
                emu.OnRequest("Refund", [](const json&) {
                    return std::string(R"({"method":"Refund","params":{"responseCode":"0000","invoiceNumber":"78",)"
                                       R"("rrn":"555000222","approvalCode":"B67890","pan":"444455**1234",)"
                                       R"("amount":"100.50","receiptText":"ПОВЕРНЕННЯ"},"error":false})");
                });

                // ---- Мерчант (#34, docs/architecture/ecrprivatjson.md §6.9): merchantId на дроті для семи шляхів ----
                // Обробники in-process запам'ятовують merchantId запиту (тест не залежить від консольного емулятора). Стоїть ДО блоку обриву з 17.
                {
                    std::mutex mm;
                    std::map<std::string, std::string> seen;   // метод -> merchantId останнього запиту
                    auto record = [&](const char* method, const std::string& response) {
                        const std::string name = method;
                        emu.OnRequest(method, [&mm, &seen, name, response](const json& q) {
                            std::lock_guard<std::mutex> lk(mm);
                            seen[name] = (q.contains("params") && q["params"].is_object())
                                             ? q["params"].value("merchantId", std::string("<немає>")) : std::string("<немає>");
                            return response;
                        });
                    };
                    record("Purchase", R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"77",)"
                                       R"("rrn":"555000111","approvalCode":"A12345","pan":"444455**1234",)"
                                       R"("amount":"100.50","receiptText":"СЛІП\nрядок 2"},"error":false})");
                    record("Refund", R"({"method":"Refund","params":{"responseCode":"0000","invoiceNumber":"78",)"
                                     R"("rrn":"555000222","approvalCode":"B67890","pan":"444455**1234",)"
                                     R"("amount":"100.50","receiptText":"ПОВЕРНЕННЯ"},"error":false})");
                    record("Audit", R"({"method":"Audit","params":{"responseCode":"0000","receipt":"X"},"error":false})");
                    record("Verify", R"({"method":"Verify","params":{"responseCode":"0000","receipt":"Z"},"error":false})");
                    auto seenOf = [&](const char* method) {
                        std::lock_guard<std::mutex> lk(mm);
                        auto it = seen.find(method);
                        return it == seen.end() ? std::string("<не було запиту>") : it->second;
                    };
                    auto clearSeen = [&] { std::lock_guard<std::mutex> lk(mm); seen.clear(); };
                    // Нове значення мерчанта діє з наступного Подключить: знімок робить Open.
                    auto reconnectWith = [&](const std::string& merchant) -> bool {
                        bool rb = false; std::string rs; bool gs = false;
                        callFunc(bpo, idxBpoDiscM, { deviceId }, rb, rs, gs);
                        callFunc(bpo, idxSetParam, { "MerchantIndex", merchant }, rb, rs, gs);
                        tVariant p; tVarInit(&p);
                        tVariant ret; tVarInit(&ret);
                        bpo->CallAsFunc(idxBpoConnM, &ret, &p, 1);
                        if (p.vt == VTYPE_PWSTR && p.pwstrVal) free(p.pwstrVal);
                        return ret.vt == VTYPE_BOOL && ret.bVal;
                    };
                    auto asyncDone = [&] {
                        long idxState = bpo->FindMethod(L"OperationState");
                        for (int i = 0; i < 1000; ++i) {
                            tVariant ret; tVarInit(&ret);
                            bpo->CallAsFunc(idxState, &ret, nullptr, 0);
                            const long st = (ret.vt == VTYPE_I4) ? ret.lVal : (long)ret.dblVal;
                            if (st == 3 || st == 4) return st == 3;
                            Sleep(20);
                        }
                        return false;
                    };
                    // Непрочитаний результат зупинив би наступну фінансову команду (#105).
                    auto asyncReadOk = [&] {
                        bool rb = false; std::string rs; bool gs = false;
                        callFunc(bpo, bpo->FindMethod(L"OperationResult"), {}, rb, rs, gs);
                        const json j = json::parse(rs, nullptr, false);
                        return j.is_object() && j.value("ok", false);
                    };
                    // Сім шляхів: Purchase, Refund, «Отмена»->Refund, StartPurchase, StartRefund, Audit, Verify.
                    auto runSevenPaths = [&](const std::string& expected, const char* label) {
                        const std::string tag = std::string("L3-bpo: merchantId ") + label;
                        clearSeen();
                        { const bool rb = pay(100.50);
                          CHECK(rb && seenOf("Purchase") == expected, (tag + " - Оплата (Purchase)").c_str()); }
                        clearSeen();
                        { const bool rb = refund(100.50, "555000111");
                          CHECK(rb && seenOf("Refund") == expected, (tag + " - Возврат (Refund)").c_str()); }
                        clearSeen();
                        { bool rb = false; std::string slip; callVoid("555000111", rb, slip);
                          CHECK(rb && seenOf("Refund") == expected, (tag + " - Отмена (відкат на Refund)").c_str()); }
                        clearSeen();
                        { tVariant a; tVarInit(&a); a.vt = VTYPE_R8; a.dblVal = 100.50;   // як у відповіді емулятора: інша сума - ok:false
                          tVariant ret; tVarInit(&ret);
                          bpo->CallAsFunc(bpo->FindMethod(L"StartPurchase"), &ret, &a, 1);
                          const bool started = ret.vt == VTYPE_BOOL && ret.bVal;
                          const bool done = started && asyncDone() && asyncReadOk();
                          CHECK(done && seenOf("Purchase") == expected, (tag + " - НачатьОплату (StartPurchase)").c_str()); }
                        clearSeen();
                        { tVariant a[2]; tVarInit(&a[0]);
                          a[0].vt = VTYPE_R8; a[0].dblVal = 100.50;
                          setInStr(a[1], u8to16("555000111"));
                          tVariant ret; tVarInit(&ret);
                          bpo->CallAsFunc(bpo->FindMethod(L"StartRefund"), &ret, a, 2);
                          if (a[1].vt == VTYPE_PWSTR && a[1].pwstrVal) free(a[1].pwstrVal);
                          const bool started = ret.vt == VTYPE_BOOL && ret.bVal;
                          const bool done = started && asyncDone() && asyncReadOk();
                          CHECK(done && seenOf("Refund") == expected, (tag + " - НачатьВозврат (StartRefund)").c_str()); }
                        clearSeen();
                        { bool rb = false; std::string rs; bool gs = false;
                          callFunc(bpo, bpo->FindMethod(L"DoAdditionalAction"), { "XReport" }, rb, rs, gs);
                          CHECK(rb && seenOf("Audit") == expected, (tag + " - X-звіт (Audit)").c_str()); }
                        clearSeen();
                        { tVariant p[2];
                          for (auto& v : p) tVarInit(&v);
                          setInStr(p[0], u8to16(deviceId));
                          tVariant ret; tVarInit(&ret);
                          bpo->CallAsFunc(bpo->FindMethod(L"CardDayTotals"), &ret, p, 2);
                          for (auto& v : p) if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
                          const bool rb = ret.vt == VTYPE_BOOL && ret.bVal;
                          CHECK(rb && seenOf("Verify") == expected, (tag + " - ИтогиДняПоКартам (Verify)").c_str()); }
                    };

                    // Доказ стану (правило 2): зв'язок ready, наміру немає - інакше гейт 17 відбив би оплати.
                    {
                        bool ready = false;
                        for (int i = 0; i < 1000 && !ready; ++i) {
                            const json oc = outcome();
                            ready = oc.value("linkState", std::string{}) == "ready" && oc.value("state", std::string{}) == "none";
                            if (!ready) Sleep(20);
                        }
                        CHECK(ready, "L3-bpo: merchantId - перед блоком зв'язок ready, наміру немає");
                    }
                    CHECK(reconnectWith("2"), "L3-bpo: Подключить з MerchantIndex=2 -> true");
                    runSevenPaths("2", "2 на дроті");
                    // TargetKey не залежить від MerchantIndex: ТестУстройства бачить ту саму ціль, текст не міняється.
                    {
                        bool sb = false; std::string ss; bool sg = false;
                        callFunc(bpo, idxSetParam, { "MerchantIndex", "5" }, sb, ss, sg);
                        tVariant t[2];
                        for (auto& v : t) tVarInit(&v);
                        tVariant tret; tVarInit(&tret);
                        bpo->CallAsFunc(idxTest, &tret, t, 2);
                        const std::string text = (t[0].vt == VTYPE_PWSTR && t[0].pwstrVal)
                            ? u16to8(reinterpret_cast<const wchar_t*>(t[0].pwstrVal), t[0].wstrLen) : std::string{};
                        for (auto& v : t) if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
                        const std::string suffix = "(tcp://127.0.0.1:" + std::to_string(emu.Port()) + ")";
                        std::printf("  РезультатТеста (MerchantIndex змінено): %s\n", text.c_str());
                        CHECK(tret.vt == VTYPE_BOOL && tret.bVal && text.size() >= suffix.size()
                              && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0,
                              "L3-bpo: зміна MerchantIndex не змінює TargetKey (ціль у ТестУстройства та сама)");
                        // Знімок: до наступного Подключить на дріт іде 2, а не змінене значення 5.
                        clearSeen();
                        const bool rb = pay(100.50);
                        CHECK(rb && seenOf("Purchase") == "2",
                              "L3-bpo: значення, змінене після Подключить, не діє до наступного Подключить");
                    }
                    CHECK(reconnectWith(""), "L3-bpo: Подключить з порожнім MerchantIndex -> true");
                    runSevenPaths("0", "порожній -> 0 на дроті");
                    // 0 і нечислове - BAD_INPUT на Подключить, ПолучитьОшибку = 12.
                    { const bool rb = reconnectWith("0");
                      CHECK(!rb && lastErr() == 12, "L3-bpo: MerchantIndex=0 -> Подключить Ложь, BAD_INPUT (12)"); }
                    { const bool rb = reconnectWith("007");
                      CHECK(!rb && lastErr() == 12, "L3-bpo: MerchantIndex=007 (провідний нуль) -> Подключить Ложь, BAD_INPUT (12)"); }
                    { const bool rb = reconnectWith("abc");
                      CHECK(!rb && lastErr() == 12, "L3-bpo: MerchantIndex=abc -> Подключить Ложь, BAD_INPUT (12)"); }
                    // Повертаємо штатний стан для наступних блоків: без мерчанта, підключено, штатні відповіді.
                    CHECK(reconnectWith(""), "L3-bpo: після BAD_INPUT Подключить з порожнім MerchantIndex -> true");
                    emu.OnRequest("Purchase", [](const json&) {
                        return std::string(R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"77",)"
                                           R"("rrn":"555000111","approvalCode":"A12345","pan":"444455**1234",)"
                                           R"("amount":"100.50","receiptText":"СЛІП\nрядок 2"},"error":false})");
                    });
                    emu.OnRequest("Refund", [](const json&) {
                        return std::string(R"({"method":"Refund","params":{"responseCode":"0000","invoiceNumber":"78",)"
                                           R"("rrn":"555000222","approvalCode":"B67890","pan":"444455**1234",)"
                                           R"("amount":"100.50","receiptText":"ПОВЕРНЕННЯ"},"error":false})");
                    });
                    emu.OnRequest("Audit", [](const json&) {
                        return std::string(R"({"method":"Audit","params":{"responseCode":"0000","receipt":"X"},"error":false})");
                    });
                    emu.OnRequest("Verify", [](const json&) {
                        return std::string(R"({"method":"Verify","params":{"responseCode":"0000","receipt":"Z"},"error":false})");
                    });
                }
            }

            // ---- Обрив під час оплати: БПО віддає Ложь + 17, OUT-параметри лишаються порожні ----
            {
                emu.OnRequest("Purchase", [&emu](const json&) -> std::string {
                    emu.DropConnection();          // термінал прийняв оплату й зник
                    return "";
                });
                emu.OnRequest("GetReceiptInfo", [](const json&) {
                    return std::string(R"({"method":"GetReceiptInfo","params":{"responseCode":"0000","invoiceNumber":"88","rrn":"555999000","amount":"100.50"},"error":false})");
                });

                long idxSetId = bpo->FindMethod(L"SetRequestId");
                CHECK(idxSetId >= 0, "L3-bpo: метод УстановитьИдентификаторЗапроса знайдено");
                if (idxSetId >= 0) {
                    // ІН-рядок мусить бути malloc'd (setInStr), інакше VariantHelper::clear()
                    // спробує звільнити чужу пам'ять std::wstring::c_str() -> STATUS_HEAP_CORRUPTION
                    // (див. коментар при оголошенні setInStr вище).
                    tVariant p;
                    setInStr(p, u8to16("req-42"));
                    bpo->CallAsProc(idxSetId, &p, 1);
                    if (p.vt == VTYPE_PWSTR && p.pwstrVal) free(p.pwstrVal);
                }

                long idxPay = bpo->FindMethod(L"PayByPaymentCard");
                tVariant p[7];
                for (int i = 0; i < 7; ++i) tVarInit(&p[i]);
                setInStr(p[0], u8to16(deviceId));       // ИДУстройства - РЕАЛЬНИЙ, інакше CheckDeviceId відхилить ДО Purchase
                p[2].vt = VTYPE_R8; p[2].dblVal = 100.50;   // СуммаОперации - позиція 2 (не 1, там НомерКарты)
                for (int i = 1; i < 7; ++i)
                    if (i != 2) { p[i].vt = VTYPE_PWSTR; p[i].pwstrVal = nullptr; p[i].wstrLen = 0; }
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxPay, &ret, p, 7);
                if (p[0].vt == VTYPE_PWSTR && p[0].pwstrVal) free(p[0].pwstrVal);
                CHECK(ret.vt == VTYPE_BOOL && ret.bVal == false, "L3-bpo: оплата при обриві -> Ложь");
                // OUT-параметри (СсылочныйНомер/КодАвторизации/ТекстСлипЧека) лишаються порожні:
                // класти туди поля чужого чека - та сама підміна іншим каналом (docs/architecture/ecrprivatjson.md §6.7).
                bool outEmpty = true;
                for (int i = 3; i < 7; ++i)
                    if (p[i].vt == VTYPE_PWSTR && p[i].wstrLen > 0) outEmpty = false;
                CHECK(outEmpty, "L3-bpo: OUT-параметри при 17 лишились порожні");

                long idxErr = bpo->FindMethod(L"GetLastError");
                tVariant ep, eret; tVarInit(&ep); tVarInit(&eret);
                ep.vt = VTYPE_PWSTR; ep.pwstrVal = nullptr; ep.wstrLen = 0;
                bpo->CallAsFunc(idxErr, &eret, &ep, 1);
                CHECK(eret.vt == VTYPE_I4 && eret.lVal == 17, "L3-bpo: ПолучитьОшибку = 17 (UNKNOWN_OUTCOME)");

                long idxOutcome = bpo->FindMethod(L"InquireLastOutcome");
                CHECK(idxOutcome >= 0, "L3-bpo: метод ИсходПоследнейОперацииJSON знайдено");
                if (idxOutcome >= 0) {
                    bool rb = false; std::string rs; bool gotStr = false;
                    callFunc(bpo, idxOutcome, {}, rb, rs, gotStr);
                    CHECK(gotStr && !rs.empty(), "L3-bpo: ИсходПоследнейОперацииJSON повернув рядок");
                    json j = json::parse(rs, nullptr, false);
                    CHECK(!j.is_discarded() && j.value("code", std::string{}) == "UNKNOWN_OUTCOME",
                          "L3-bpo: конверт знімка - код 17");
                    // Порожній об'єкт тут (а не j["payload"]["outcome"] напряму) дає дефолтні
                    // значення у .value() нижче, тож негативна верифікація (override прибрано ->
                    // outcome відсутній) дає читаний CHECK-FAIL, а не необроблений виняток
                    // nlohmann (.value() на не-об'єкті кидає type_error.302). Той самий ідіом,
                    // що OutcomeObj у ecr_privatjson_selftest.cpp: contains+is_object, НЕ
                    // .value(..., object()) - інакше дефолт-об'єкт сам проходить перевірку
                    // is_object(), і гілка з відсутнім ключем помилково береться "правдивою".
                    const auto payload = j.is_object() ? j.value("payload", nlohmann::json::object())
                                                        : nlohmann::json::object();
                    const auto oc = (payload.is_object() && payload.contains("outcome") &&
                                      payload["outcome"].is_object())
                        ? payload["outcome"] : nlohmann::json::object();
                    // contains("state") ОБОВ'ЯЗКОВИЙ: без нього предикат вакуумно
                    // істинний — при повністю відсутньому outcome value() дає "", а "" != "none",
                    // і CHECK проходить, нічого не довівши. Текст CHECK-а обіцяє «знімок має стан»,
                    // тож він і мусить падати, коли знімка немає.
                    CHECK(oc.contains("state") && oc.value("state", std::string{}) != "none",
                          "L3-bpo: знімок має стан");
                    // .value() (не oc["intent"]) - те саме застереження: на const json
                    // відсутній ключ у operator[] кидає out_of_range, а не тихо повертає null.
                    const auto intent = oc.value("intent", nlohmann::json::object());
                    CHECK(intent.value("requestId", std::string{}) == "req-42",
                          "L3-bpo: ИдентификаторЗапроса пройшов крізь усі шари");
                }
                // Інваріант (ecrprivatjson.md §7.0): знімок НЕ чіпає lastError - 1С може читати ПолучитьОшибку() і ПІСЛЯ нього.
                // Той самий виклик GetLastError, що вище (свіжі tVariant - OUT-рядок першого виклику не перевикористовуємо).
                {
                    tVariant ep2, eret2; tVarInit(&ep2); tVarInit(&eret2);
                    ep2.vt = VTYPE_PWSTR; ep2.pwstrVal = nullptr; ep2.wstrLen = 0;
                    bpo->CallAsFunc(idxErr, &eret2, &ep2, 1);
                    CHECK(eret2.vt == VTYPE_I4 && eret2.lVal == 17,
                          "L3-bpo: ПолучитьОшибку ПІСЛЯ ИсходПоследнейОперацииJSON - усе ще 17, знімок помилку не чистить");
                }

                // Термінал спільний з наступним блоком (БПО 4000): повертаємо штатний
                // успішний responder Purchase, інакше PayByPaymentCard там теж обірветься.
                emu.OnRequest("Purchase", [](const json&) {
                    return std::string(R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"77",)"
                                       R"("rrn":"555000111","approvalCode":"A12345","pan":"444455**1234",)"
                                       R"("amount":"100.50","receiptText":"СЛІП\nрядок 2"},"error":false})");
                });
            }

            long idxBpoDisc = bpo->FindMethod(L"Disconnect");
            if (idxBpoDisc >= 0 && !deviceId.empty()) {
                bool rb = false; std::string rs; bool gotStr = false;
                callFunc(bpo, idxBpoDisc, { deviceId }, rb, rs, gotStr);
                CHECK(rb, "L3-bpo: Отключить → true");
            }
            pDestroyObject(&bpo);
        }
    }

    // ================= 8) БПО-фасад ревізії 4000 =================
    // Інше сімейство сигнатур: попереду з'являються НомерМерчанта і РеквизитыКартыQR,
    // тож хвіст зсунутий. Перевіряємо саме РОЗКЛАДКУ — помилка на позицію тут була б
    // тихою: жодного винятку, просто не ті дані в чеку. Контракт — bpo-contract.md §2.5.
    {
        IComponentBase* bpo = nullptr;
        pGetClassObject(L"ECRPrivatBPO4000", &bpo);
        CHECK(bpo != nullptr, "L3-bpo4000: компонента ECRPrivatBPO4000 створена через DLL");

        if (bpo) {
            HostConnect bconn;
            HostMemoryManager bmem;
            bpo->Init((void*)&bconn);
            bpo->setMemManager((void*)&bmem);

            long idxRev = bpo->FindMethod(L"GetInterfaceRevision");
            if (idxRev >= 0) {
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxRev, &ret, nullptr, 0);
                long rev = (ret.vt == VTYPE_I4) ? ret.lVal : (long)ret.dblVal;
                CHECK(rev == 4000, "L3-bpo4000: ревізія інтерфейсу == 4000");
            }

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

            long idxSetParam = bpo->FindMethod(L"SetParameter");
            std::string deviceId;
            if (idxSetParam >= 0) {
                bool rb = false; std::string rs; bool gs = false;
                callFunc(bpo, idxSetParam, { "EquipmentType", "ЭквайринговыйТерминал" }, rb, rs, gs);
                callFunc(bpo, idxSetParam, { "TransportKind", "tcp" }, rb, rs, gs);
                callFunc(bpo, idxSetParam, { "Host", "127.0.0.1" }, rb, rs, gs);
                callFunc(bpo, idxSetParam, { "Port", std::to_string(emu.Port()) }, rb, rs, gs);
            }
            long idxConn = bpo->FindMethod(L"Connect");
            if (idxConn >= 0) {
                tVariant p; tVarInit(&p);
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxConn, &ret, &p, 1);
                if (p.vt == VTYPE_PWSTR && p.pwstrVal) {
                    deviceId = u16to8(reinterpret_cast<const wchar_t*>(p.pwstrVal), p.wstrLen);
                    free(p.pwstrVal);
                }
                CHECK(ret.vt == VTYPE_BOOL && ret.bVal, "L3-bpo4000: Подключить → true");
            }

            // Дев'ятка оплати: хвіст із позиції 4, а не 1 як на 3004.
            long idxPay = bpo->FindMethod(L"PayByPaymentCard");
            CHECK(idxPay >= 0, "L3-bpo4000: ОплатитьПлатежнойКартой знайдено");
            if (idxPay >= 0 && !deviceId.empty()) {
                tVariant p[9];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[3].vt = VTYPE_R8; p[3].dblVal = 100.50;

                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxPay, &ret, p, 9);
                CHECK(ret.vt == VTYPE_BOOL && ret.bVal, "L3-bpo4000: ОплатитьПлатежнойКартой → true");
                CHECK(outStr(p[4]) == "444455**1234", "L3-bpo4000: НомерКарты на позиції 4");
                CHECK(outStr(p[5]) == "77",           "L3-bpo4000: НомерЧека на позиції 5");
                CHECK(outStr(p[6]) == "555000111",    "L3-bpo4000: СсылочныйНомер на позиції 6");
                CHECK(outStr(p[7]) == "A12345",       "L3-bpo4000: КодАвторизации на позиції 7");
                CHECK(!outStr(p[8]).empty(),          "L3-bpo4000: ТекстСлипЧека на позиції 8");
                CHECK(p[3].vt == VTYPE_R8 && p[3].dblVal > 100.49 && p[3].dblVal < 100.51,
                      "L3-bpo4000: СуммаОперации на позиції 3, дріб уцілів");
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            // Скасування — десятка. ГОЛОВНЕ: позиція 4 (СуммаОригинальнойОперации)
            // конфігурацією назад НЕ читається, тож фасад не має в неї писати.
            long idxVoid = bpo->FindMethod(L"CancelPaymentByPaymentCard");
            CHECK(idxVoid >= 0, "L3-bpo4000: ОтменитьПлатежПоПлатежнойКарте знайдено");
            if (idxVoid >= 0 && !deviceId.empty()) {
                tVariant p[10];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[3].vt = VTYPE_R8; p[3].dblVal = 100.50;
                p[4].vt = VTYPE_R8; p[4].dblVal = 0.0;      // повне скасування
                setInStr(p[7], u8to16("555000111"));        // СсылочныйНомер

                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxVoid, &ret, p, 10);
                CHECK(ret.vt == VTYPE_BOOL && ret.bVal,
                      "L3-bpo4000: скасування виконано (поверненням за RRN)");
                CHECK(p[4].vt == VTYPE_R8 && p[4].dblVal == 0.0,
                      "L3-bpo4000: СуммаОригинальнойОперации НЕ перезаписана (IN-only)");
                CHECK(outStr(p[5]) == "444455**1234", "L3-bpo4000: НомерКарты на позиції 5");
                CHECK(outStr(p[6]) == "78",           "L3-bpo4000: НомерЧека на позиції 6");
                CHECK(outStr(p[8]) == "B67890",       "L3-bpo4000: КодАвторизации на позиції 8");
                CHECK(!outStr(p[9]).empty(),          "L3-bpo4000: ТекстСлипЧека на позиції 9");
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            // Часткове скасування не вміємо: ненульова СуммаОригинальнойОперации
            // має дати явну відмову, а не скасування на іншу суму.
            if (idxVoid >= 0 && !deviceId.empty()) {
                tVariant p[10];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[3].vt = VTYPE_R8; p[3].dblVal = 50.0;
                p[4].vt = VTYPE_R8; p[4].dblVal = 100.50;   // часткове
                setInStr(p[7], u8to16("555000111"));

                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxVoid, &ret, p, 10);
                CHECK(ret.vt == VTYPE_BOOL && !ret.bVal,
                      "L3-bpo4000: часткове скасування явно відхилено");
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            // Відмова банку на 4000 іде тією самою спільною точкою -> 19.
            long idxErr4000 = bpo->FindMethod(L"GetLastError");
            if (idxPay >= 0 && idxErr4000 >= 0 && !deviceId.empty()) {
                emu.OnRequest("Purchase", [](const json&) {
                    return std::string(R"({"method":"Purchase","params":{"responseCode":"0005"},"error":true,"errorDescription":"Declined"})");
                });
                tVariant p[9];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[3].vt = VTYPE_R8; p[3].dblVal = 100.50;
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxPay, &ret, p, 9);
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
                tVariant ep, eret; tVarInit(&ep); tVarInit(&eret);
                bpo->CallAsFunc(idxErr4000, &eret, &ep, 1);
                if (ep.vt == VTYPE_PWSTR && ep.pwstrVal) free(ep.pwstrVal);
                CHECK(ret.vt == VTYPE_BOOL && !ret.bVal && eret.vt == VTYPE_I4 && eret.lVal == 19,
                      "L3-bpo4000: відмова банку -> Ложь, 19");
            }

            // Методи, яких термінал не вміє, зареєстровані й чесно відмовляють.
            long idxCash = bpo->FindMethod(L"PayByPaymentCardWithCashWithdrawal");
            CHECK(idxCash >= 0, "L3-bpo4000: ОплатитьПлатежнойКартойCВыдачейНаличных зареєстровано");
            if (idxCash >= 0 && !deviceId.empty()) {
                tVariant p[10];
                for (auto& v : p) tVarInit(&v);
                setInStr(p[0], u8to16(deviceId));
                p[3].vt = VTYPE_R8; p[3].dblVal = 100.0;
                p[4].vt = VTYPE_R8; p[4].dblVal = 50.0;
                tVariant ret; tVarInit(&ret);
                bpo->CallAsFunc(idxCash, &ret, p, 10);
                CHECK(ret.vt == VTYPE_BOOL && !ret.bVal,
                      "L3-bpo4000: видача готівки чесно відмовила");
                for (auto& v : p)
                    if (v.vt == VTYPE_PWSTR && v.pwstrVal) free(v.pwstrVal);
            }

            long idxList = bpo->FindMethod(L"GetCardTransactions");
            CHECK(idxList >= 0, "L3-bpo4000: ПолучитьОперацииПоКартам зареєстровано");

            long idxDisc = bpo->FindMethod(L"Disconnect");
            if (idxDisc >= 0 && !deviceId.empty()) {
                bool rb = false; std::string rs; bool gs = false;
                callFunc(bpo, idxDisc, { deviceId }, rb, rs, gs);
                CHECK(rb, "L3-bpo4000: Отключить → true");
            }
            pDestroyObject(&bpo);
        }
    }

    TestOriginalRef(pGetClassObject, pDestroyObject, emu, 3004);
    TestOriginalRef(pGetClassObject, pDestroyObject, emu, 4000);
    TestAsyncResultVisibility(pGetClassObject, pDestroyObject, emu, /*direct=*/true);
    TestAsyncResultVisibility(pGetClassObject, pDestroyObject, emu, /*direct=*/false);
    {
        std::thread standard([&] { TestStandard(pGetClassObject, pDestroyObject); });   // свої емулятори й об'єкти
        TestSsiAndDisconnect(pGetClassObject, pDestroyObject);
        standard.join();
    }

    // 9) Прибирання: знищити об'єкт компоненти й вивантажити DLL.
    pDestroyObject(&comp);
    FreeLibrary(h);
    emu.Stop();

    std::printf(g_failed ? "\nFAILED: %d\n" : "\nOK\n", g_failed.load());
    return g_failed ? 1 : 0;
}

#endif // _WIN32
