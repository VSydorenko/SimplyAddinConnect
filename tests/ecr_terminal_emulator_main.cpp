// Standalone-емулятор термінала ПриватБанк для тестування З 1С без обладнання.
// Слухає TCP (default 2000), відповідає скриптованими JSON зі специфікації.
// pch НЕ підключаємо (правило tests/).
//
// Два призначення, які тримають форму цього файлу:
//  1) відлуння чека — те, що емулятор віддає в GetReceiptInfo, мусить збігатися з тим, що
//     він «провів» останнім Purchase, інакше каса, звіряючи facts зі своїм наміром
//     (docs/integration-1c/ecr-privatjson.md §3.6), детерміновано вирішує про гроші навпаки;
//  2) керування режимами з консолі — обрив, мовчання, відмова, зайнятість — щоб тестувальник
//     з 1С відтворював аварійні гілки без перезапуску інструмента.
#include "support/ConsoleLine.h"
#include "support/TerminalEmulator.h"
#include <windows.h>                    // SetConsoleOutputCP
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <chrono>

// Код відмови для режиму `reject`. Узято з протоколу: §5.1.2 окремо каже, що за деяких
// responseCode (наприклад 05, 96) чек на касу ПЕРЕДАЄТЬСЯ, лише без частини атрибутів, —
// тобто це відмова хоста, а не аварія термінала. Саме така відмова й потрібна, щоб із 1С
// дістати відмову банку, а разом з обривом - чек із кодом відмови: вердикт review (інструкція для 1С §6.5). Коди 10xx (error:true, скорочена відповідь) - це вже помилка термінала, а не відмова банку.
static const char* const kDeclineCode = "05";           // стара пара для reject-soft (error:false + "05")
static const char* const kProtocolDeclineCode = "0005"; // типовий код `reject` за протоколом (зразок, рядки 452-463)
static const char* const kWithdrawFailCode = "1000";    // типовий код `withdraw-fail`: error:true, доля невідома
// Режим `complete`: «Transaction is already complete» (протокол, рядок 429). Драйвер віддає його як
// TERMINAL_ERROR (число 20) з deviceCode 1008 - сигнал каси, що операцію вже проведено.
static const char* const kAlreadyCompleteCode = "1008";

// Останній «проведений» чек. Рядки читають і responder-и (кілька worker-потоків емулятора),
// і консольний потік — тому лише під м'ютексом, копіями назовні.
struct Receipt {
    bool        has = false;
    std::string amount;
    std::string invoiceNumber;
    std::string rrn;
    std::string date;
    std::string time;
    std::string responseCode;
    std::string txnType;
    std::string trnStatus;
    std::string pan;             ///< маскований номер картки, як у протоколі §5.30
    std::string approvalCode;    ///< лише в оплати: повернення N950 віддає порожнім
    std::string rrnExt;          ///< так само
    std::string merchantId;      ///< індекс мерчанта із запиту (Purchase/Refund); Withdrawal успадковує
};

// Спільний стан емулятора: прогрес статусу операції, переривання, режими з консолі
// й останній чек. Дає змогу тестувати опитування статусу, interrupt
// та аварійні гілки — на відміну від миттєвих відповідей, коли операція завершується
// раніше, ніж касир чи тест встигне щось побачити.
struct EmuState {
    std::atomic<int>  statusCode{0};       // поточний getLastStatMsgCode (0 = спокій)
    std::atomic<bool> interruptFlag{false};

    std::atomic<bool> silent{false};       // Ping без відповіді (сокет живий) → код 18 у 1С
    std::atomic<bool> reject{false};       // Purchase/Refund: error:true + rejectCode; GetReceiptInfo: error:false + rejectCode
    std::atomic<bool> rejectSoft{false};   // стара пара error:false + "05" (порушення протоколу) у Purchase/Refund
    std::atomic<bool> withdrawDrop{false}; // Withdrawal: обрив з'єднання замість відповіді
    std::atomic<bool> alreadyComplete{false}; // Purchase/Refund: error:true + 1008, НОВОГО чека не фіксує
    std::atomic<int>  waitCardMs{2400};    // скільки триває стан 9 (очікування картки)
    std::atomic<int>  busyCode{-1};        // -1 = вимкнено; інакше утримуваний getLastStatMsgCode
    std::atomic<long long> invoiceSeq{1000};   // монотонний номер чека (перший буде 1001)

    mutable std::mutex mutex;
    Receipt receipt;
    std::string rejectCode = kProtocolDeclineCode;  // під mutex
    std::string partialAmount;                      // під mutex; порожньо = partial off
    std::string withdrawFailCode;                   // під mutex; порожньо = Withdrawal успішний
    std::string lastMerchantId;                     // під mutex; для status

    std::string RejectCode() const { std::lock_guard<std::mutex> lk(mutex); return rejectCode; }
    void SetRejectCode(const std::string& c) { std::lock_guard<std::mutex> lk(mutex); rejectCode = c; }
    std::string Partial() const { std::lock_guard<std::mutex> lk(mutex); return partialAmount; }
    void SetPartial(const std::string& a) { std::lock_guard<std::mutex> lk(mutex); partialAmount = a; }
    std::string WithdrawFail() const { std::lock_guard<std::mutex> lk(mutex); return withdrawFailCode; }
    void SetWithdrawFail(const std::string& c) { std::lock_guard<std::mutex> lk(mutex); withdrawFailCode = c; }
    void NoteMerchant(const std::string& m) { std::lock_guard<std::mutex> lk(mutex); lastMerchantId = m; }
    std::string LastMerchant() const { std::lock_guard<std::mutex> lk(mutex); return lastMerchantId; }
    // Часткове схвалення: чек, який ПОТІМ віддасть GetReceiptInfo, мусить показувати схвалену суму.
    void ApplyPartial(const std::string& amount) {
        std::lock_guard<std::mutex> lk(mutex);
        if (receipt.has) { receipt.responseCode = "0010"; receipt.amount = amount; }
    }

    Receipt Snapshot() const { std::lock_guard<std::mutex> lk(mutex); return receipt; }
    void Store(const Receipt& r) { std::lock_guard<std::mutex> lk(mutex); receipt = r; }
    void SetCode(const std::string& rc) {
        std::lock_guard<std::mutex> lk(mutex);
        if (receipt.has) receipt.responseCode = rc;
    }
};

// Збірка кадру відповіді. Через nlohmann, а не конкатенацією: у amount приходить текст
// від каси, і сирий склейкою його в JSON заганяти не можна.
static std::string Frame(const std::string& method, const nlohmann::json& params,
                         bool error = false, const std::string& descr = "") {
    nlohmann::json j;
    j["method"]           = method;
    j["step"]             = 0;
    j["params"]           = params;
    j["error"]            = error;
    j["errorDescription"] = descr;
    return j.dump();
}

// Поля, стани й формат номерів - як у живого N950 (tests/data/ecr_privat/live-n950-20260829/run.jsonl): звіряє їх
// tools/check-kits.py у гейті, там же перелік свідомих відмінностей. Чого в еталоні немає (Withdrawal, відмова,
// часткове схвалення, звіти) - за протоколом.
//
// Зафіксувати новий чек. Формат date/time - протокол §5.30, N950 віддає такий самий
// (docs/ECR_Privat_JSON_Protokol.md, рядки 2115-2135): date = DD.MM.YYYY, time = HH:MM:SS.
static Receipt MakeReceipt(EmuState& st, const std::string& amount, const std::string& txnType,
                           const std::string& merchantId = std::string{}) {
    const std::time_t t = std::time(nullptr);
    std::tm tmv{};
    localtime_s(&tmv, &t);
    char dbuf[16] = {0}, tbuf[16] = {0}, rbuf[16] = {0};
    std::strftime(dbuf, sizeof(dbuf), "%d.%m.%Y", &tmv);
    std::strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &tmv);
    std::strftime(rbuf, sizeof(rbuf), "%m%d%H%M%S", &tmv);   // 10 цифр часу транзакції

    const long long seq = ++st.invoiceSeq;
    char tail[4] = {0}, number[16] = {0}, code[8] = {0};
    std::snprintf(tail, sizeof(tail), "%02d", static_cast<int>(seq % 100));
    std::snprintf(number, sizeof(number), "%010lld", seq);                         // N950: 10 цифр
    std::snprintf(code, sizeof(code), "%06d", static_cast<int>(seq % 1000000));

    Receipt r;
    r.has           = true;
    r.amount        = amount;
    r.invoiceNumber = number;
    r.rrn           = std::string(rbuf) + tail;   // 12 цифр, різні на кожну оплату; повернення бере RRN оплати
    r.date          = dbuf;
    r.time          = tbuf;
    r.responseCode  = "0000";
    r.txnType       = txnType;
    r.trnStatus     = (txnType == "3") ? "4" : "1";   // Withdrawal: орієнтир із BPOS-переліку (протокол, ~599), на залізі не звірено
    r.merchantId    = merchantId;
    if (txnType == "1") { r.approvalCode = code; r.rrnExt = std::string("90") + rbuf; }
    // Маска N950: перші 4 й останні 4 цифри. Картка одна на всі операції, повернення йде на неї ж.
    r.pan           = "4731********0001";
    return r;
}

// responseCode, який віддаємо ЗАРАЗ. Режим reject накриває збережений код на момент
// відповіді (а не на момент фіксації) — так Purchase і GetReceiptInfo завжди узгоджені
// між собою, у якому б порядку тестувальник не вмикав режим.
static std::string CodeNow(const EmuState& st, const Receipt& r) {
    if (st.reject.load())     return st.RejectCode();
    if (st.rejectSoft.load()) return kDeclineCode;
    return r.responseCode;
}

// merchantId із запиту: індекс мерчанта термінала (протокол, рядки 492, 633). Рядок або число.
static std::string MerchantOf(const nlohmann::json& q) {
    if (!q.contains("params") || !q["params"].is_object() || !q["params"].contains("merchantId")) return "<немає>";
    const auto& v = q["params"]["merchantId"];
    return v.is_string() ? v.get<std::string>() : v.dump();
}

// Номер мерчанта банку, який термінал віддає в полі `merchant` (протокол, рядок 562):
// емулятор будує його з індексу, щоб тестувальник бачив, який мерчант дійшов.
static std::string MerchantNumber(const std::string& merchantId) { return "EMU0000" + merchantId; }

// Відповідь фінансової операції. Відмова за протоколом (reject): error:true, responseCode, чек і
// errorDescription - як у зразку рядків 452-463. reject-soft лишає error:false (порушення протоколу).
// Чек розміткою, як у N950: ті самі теги, class, id і рядки-мітки в тому самому порядку, решта вигадана.
static std::string ReceiptMarkup(const Receipt& r, bool copy) {
    const bool refund = r.txnType == "5";
    const auto pair = [](const char* leftId, const std::string& left, const char* rightId, const std::string& right) {
        return "<div class=\"block5\"><div class=\"pull-left\" id=\"" + std::string(leftId) + "\"> " + left
            + "</div><div class=\"pull-right\" id=\"" + rightId + "\"> " + right + " </div></div>";
    };
    std::string out = R"(<div class="receipt"><div class="font-xl">ПРИВАТБАНК</div><div class="font-xs" id="receipt_header">)"
        "     ТЕСТОВИЙ МЕРЧАНТ<br/>        вул.Тестова 1<br/>         ЄДРПОУ: 00000000<br/> </div>";
    if (copy) out += R"(<div class="copy block overline underline">Копія</div>)";
    out += R"(<div class="oper" id="oper">)" + std::string(refund ? "ЗАЯВКА НА ПОВЕРНЕННЯ" : r.txnType == "3" ? "СКАСУВАННЯ" : "ОПЛАТА")
        + R"(</div><div class="block" id="report_info"> <div class="block font-xl" id="amount">Сума: )" + r.amount + " грн.</div>";
    if (refund)
        out += R"(<div class="block font-xxs" id="infoblock_top">Буде зарахована на карту<br />після оплати повернення<br />)"
               "торговою точкою</div>";
    else out += "     </div>";
    out += R"(<div class="block5">Підпис власника картки не потрібен</div><div class="block5 align-right"> </div>)"
           R"(<div class="block" id="masked_pan"> VISA CREDIT )" + r.pan + R"(</div><div class="block mt-10" id="aid"> AID: A0000000031010 </div>)"
           R"(<div class="block mb0 font-s">)"
        + pair("datetime", r.date + " " + r.time, "receipt_id", "Чек № " + r.invoiceNumber + " (Пакет: 1)")
        + pair("merchant", "Мерчант: " + MerchantNumber(r.merchantId) + " ", "terminal_name", "Термінал № " + MerchantNumber(r.merchantId))
        + pair("approval_code", "Код авторизації: " + r.approvalCode + " ", "rrn", "RRN: " + r.rrn)
        + (refund ? "</div></div></div>" : "</div></div>");
    return out;
}

// Ідентифікатор сеансу в тексті скасування (вигляд - як у N950).
static std::string CancelledText(const std::string& amount) {
    char sum[24] = {0};
    std::snprintf(sum, sizeof(sum), "%.2f", std::atof(amount.c_str()));
    std::string shortSum = sum;                      // N950 друкує суму без зайвих нулів: 1.0
    if (shortSum.back() == '0') shortSum.pop_back();
    return "Oперація скасов. Сума: " + shortSum + " UAH. SessionId: PAXSESSIONEMU000000001-000000000000000000000001";
}

static std::string FinancialFrame(const EmuState& st, const char* method, const Receipt& cur) {
    const std::string code = CodeNow(st, cur);
    nlohmann::json p = {
        {"responseCode",  code},
        {"invoiceNumber", cur.invoiceNumber},
        {"rrn",           cur.rrn},
        {"amount",        cur.amount},
        {"pan",           cur.pan},
        {"date",          cur.date},
        {"time",          cur.time},
        {"txnType",       cur.txnType},
        {"merchant",      MerchantNumber(cur.merchantId)}};
    if (!st.reject.load()) {
        const bool refund = cur.txnType == "5";
        p.update({
            {"adv", refund ? "ПриватБанк." : R"({"er":false,"natr":"e0a000000000001"})"}, {"adv2p", "Беремо i робимо!"},
            {"approvalCode", cur.approvalCode}, {"bankAcquirer", "ПриватБанк"}, {"captureReference", ""},
            {"cardExpiryDate", "2812"}, {"cardHolderName", ""}, {"discount", "0.00"},
            {"hstFld63Sf89", refund ? "ЗАЯВКА НА ПОВЕРНЕННЯ\nПРИЙНЯТА\nID ЗАЯВКИ: 0000000001\nПОВЕРНЕННЯ " + cur.amount
                                          + "\nТЕРМIНАЛ: " + MerchantNumber(cur.merchantId) + "\n" + cur.date : ""},
            {"issuerName", "Visa Credit"}, {"paymentSystem", "VISA"}, {"posConditionCode", "00"}, {"posEntryMode", "071"},
            {"processingCode", "000000"}, {"receipt", ReceiptMarkup(cur, false)}, {"rrnExt", cur.rrnExt},
            {"terminalId", MerchantNumber(cur.merchantId)}, {"track1", ""}, {"trnStatus", cur.trnStatus}});
        if (!refund) p["signVerif"] = "0";
    }
    if (st.reject.load()) {
        p["receipt"] = "ЕМУЛЯТОР\nАВТОРИЗАЦІЮ ВІДХИЛЕНО!\nКОД " + code;
        return Frame(method, p, true, "ВІДХИЛЕНО! (емулятор, код " + code + ")");
    }
    return Frame(method, p);
}

// Відповідь режиму `complete`: термінал відмовляє в повторі, бо операцію вже проведено. Чек
// ПОПЕРЕДНЬОЇ операції лишається як є - саме його потім віддасть GetReceiptInfo для звірки.
static std::string AlreadyCompleteFrame(const char* method) {
    std::printf("  -> complete: %s відповідає error:true, responseCode %s (чек не змінено)\n",
                method, kAlreadyCompleteCode);
    std::fflush(stdout);
    return Frame(method, nlohmann::json{{"responseCode", kAlreadyCompleteCode}}, true,
                 "Transaction is already complete (емулятор)");
}

static void PrintReceipt(const char* prefix, const Receipt& r) {
    if (!r.has) { std::printf("%s чека ще не було\n", prefix); std::fflush(stdout); return; }
    std::printf("%s amount=%s invoiceNumber=%s rrn=%s pan=%s date=%s time=%s responseCode=%s txnType=%s merchantId=%s\n",
                prefix, r.amount.c_str(), r.invoiceNumber.c_str(), r.rrn.c_str(), r.pan.c_str(),
                r.date.c_str(), r.time.c_str(), r.responseCode.c_str(), r.txnType.c_str(),
                r.merchantId.empty() ? "-" : r.merchantId.c_str());
    std::fflush(stdout);
}

static void PrintHelp() {
    std::printf(
        "\nКоманди емулятора:\n"
        "  drop            розірвати активне з'єднання (обрив у польоті); наступний accept\n"
        "                  емулятор робить сам - драйвер реконектиться в живий емулятор\n"
        "  dropafter       закрити з'єднання ОДРАЗУ після наступної відповіді\n"
        "                  (\"термінал відповів і зник\")\n"
        "  silent on|off   Ping лишається без відповіді, сокет живий -> у 1С код 18\n"
        "                  RECONNECTING. ⚠️ ВМИКАТИ ПІСЛЯ Подключить: хендшейк теж іде\n"
        "                  Ping-ом, і при silent on підключення просто не відбудеться.\n"
        "                  Код 18 видно після реконекту, тобто зв'язка: silent on -> drop\n"
        "  reject [код]    відмова хоста ЗА ПРОТОКОЛОМ (типово %s): Purchase/Refund -> error:true,\n"
        "                  responseCode, чек, errorDescription; GetReceiptInfo -> error:false + той\n"
        "                  самий код (з drop - вердикт review, інструкція для 1С §6.5). Код, напр. 0017 - перевірка колізії з 1С\n"
        "  reject off      зняти відмову (reject on = reject без коду)\n"
        "  reject-soft on|off  стара пара error:false + \"%s\" у Purchase/Refund: НАВМИСНЕ порушення\n"
        "                  протоколу, щоб побачити protocolViolation у компоненті\n"
        "  partial <сума>  Purchase/Refund віддають 0010, error:false, amount=<сума> (часткове\n"
        "                  схвалення, напр. partial 50.00); оплату компонента скасовує через\n"
        "                  Withdrawal, повернення скасувати не можна (у 1С - 23)\n"
        "  partial off     зняти часткове схвалення\n"
        "  withdraw-fail [код]  Withdrawal відповідає відмовою: без коду error:true + 1000 (доля\n"
        "                  невідома -> 24), з кодом 1..999 - відмова банку (напр. 5 -> 0005 -> 23)\n"
        "  withdraw-fail off    Withdrawal знову успішний (чек txnType 3, trnStatus 4, 0000)\n"
        "  withdraw-drop on|off Withdrawal: обрив з'єднання замість відповіді (-> 24)\n"
        "  complete on|off Purchase/Refund -> error:true + 1008 \"Transaction is already complete\"\n"
        "                  (у 1С - 20, deviceCode 1008); нового чека не фіксує - GetReceiptInfo\n"
        "                  віддає чек попередньої операції. reject/partial при цьому не діють\n"
        "  merchantId      останній merchantId із Purchase/Refund/Audit/Verify (також у status);\n"
        "                  у відповідях поле merchant = EMU0000<індекс>\n"
        "  busy <код>      утримувати getLastStatMsgCode = <код> (напр. busy 3);\n"
        "  wait <мс>       скільки триває стан 9, очікування картки (типово 2400)\n"
        "  busy off        зняти утримання - статус знову йде за ходом операції\n"
        "  status          поточні режими й останній чек\n"
        "  help            цей список\n"
        "  quit            вихід\n\n", kProtocolDeclineCode, kDeclineCode);
    std::fflush(stdout);
}

static void PrintStatus(const EmuState& st) {
    const std::string partial = st.Partial(), wf = st.WithdrawFail(), merch = st.LastMerchant();
    std::printf("Режими: silent=%s reject=%s(%s) reject-soft=%s busy=%s partial=%s withdraw-fail=%s withdraw-drop=%s complete=%s\n",
                st.silent.load() ? "on" : "off",
                st.reject.load() ? "on" : "off", st.RejectCode().c_str(),
                st.rejectSoft.load() ? "on" : "off",
                st.busyCode.load() < 0 ? "off" : std::to_string(st.busyCode.load()).c_str(),
                partial.empty() ? "off" : partial.c_str(),
                wf.empty() ? "off" : wf.c_str(),
                st.withdrawDrop.load() ? "on" : "off",
                st.alreadyComplete.load() ? "on" : "off");
    std::printf("Останній merchantId: %s\n", merch.empty() ? "-" : merch.c_str());
    PrintReceipt("Останній чек:", st.Snapshot());
}

// on/off-аргумент команди. Повертає false, якщо аргумент не розпізнано.
static bool ParseOnOff(const std::string& arg, bool& value) {
    if (arg == "on" || arg == "1")  { value = true;  return true; }
    if (arg == "off" || arg == "0") { value = false; return true; }
    return false;
}

// Рядок із minLen..maxLen цифр.
static bool IsDigits(const std::string& s, size_t minLen, size_t maxLen) {
    if (s.size() < minLen || s.size() > maxLen) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    return true;
}

// Сума протоколу: цифри, за потреби крапка й 1-2 цифри копійок ("50", "50.00").
static bool IsAmount(const std::string& s) {
    const size_t dot = s.find('.');
    if (dot == std::string::npos) return IsDigits(s, 1, 12);
    return IsDigits(s.substr(0, dot), 1, 12) && IsDigits(s.substr(dot + 1), 1, 2);
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);        // вивід у UTF-8 (кирилиця замість крякозябрів)
    int port = (argc > 1) ? std::atoi(argv[1]) : 2000;
    EmuState st;
    TerminalEmulator emu;
    emu.SetLog([](const std::string& s){ std::printf("%s\n", s.c_str()); std::fflush(stdout); });
    // Ping — єдина точка, якої стосується silent: порожня відповідь означає «мовчимо»,
    // сокет при цьому лишається живим (TerminalEmulator.cpp: responder без відповіді).
    emu.OnRequest("PingDevice", [&st](const nlohmann::json&) -> std::string {
        if (st.silent.load()) return std::string{};
        return R"({"method":"PingDevice","step":0,"params":{"code":"00","responseCode":"0000"},"error":false,"errorDescription":""})";
    });
    emu.OnRequest("ServiceMessage", [&st](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","step":0,"params":{"msgType":"identify","result":"true","vendor":"PAX","model":"s800"},"error":false,"errorDescription":""})";
        if (mt == "getLastStatMsgCode") {
            const int held = st.busyCode.load();
            const int code = (held >= 0) ? held : st.statusCode.load();
            return std::string(R"({"method":"ServiceMessage","step":0,"params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":")")
                + std::to_string(code) + R"("},"error":false,"errorDescription":""})";
        }
        if (mt == "interrupt") { st.interruptFlag.store(true); return R"({"method":"ServiceMessage","step":0,"params":{"msgType":"interruptTransmitted"},"error":false,"errorDescription":"Операція була перервана за запитом користувача або системи."})"; }
        // Маски мерчантів - приклад протоколу §6.5; перша - та, з якої починається version нижче.
        if (mt == "getMaskList") return R"({"method":"ServiceMessage","step":0,"params":{"1":"TESTKKM0","2":"TESTKKM1","3":"X1110B6L","msgType":"getMaskList"},"error":false,"errorDescription":""})";
        return R"({"method":"ServiceMessage","step":0,"params":{"msgType":"methodNotImplemented"},"error":true,"errorDescription":"Not implemented"})";
    });
    emu.OnRequest("CheckConnection", [](const nlohmann::json&){ return R"({"method":"CheckConnection","step":0,"params":{"code":"00","responseCode":"0000"},"error":false,"errorDescription":""})"; });
    // version - приклад протоколу §5.8: «ПЗ» + «маска мерчанта + с/н» (серійний номер - 00CT22927302).
    emu.OnRequest("GetTerminalInfo", [](const nlohmann::json&){ return R"({"method":"GetTerminalInfo","step":0,"params":{"version":"TE7E132 TESTKKM000CT22927302"},"error":false,"errorDescription":""})"; });
    // Хід операції на екрані термінала: стани N950, переривається interrupt-ом. Дає вікно для опитування статусу
    // й запиту interrupt. false - перервано; тоді термінал ще трохи показує 9, далі 10, і лише потім відповідає.
    const auto show = [&st](std::initializer_list<int> states) {
        const auto hold = [&st](int code, int ms, bool breakable) {
            st.statusCode.store(code);
            for (int left = ms; left > 0; left -= 50) {
                if (breakable && st.interruptFlag.load()) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return true;
        };
        bool done = true;
        for (const int code : states)
            if (done) done = hold(code, code == 9 ? st.waitCardMs.load() : 800, true);
        if (!done) { hold(st.statusCode.load(), 800, false); hold(10, 900, false); }
        st.statusCode.store(0);
        return done;
    };
    const auto cancelled = [&st](const char* method, const std::string& amount) {
        st.SetCode("1001");              // чек лишається, але зі скасуванням
        return Frame(method, nlohmann::json{{"responseCode", "1001"}}, true, CancelledText(amount));
    };
    // Purchase — РЕАЛІСТИЧНИЙ: ~5 с, стани 9→3→10→5 (картка → авторизація → проведення → друк чека).
    emu.OnRequest("Purchase", [&st, show, cancelled](const nlohmann::json& q) -> std::string {
        std::string amount = q.contains("params") ? q["params"].value("amount", std::string{}) : std::string{};
        if (st.alreadyComplete.load()) return AlreadyCompleteFrame("Purchase");
        st.interruptFlag.store(false);
        // ФАКТИ ЧЕКА ФІКСУЄМО ТУТ, ДО ЦИКЛУ. При обриві в польоті відповідь Purchase до каси
        // не дійде НІКОЛИ, а термінал операцію вже веде - саме це й моделюємо. Після реконекту
        // GetReceiptInfo віддасть ці самі amount/rrn, і звірка каси зійдеться.
        const std::string merchantId = MerchantOf(q);
        st.NoteMerchant(merchantId);
        const Receipt rec = MakeReceipt(st, amount, "1", merchantId);
        st.Store(rec);
        PrintReceipt("[ЧЕК] Purchase зафіксовано:", rec);

        if (!show({9, 3, 10, 5})) return cancelled("Purchase", amount);
        // Режими могли змінитись за цей час, тому partial читаємо тут. Часткове схвалення (протокол,
        // рядок 449: RC=10 -> error:false) ховається за відмовою: reject/reject-soft старші.
        const std::string partial = st.Partial();
        if (!partial.empty() && !st.reject.load() && !st.rejectSoft.load()) {
            st.ApplyPartial(partial);
            PrintReceipt("[ЧЕК] Purchase: часткове схвалення:", st.Snapshot());
        }
        return FinancialFrame(st, "Purchase", st.Snapshot());
    });
    // Refund фіксує чек так само, як Purchase, але як N950 (tests/data/ecr_privat/live-n950-20260829/run.jsonl):
    // RRN оплати із запиту, txnType "5"
    // (у протоколі §5.2 - "2"), номер чека свій. Без власного чека після
    // обриву на поверненні GetReceiptInfo віддав би чек ПОПЕРЕДНЬОЇ оплати, і каса вирішила б
    // «чек не наш» там, де гроші реально пішли.
    emu.OnRequest("Refund", [&st, show, cancelled](const nlohmann::json& q) -> std::string {
        std::string amount = q.contains("params") ? q["params"].value("amount", std::string{}) : std::string{};
        const std::string merchantId = MerchantOf(q);
        st.NoteMerchant(merchantId);
        if (st.alreadyComplete.load()) return AlreadyCompleteFrame("Refund");
        Receipt rec = MakeReceipt(st, amount, "5", merchantId);
        const std::string saleRrn = q.contains("params") ? q["params"].value("rrn", std::string{}) : std::string{};
        if (!saleRrn.empty()) rec.rrn = saleRrn;
        st.Store(rec);
        PrintReceipt("[ЧЕК] Refund зафіксовано:", rec);
        st.interruptFlag.store(false);
        if (!show({3, 9, 3, 10, 5})) return cancelled("Refund", amount);
        // Часткове повернення (RC 10, error:false) - те саме правило старшинства, що в Purchase:
        // reject/reject-soft накривають partial. Чек показує фактично повернену суму.
        const std::string partial = st.Partial();
        if (!partial.empty() && !st.reject.load() && !st.rejectSoft.load()) {
            st.ApplyPartial(partial);
            PrintReceipt("[ЧЕК] Refund: часткове схвалення:", st.Snapshot());
        }
        return FinancialFrame(st, "Refund", st.Snapshot());
    });
    // Withdrawal (протокол §5.3): скасування за invoiceNumber, мерчанта в запиті немає. Успіх фіксує
    // чек txnType "3" (§5.30) із сумою скасовуваного чека, trnStatus "4" і віддає 0000. Емулятор тримає
    // один чек, тож скасовує завжди його суму (як GetReceiptInfo - лише останній); про розбіжність кажемо.
    emu.OnRequest("Withdrawal", [&st, &emu](const nlohmann::json& q) -> std::string {
        const std::string asked = q.contains("params") ? q["params"].value("invoiceNumber", std::string{}) : std::string{};
        const Receipt last = st.Snapshot();
        std::printf("[Withdrawal] invoiceNumber=%s (останній чек емулятора: %s)\n", asked.c_str(),
                    last.has ? last.invoiceNumber.c_str() : "-");
        std::fflush(stdout);
        if (st.withdrawDrop.load()) {
            std::printf("  -> withdraw-drop: розриваю з'єднання замість відповіді\n");
            std::fflush(stdout);
            emu.DropConnection();
            return std::string{};
        }
        const std::string failCode = st.WithdrawFail();
        if (!failCode.empty()) {
            std::printf("  -> withdraw-fail: error:true, responseCode=%s\n", failCode.c_str());
            std::fflush(stdout);
            return Frame("Withdrawal", nlohmann::json{{"responseCode", failCode}}, true,
                         "Withdrawal відхилено (емулятор, код " + failCode + ")");
        }
        const Receipt rec = MakeReceipt(st, last.has ? last.amount : std::string("0.00"), "3", last.merchantId);
        st.Store(rec);
        PrintReceipt("[ЧЕК] Withdrawal зафіксовано:", rec);
        return Frame("Withdrawal", nlohmann::json{
            {"responseCode",  "0000"},
            {"invoiceNumber", rec.invoiceNumber},
            {"rrn",           rec.rrn},
            {"amount",        rec.amount},
            {"pan",           rec.pan},
            {"date",          rec.date},
            {"time",          rec.time},
            {"merchant",      MerchantNumber(rec.merchantId)}});
    });
    // GetReceiptInfo — відлуння останньої фінансової операції. Поля за протоколом §5.30.
    emu.OnRequest("GetReceiptInfo", [&st](const nlohmann::json& q) -> std::string {
        const Receipt r = st.Snapshot();
        if (!r.has) {
            // Операцій ще не було. Заглушка з ПОРОЖНІМИ полями: вигаданий invoiceNumber збивав би
            // звірку каси - вона побачила б «чужий чек» там, де чека просто немає.
            return Frame("GetReceiptInfo", nlohmann::json{
                {"responseCode", "0000"}, {"invoiceNumber", ""}, {"amount", ""}, {"rrn", ""},
                {"pan", ""}, {"date", ""}, {"time", ""}, {"txnType", ""}, {"trnStatus", ""}});
        }
        // Емулятор тримає ОДИН чек (реальний термінал - пакет). Запит на конкретний номер
        // обслуговуємо останнім чеком, але кажемо про це вголос, щоб не збивати з пантелику.
        const std::string asked = q.contains("params") ? q["params"].value("invoiceNumber", std::string{}) : std::string{};
        if (!asked.empty() && asked != "0" && asked != r.invoiceNumber) {
            std::printf("  -> запит чека %s, емулятор тримає лише останній (%s) - віддаємо його\n",
                        asked.c_str(), r.invoiceNumber.c_str());
            std::fflush(stdout);
        }
        nlohmann::json p{
            {"responseCode",  CodeNow(st, r)},
            {"invoiceNumber", r.invoiceNumber},
            {"amount",        r.amount},
            {"approvalCode",  r.approvalCode},
            {"bankAcquirer",  "ПриватБанк"},
            {"issuerName",    "Visa Credit"},
            {"merchant",      MerchantNumber(r.merchantId)},
            {"terminalId",    MerchantNumber(r.merchantId)},
            {"paymentSystem", "VISA"},
            {"posEntryMode",  "071"},
            {"receipt",       ReceiptMarkup(r, true)},
            {"signVerif",     "0"},
            {"rrn",           r.rrn},
            {"pan",           r.pan},
            {"date",          r.date},
            {"time",          r.time},
            {"txnType",       r.txnType}};
        if (r.txnType == "3") p["trnStatus"] = r.trnStatus;     // у чеку оплати N950 цього поля немає; скасування не виміряно
        return Frame("GetReceiptInfo", p);
    });
    // Звіти (протокол §5.17/§5.18): X-звіт і Звірка — receipt як у реального термінала.
    emu.OnRequest("Audit",  [&st](const nlohmann::json& q){
        const std::string m = MerchantOf(q);
        st.NoteMerchant(m);
        std::printf("[Audit] merchantId=%s\n", m.c_str()); std::fflush(stdout);
        return Frame("Audit", nlohmann::json{
            {"receipt", "[ X БАЛАНС ] ТЕРМ. EMU00001 Загальні підсумки: 0.00 ГРН"},
            {"responseCode", "0000"}, {"merchant", MerchantNumber(m)}}); });
    emu.OnRequest("Verify", [&st](const nlohmann::json& q){
        const std::string m = MerchantOf(q);
        st.NoteMerchant(m);
        std::printf("[Verify] merchantId=%s\n", m.c_str()); std::fflush(stdout);
        return Frame("Verify", nlohmann::json{
            {"receipt", "[ Z БАЛАНС ] ТЕРМ. EMU00001 ПІДСУМКИ ВИЛУЧЕНІ"},
            {"responseCode", "0000"}, {"merchant", MerchantNumber(m)}}); });

    if (!emu.Start(port)) { std::printf("Не вдалося зайняти порт %d\n", port); return 1; }
    std::printf("ECR terminal emulator слухає 127.0.0.1:%d — help для списку команд, quit/Ctrl-C для виходу\n", emu.Port());
    std::fflush(stdout);

    // Консольний REPL іде НА ГОЛОВНОМУ ПОТОЦІ: окремий потік читання stdin довелося б будити
    // з блокуючого getline, щоб процес міг вийти, а так вихід із циклу = вихід із main.
    // Робота емулятора при цьому в його власному потоці (TestTcpServer).
    std::string line;
    while (ReadConsoleLine(std::cin, line)) {
        std::istringstream in(line);
        std::string cmd, arg;
        in >> cmd >> arg;
        if (cmd.empty()) continue;
        if (cmd == "drop") {
            emu.DropConnection();
            std::printf("З'єднання розірвано з боку термінала; чекаю наступний accept\n");
        } else if (cmd == "dropafter") {
            emu.DropAfterNextResponse();
            std::printf("Наступну відповідь буде відправлено, і одразу по ній - обрив\n");
        } else if (cmd == "silent") {
            bool v = false;
            if (!ParseOnOff(arg, v)) { std::printf("Очікую: silent on | silent off\n"); }
            else { st.silent.store(v); std::printf("silent=%s (Ping %s)\n", v ? "on" : "off",
                                                   v ? "лишається без відповіді" : "відповідає штатно"); }
        } else if (cmd == "reject") {
            // reject | reject on | reject <код з 4 цифр> | reject off
            bool v = true;
            if (arg.empty() || arg == "on" || arg == "1") { st.SetRejectCode(kProtocolDeclineCode); st.reject.store(true); }
            else if (ParseOnOff(arg, v) && !v) { st.reject.store(false); }
            else if (IsDigits(arg, 4, 4)) { st.SetRejectCode(arg); st.reject.store(true); }
            else { std::printf("Очікую: reject [on] | reject <код з 4 цифр> | reject off\n"); std::fflush(stdout); continue; }
            if (st.reject.load()) std::printf("reject=on (протокол: error:true, responseCode %s)\n", st.RejectCode().c_str());
            else                  std::printf("reject=off\n");
        } else if (cmd == "reject-soft") {
            bool v = false;
            if (!ParseOnOff(arg, v)) { std::printf("Очікую: reject-soft on | reject-soft off\n"); }
            else {
                st.rejectSoft.store(v);
                if (v) std::printf("reject-soft=on (error:false + \"%s\" - порушення протоколу)\n", kDeclineCode);
                else   std::printf("reject-soft=off\n");
            }
        } else if (cmd == "partial") {
            if (arg == "off" || arg.empty()) { st.SetPartial(""); std::printf("partial off\n"); }
            else if (!IsAmount(arg)) { std::printf("Очікую: partial <сума, напр. 50.00> | partial off\n"); }
            else { st.SetPartial(arg); std::printf("partial=%s (Purchase/Refund -> 0010, error:false, amount=%s)\n", arg.c_str(), arg.c_str()); }
        } else if (cmd == "withdraw-fail") {
            if (arg == "off") { st.SetWithdrawFail(""); std::printf("withdraw-fail off - Withdrawal успішний\n"); }
            else if (arg.empty()) { st.SetWithdrawFail(kWithdrawFailCode); std::printf("withdraw-fail=%s (error:true, доля невідома)\n", kWithdrawFailCode); }
            else if (IsDigits(arg, 1, 3) && std::atoi(arg.c_str()) >= 1) {
                char buf[8] = {0};
                std::snprintf(buf, sizeof(buf), "%04d", std::atoi(arg.c_str()));
                st.SetWithdrawFail(buf);
                std::printf("withdraw-fail=%s (error:true, відмова банку)\n", buf);
            } else { std::printf("Очікую: withdraw-fail [1..999] | withdraw-fail off\n"); }
        } else if (cmd == "withdraw-drop") {
            bool v = false;
            if (!ParseOnOff(arg, v)) { std::printf("Очікую: withdraw-drop on | withdraw-drop off\n"); }
            else { st.withdrawDrop.store(v); std::printf("withdraw-drop=%s\n", v ? "on" : "off"); }
        } else if (cmd == "complete") {
            bool v = false;
            if (!ParseOnOff(arg, v)) { std::printf("Очікую: complete on | complete off\n"); }
            else { st.alreadyComplete.store(v);
                   std::printf("complete=%s%s\n", v ? "on" : "off",
                               v ? " (Purchase/Refund -> error:true, 1008, чек не змінюється)" : ""); }
        } else if (cmd == "merchantId") {
            const std::string m = st.LastMerchant();
            std::printf("Останній merchantId: %s\n", m.empty() ? "-" : m.c_str());
        } else if (cmd == "wait") {
            const int ms = std::atoi(arg.c_str());
            if (ms < 50) { std::printf("Очікую: wait <мс, від 50>\n"); }
            else { st.waitCardMs.store(ms); std::printf("wait=%d мс у стані 9\n", ms); }
        } else if (cmd == "busy") {
            if (arg == "off" || arg.empty()) { st.busyCode.store(-1); std::printf("busy знято - статус іде за операцією\n"); }
            else {
                const int code = std::atoi(arg.c_str());
                if (code < 0) { std::printf("Очікую: busy <невід'ємний код> | busy off\n"); }
                else { st.busyCode.store(code); std::printf("busy=%d - getLastStatMsgCode утримується\n", code); }
            }
        } else if (cmd == "status") {
            PrintStatus(st);
        } else if (cmd == "help" || cmd == "?") {
            PrintHelp();
        } else if (cmd == "quit" || cmd == "exit") {
            std::printf("Зупиняю емулятор\n");
            std::fflush(stdout);
            emu.Stop();
            return 0;
        } else {
            std::printf("Невідома команда '%s' - help для списку\n", cmd.c_str());
        }
        std::fflush(stdout);
    }

    // stdin закрито (запуск без консолі, перенаправлення з порожнього файлу тощо) - команд
    // не буде, але емулятор мусить лишитись на порту до Ctrl-C.
    std::printf("stdin закрито - консольні команди недоступні, працюю до Ctrl-C\n");
    std::fflush(stdout);
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}
