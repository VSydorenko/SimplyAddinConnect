// pch НЕ підключаємо (правило tests/).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "SsiTerminalEmulator.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

using Json = nlohmann::ordered_json;
using Clock = std::chrono::steady_clock;
using Outcome = SsiTerminalEmulator::Outcome;

namespace {

const char* Description(const std::string& code) {
    static const std::map<std::string, const char*> table = {
        { "E01", "Версія протоколу не підтримується терміналом" },
        { "E02", "Помилка контрольної суми" },
        { "E03", "Помилка формату JSON повідомлення" },
        { "E04", "Відсутні обов’язкові поля" },
        { "E05", "Невідомий метод" },
        { "E06", "Термінал зайнятий іншою операцією, повторіть запит пізніше" },
        { "E07", "Не знайдено торговця з вказаним Merchant ID" },
        { "E08", "Переривання заборонено" },
        { "E09", "Некоректний формат обов’язкових полів" },
        { "E10", "Помилка зв’язку" },
        { "E12", "Операцію не виконано" },
        { "E20", "Відсутні останні операції" },
        { "E21", "Загальна помилка операціі" },
        { "E22", "Дублікат операції" },
    };
    const auto it = table.find(code);
    return it == table.end() ? "Помилка" : it->second;
}

// Відповідь термінала; порядок ключів - як на живому терміналі.
Json Reply(const std::string& method, const std::string& code, bool error, Json params = Json::object()) {
    return Json{ { "errorCode", code }, { "errorDescription", code.empty() ? "" : Description(code) },
                 { "error", error }, { "method", method }, { "params", std::move(params) } };
}
Json Ok(const std::string& method, Json params = Json::object()) { return Reply(method, "", false, std::move(params)); }
Json Fail(const std::string& method, const std::string& code, const std::string& details = "") {
    Json params = Json::object();
    if (!details.empty()) params["errorDetails"] = details;
    return Reply(method, code, true, std::move(params));
}

std::string Now(const char* format) {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), format, &tm);
    return buf;
}

std::string Digits(long long value, size_t width) {
    std::string s = std::to_string(value);
    return s.size() < width ? std::string(width - s.size(), '0') + s : s;
}

std::string Field(const Json& params, const char* key) {
    const auto it = params.find(key);
    return it != params.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::string Money(const std::string& kopecks) {
    if (kopecks.empty()) return "0.00";
    const long long v = std::atoll(kopecks.c_str());
    return std::to_string(v / 100) + "." + Digits(v % 100, 2);
}

const char* const kPan = "400000******0001";

Json TextItem(const std::string& text, const char* infoType, const char* align = "left") {
    return Json{ { "type", "TextItem" }, { "text", text }, { "alignAttribute", align }, { "data", text },
                 { "infoType", infoType }, { "sizeAttribute", "normal" }, { "weightAttribute", "normal" } };
}
Json NewLine() {
    return Json{ { "type", "NewLinetItem" }, { "alignAttribute", "center" }, { "data", "\n" },
                 { "sizeAttribute", "small" }, { "weightAttribute", "normal" } };
}

// Чек торговця з результату операції (форма елементів - за фікстурою, §5.0.8).
std::string Receipt(const Json& p) {
    const std::string op = Field(p, "originalTrnName");
    const bool approved = Field(p, "responseCode") == "00";
    Json items = Json::array();
    items.push_back(Json{ { "type", "DynamicImageItem" }, { "alignAttribute", "center" }, { "data", "89504e47" },
                          { "infoType", "bankLogo" }, { "sizeAttribute", "small" }, { "weightAttribute", "normal" } });
    items.push_back(TextItem("ТЕСТОВИЙ МЕРЧАНТ", "merchantName", "center"));
    items.push_back(TextItem(op == "Void" ? "Скасування" : op == "Refund" ? "Повернення" : "Оплата",
                             "transactionName", "center"));
    items.push_back(NewLine());
    items.push_back(TextItem("Заг. сума:||" + Money(Field(p, "transAmount")) + "₴",
                             "string:total_amount,amount,currencySymbol"));
    items.push_back(TextItem("Номер картки:||" + Field(p, "pan"), "string:card_number,pan"));
    items.push_back(TextItem("Термінал №:||Торговець №:", "string:terminal_id,string:merchant_id", "center"));
    items.push_back(TextItem(" " + Field(p, "terminalId") + "||" + Field(p, "merchantId"),
                             "terminalIDForPrinter,merchantIDForPrinter", "center"));
    items.push_back(TextItem(Field(p, "date") + " " + Field(p, "time").substr(0, 5), "tranDate,tranTime", "center"));
    if (!Field(p, "authCode").empty())
        items.push_back(TextItem("Код авторизації:||" + Field(p, "authCode"), "string:approval_code,approvalCode"));
    items.push_back(TextItem("Номер чеку:||" + Field(p, "invoiceNum"), "string:invoice_no,invoiceNumber"));
    if (!Field(p, "rrn").empty())
        items.push_back(TextItem("Номер операції:||" + Field(p, "rrn"), "string:rrn_receipt,rrn"));
    items.push_back(TextItem(approved ? "ОПЕРАЦІЮ СХВАЛЕНО" : "ОПЕРАЦІЮ НЕ ВИКОНАНО",
                             "transactionResultString", "center"));
    items.push_back(TextItem("Чек торговця", "receiptType", "center"));
    items.push_back(NewLine());
    return items.dump();
}

struct Result {
    bool present = false;
    bool error = false;
    std::string code;
    Json params;
};

struct Phase {
    const char* status;
    int ms;     // < 0 - не закінчується
};

struct Op {
    bool active = false;
    std::vector<Phase> phases;
    size_t index = 0;
    Clock::time_point until;
    std::string method;
    Json request;
    Outcome outcome = Outcome::Approve;
};

struct Faults {
    std::map<std::string, std::string> reject;
    std::map<std::string, bool> dropAfter;
    std::set<std::string> lose;
    std::set<std::string> silence;
    std::string dropStatus;
};

struct Action {
    bool reply = true;
    bool close = false;
    Json json;
};

} // namespace

struct SsiTerminalEmulator::Impl {
    mutable std::mutex mutex;
    std::function<void(const std::string&)> log;

    SOCKET listener = INVALID_SOCKET;
    std::set<SOCKET> clients;
    std::vector<std::thread> connThreads;
    std::thread acceptThread;
    std::thread timerThread;
    bool running = false;
    bool wsa = false;
    int port = 0;
    int connections = 0;

    Outcome outcome = Outcome::Approve;
    int cardMs = 60;
    int bankMs = 60;
    int idleMs = 0;
    std::vector<std::string> merchants{ "MERCHANT0000001" };
    Faults faults;

    std::string status = "S00";
    Op op;
    Result last;
    std::string lastReceipt;
    std::map<std::string, Result> journal;     // успішні операції за номером каси
    std::set<std::string> voided;              // номери чеків уже скасованих оплат
    std::vector<Json> batch;                   // рядки звіту
    Json report;                               // останній сформований звіт
    int invoice = 101;
    int sequence = 0;
    int batchNumber = 1;
    std::map<std::string, int> counts;
    std::vector<Json> received;

    void Log(const std::string& line) { if (log) log(line); }

    void ShutdownClients() {
        for (SOCKET s : clients) shutdown(s, SD_BOTH);
    }

    void SetStatus(const std::string& value) {
        if (status == value) return;
        status = value;
        Log("STATE " + value);
        if (faults.dropStatus == value) {
            faults.dropStatus.clear();
            Log("DROP на стані " + value);
            ShutdownClients();
        }
    }

    void EnterPhase() {
        const Phase& phase = op.phases[op.index];
        op.until = phase.ms < 0 ? Clock::time_point::max() : Clock::now() + std::chrono::milliseconds(phase.ms);
        SetStatus(phase.status);
    }

    void Tick() {
        if (!op.active || Clock::now() < op.until) return;
        if (++op.index < op.phases.size()) {
            EnterPhase();
            return;
        }
        Finish();
        op.active = false;
        SetStatus("S00");
    }

    // Ключі запису результату різні за підсумком - рівно як на живому терміналі.
    enum class Shape { Success, NoCard, Bank };

    Json Record(Shape shape, const std::string& operation, const std::string& transactionResult,
                const std::string& responseCode, const std::string& amount, const std::string& authCode,
                const std::string& rrn, const std::string& uid, const std::string& merchant,
                const std::string& pan, const std::string& details) const {
        Json p{ { "date", Now("%d/%m/%Y") }, { "authCode", authCode }, { "originalTrnName", operation },
                { "terminalId", "TERM0001" }, { "invoiceNum", Digits(invoice, 6) },
                { "transactionResult", transactionResult }, { "transactionUid", uid },
                { "responseCode", responseCode }, { "rrn", rrn }, { "transAmount", amount },
                { "merchantId", merchant } };
        if (shape != Shape::NoCard) p["posEntryMode"] = "CONTACTLESS";
        p["time"] = Now("%H:%M:%S");
        p["pan"] = shape == Shape::NoCard ? "*" : pan;
        if (shape != Shape::Success) p["errorDetails"] = details;
        return p;
    }

    const Json* FindSuccess(const char* key, const std::string& value) const {
        for (const auto& entry : journal)
            if (Field(entry.second.params, key) == value) return &entry.second.params;
        return nullptr;
    }

    void AddSuccess(const Result& result) {
        const Json& p = result.params;
        journal[Field(p, "transactionUid")] = result;
        Json row{ { "date", p["date"] }, { "authCode", p["authCode"] }, { "originalTrnName", p["originalTrnName"] },
                  { "invoiceNum", p["invoiceNum"] }, { "transactionResult", p["transactionResult"] },
                  { "rrn", p["rrn"] }, { "responseCode", p["responseCode"] }, { "transAmount", p["transAmount"] },
                  { "transactionEcrUid", p["transactionUid"] }, { "merchantId", p["merchantId"] },
                  { "posEntryMode", p["posEntryMode"] }, { "time", p["time"] }, { "pan", p["pan"] } };
        batch.push_back(std::move(row));
    }

    void Finish() {
        const Json& q = op.request;
        const std::string uid = Field(q, "transactionUid");
        const std::string merchant = Field(q, "merchantId");
        Result r;
        r.present = true;

        if (op.method == "Echo") {
            r.params = Record(Shape::Success, "Echo", "APPROVED_ONLINE", "00", "", "", "", "", merchant, "*", "");
            r.params.erase("transactionUid");
            r.params.erase("posEntryMode");
            last = r;
            return;
        }

        std::string amount = Field(q, "transAmount");
        std::string pan = kPan;
        const Json* original = nullptr;
        if (op.method == "Void") {
            original = FindSuccess("invoiceNum", Field(q, "invoiceNum"));
            if (original) { amount = Field(*original, "transAmount"); pan = Field(*original, "pan"); }
        }
        else if (op.method == "Refund") {
            original = FindSuccess("authCode", Field(q, "authCode"));
            if (original) pan = Field(*original, "pan");
        }

        const auto failed = [&](Shape shape, const char* code, const char* result, const char* responseCode,
                                const char* details) {
            r.error = true;
            r.code = code;
            r.params = Record(shape, op.method, result, responseCode, amount, "", "", uid, merchant, pan, details);
            lastReceipt = shape == Shape::Bank ? Receipt(r.params) : std::string();
            last = r;
        };

        switch (op.outcome) {
        case Outcome::CardTimeout:
            return failed(Shape::NoCard, "E21", "FAILED", "", "Таймаут при очікуванні платіжного засобу");
        case Outcome::CancelOnTerminal:
            return failed(Shape::NoCard, "E12", "CANCELLED", "", "Операцію відмінено");
        case Outcome::NoBank:
            return failed(Shape::Bank, "E10", "CONNECTION_TIMEOUT", "", "Таймаут з’єднання");
        case Outcome::Decline:       // (unverified): відмову банку в записі не виміряно
            return failed(Shape::Bank, "", "DECLINED_ONLINE", "05", "Відмовлено банком");
        default:
            break;
        }

        ++invoice;
        ++sequence;
        std::string authCode = "A" + Digits(sequence, 5);
        std::string rrn = Digits(900000000000LL + sequence, 12);
        std::string responseCode = "00";
        if (op.method == "Void") {
            authCode.clear();
            if (original && op.outcome != Outcome::WrongRrn) rrn = Field(*original, "rrn");
        }
        if (op.outcome == Outcome::Partial)
            amount = std::to_string(std::max<long long>(1, std::atoll(amount.c_str()) / 2));
        if (op.outcome == Outcome::ApprovedNonZeroCode) responseCode = "10";

        r.params = Record(Shape::Success, op.method, "APPROVED_ONLINE", responseCode, amount, authCode, rrn,
                          uid, merchant, pan, "");
        if (op.outcome == Outcome::ErrorButApproved) { r.error = true; r.code = "E21"; }
        last = r;
        lastReceipt = Receipt(r.params);
        if (!r.error && responseCode == "00") {
            if (op.method == "Void") voided.insert(Field(q, "invoiceNum"));
            AddSuccess(r);
        }
    }

    void StartOp(const std::string& method, const Json& params) {
        const int transit = std::min(400, std::max(40, bankMs / 4));
        op = Op{};
        op.active = true;
        op.method = method;
        op.request = params;
        op.outcome = method == "Echo" ? Outcome::Approve : outcome;
        if (method == "Echo") {
            op.phases = { { "S04", bankMs }, { "S01", transit } };
        }
        else if (op.outcome == Outcome::CardTimeout || op.outcome == Outcome::CancelOnTerminal) {
            op.phases = { { "S02", cardMs }, { "S01", transit } };
        }
        else {
            op.phases.push_back({ "S02", cardMs });
            // У записі S01 між карткою й банком є лише в Purchase; Void і Refund ідуть S02 -> S04.
            if (method == "Purchase") op.phases.push_back({ "S01", transit });
            op.phases.push_back({ "S04", op.outcome == Outcome::StayInBank ? -1 : bankMs });
            op.phases.push_back({ "S01", transit });
        }
        EnterPhase();
    }

    bool KnownMerchant(const std::string& id) const {
        return std::find(merchants.begin(), merchants.end(), id) != merchants.end();
    }

    // Відмови при прийнятті: порядок - зайнятість, поля, формат, мерчант, дублікат, чек.
    Json Financial(const std::string& method, const Json& params) {
        std::vector<const char*> required{ "merchantId" };
        if (method == "Purchase") required = { "transAmount", "transCurrency", "merchantId", "transactionUid" };
        if (method == "Void") required = { "invoiceNum", "merchantId", "transactionUid" };
        if (method == "Refund") required = { "transAmount", "transCurrency", "authCode", "merchantId", "transactionUid" };
        for (const char* key : required)
            if (Field(params, key).empty()) return Fail(method, "E04");

        const std::string amount = Field(params, "transAmount");
        if (amount.find_first_not_of("0123456789") != std::string::npos) return Fail(method, "E09");
        if (!KnownMerchant(Field(params, "merchantId"))) return Fail(method, "E07");

        const std::string uid = Field(params, "transactionUid");
        if (!uid.empty() && journal.count(uid))
            return Fail(method, "E22", "A transaction with the specified transactionUId already exists.");
        if (method == "Void") {
            const std::string number = Field(params, "invoiceNum");
            const Json* original = FindSuccess("invoiceNum", number);
            if (!original || Field(*original, "originalTrnName") != "Purchase" || voided.count(number))
                return Fail(method, "E21", "Номер чеку не знайдено");
        }

        if (method == "XReport" || method == "ZReport") {
            BuildReport(method);
            return Ok(method);
        }
        StartOp(method, params);
        return Ok(method);
    }

    static Json EmptyTotals() {
        return Json{ { "totalRefundCount", "0" }, { "isBatchEmpty", true }, { "totalFinAuthAmount", "0" },
                     { "totalCashCount", "0" }, { "totalSaleAmount", "0" }, { "totalVoidAmount", "0" },
                     { "totalSaleCount", "0" }, { "totalCashAmount", "0" }, { "totalRefundAmount", "0" },
                     { "totalPaymentAmount", "0" }, { "totalFinAuthCount", "0" }, { "totalPaymentCount", "0" },
                     { "totalVoidCount", "0" } };
    }

    void BuildReport(const std::string& name) {
        std::map<std::string, std::pair<int, long long>> totals;
        for (const Json& row : batch) {
            auto& t = totals[Field(row, "originalTrnName")];
            ++t.first;
            t.second += std::atoll(Field(row, "transAmount").c_str());
        }
        const auto count = [&](const char* op) { return std::to_string(totals[op].first); };
        const auto sum = [&](const char* op) { return std::to_string(totals[op].second); };
        report = EmptyTotals();
        if (!batch.empty()) {
            report = Json{ { "isBatchEmpty", false }, { "totalRefundCount", count("Refund") },
                           { "originalTrnName", name }, { "totalFinAuthAmount", "0" }, { "transactions", batch },
                           { "totalCashCount", "0" }, { "transactionResult", "APPROVED_ONLINE" },
                           { "totalSaleAmount", sum("Purchase") }, { "totalVoidAmount", sum("Void") },
                           { "totalSaleCount", count("Purchase") }, { "totalCashAmount", "0" },
                           { "totalRefundAmount", sum("Refund") }, { "totalPaymentAmount", "0" },
                           { "totalFinAuthCount", "0" }, { "totalPaymentCount", "0" },
                           { "batchNumber", std::to_string(batchNumber) }, { "totalVoidCount", count("Void") } };
        }
        if (name == "ZReport") {          // (unverified): Z-звіт у записі не викликався
            batch.clear();
            ++batchNumber;
        }
    }

    Json LastReply(const std::string& method, const Result& r) const {
        return Reply(method, r.code, r.error, r.params);
    }

    Json EmptyLast() const {
        Json p = Json::object();
        for (const char* key : { "date", "authCode", "originalTrnName", "terminalId", "invoiceNum",
                                 "transactionResult", "transactionUid", "responseCode", "rrn", "transAmount",
                                 "merchantId", "posEntryMode", "time", "pan" })
            p[key] = "";
        return Reply("GetLastResult", "E20", true, std::move(p));
    }

    Json Execute(const std::string& method, const Json& params) {
        const auto rejected = faults.reject.find(method);
        if (rejected != faults.reject.end()) {
            const std::string code = rejected->second;
            faults.reject.erase(rejected);
            return Fail(method, code);
        }

        if (method == "PingDevice") return Ok(method);
        if (method == "GetStatus") {
            Json r{ { "status", status } };
            const Json base = Ok(method);       // не тимчасовий: items() тримає посилання на нього
            for (const auto& item : base.items()) r[item.key()] = item.value();
            return r;
        }
        if (method == "GetTerminalInfo")
            return Ok(method, { { "terminalModel", "Verifone X990 Pro+" }, { "terminalSerialNumber", "SN00000001" },
                                { "currentApp", { { "name", "Термінал" }, { "versionName", "2.2.00.086(3045)" } } } });
        if (method == "GetMerchantList")
            return Ok(method, { { "merchantCount", merchants.size() }, { "merchantList", merchants } });
        if (method == "GetMerchantListDetailed") {
            Json list = Json::array();
            for (size_t i = 0; i < merchants.size(); ++i)
                list.push_back({ { "merchantId", merchants[i] }, { "terminalId", "TERM" + Digits(i + 1, 4) },
                                 { "merchantName", "Тестовий мерчант" } });
            return Ok(method, { { "merchantCount", merchants.size() }, { "merchantList", list } });
        }
        if (method == "GetMultiPosBankListDetailed") return Ok(method);
        if (method == "Interrupt") {
            if (!op.active || (status != "S02" && status != "S03" && status != "S08")) return Fail(method, "E08");
            op.outcome = Outcome::CancelOnTerminal;
            op.phases = { { "S01", std::min(400, std::max(40, bankMs / 4)) } };
            op.index = 0;
            EnterPhase();
            return Ok(method);
        }

        const bool financial = method == "Purchase" || method == "Void" || method == "Refund" || method == "Echo"
                               || method == "XReport" || method == "ZReport";
        const bool query = method == "GetLastResult" || method == "GetResultByUid" || method == "GetLastReceipt"
                           || method == "GetLastReport" || method == "GetLastReportReceipt";
        if (!financial && !query) return Fail("unknown", "E05");
        if (op.active) return Fail(method, "E06");
        if (financial) return Financial(method, params);

        if (method == "GetLastResult") return last.present ? LastReply(method, last) : EmptyLast();
        if (method == "GetResultByUid") {
            const std::string uid = Field(params, "transactionUid");
            if (uid.empty()) return Fail(method, "E04");
            if (last.present && Field(last.params, "transactionUid") == uid) return LastReply(method, last);
            const auto found = journal.find(uid);
            if (found != journal.end()) return LastReply(method, found->second);
            return Fail(method, "E21", "Операцію з таким UID не знайдено");
        }
        if (method == "GetLastReceipt") return Ok(method, { { "receipt", lastReceipt } });
        if (method == "GetLastReport") return Ok(method, report.is_null() ? EmptyTotals() : report);
        return Ok(method, { { "receipt", "" } });
    }

    Action Handle(const Json& request) {
        std::lock_guard<std::mutex> lock(mutex);
        Tick();
        const std::string method = Field(request, "method");
        ++counts[method];
        received.push_back(request);

        Action action;
        if (faults.lose.erase(method)) {
            Log("LOSE " + method);
            action.reply = false;
            action.close = true;
            return action;
        }
        const auto params = request.find("params");
        action.json = Execute(method, params != request.end() ? *params : Json::object());

        const auto drop = faults.dropAfter.find(method);
        if (drop != faults.dropAfter.end()) {
            action.reply = !drop->second;
            action.close = true;
            faults.dropAfter.erase(drop);
        }
        if (faults.silence.erase(method)) action.reply = false;
        return action;
    }

    bool Send(SOCKET s, const Json& reply) {
        const std::string data = reply.dump();
        std::string frame{ '\x02', '\x66', '\x01', static_cast<char>(data.size() >> 8),
                           static_cast<char>(data.size() & 0xFF) };
        unsigned char lrc = 0;
        for (const char c : data) lrc ^= static_cast<unsigned char>(c);
        frame += data;
        frame += static_cast<char>(lrc);
        {
            std::lock_guard<std::mutex> lock(mutex);
            Log("SEND " + data);
        }
        for (size_t sent = 0; sent < frame.size();) {
            const int n = send(s, frame.data() + sent, static_cast<int>(frame.size() - sent), 0);
            if (n <= 0) return false;
            sent += n;
        }
        return true;
    }

    // Один повний кадр. false - з'єднання слід закрити.
    bool Frame(SOCKET s, const std::string& frame) {
        const unsigned char version = static_cast<unsigned char>(frame[2]);
        const std::string data = frame.substr(5, frame.size() - 6);
        unsigned char lrc = 0;
        for (const char c : data) lrc ^= static_cast<unsigned char>(c);
        const unsigned char received_ = static_cast<unsigned char>(frame.back());
        {
            std::lock_guard<std::mutex> lock(mutex);
            Log("RECV " + data);
        }

        if (version != 1) {
            char details[64];
            std::snprintf(details, sizeof(details), "actual: 0x%02x, expected: 0x01", version);
            return Send(s, Reply("unknown", "E01", true, { { "details", details } }));
        }
        if (lrc != received_) {
            char details[64];
            std::snprintf(details, sizeof(details), "actual: %d, expected: %d",
                          static_cast<signed char>(received_), static_cast<signed char>(lrc));
            return Send(s, Reply("unknown", "E02", true, { { "details", details } }));
        }
        const Json request = Json::parse(data, nullptr, false);
        if (request.is_discarded() || !request.is_object()) return Send(s, Fail("unknown", "E03"));

        const Action action = Handle(request);
        const bool sent = !action.reply || Send(s, action.json);
        return sent && !action.close;
    }

    void Serve(SOCKET s) {
        std::string buffer;
        auto lastRequest = Clock::now();
        for (bool open = true; open;) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!running) break;
                if (idleMs > 0 && Clock::now() - lastRequest > std::chrono::milliseconds(idleMs)) {
                    Log("CLOSE простій");
                    break;
                }
            }
            fd_set set;
            FD_ZERO(&set);
            FD_SET(s, &set);
            timeval wait{ 0, 10000 };
            const int ready = select(0, &set, nullptr, nullptr, &wait);
            if (ready == 0) continue;
            char chunk[4096];
            const int n = ready > 0 ? recv(s, chunk, sizeof(chunk), 0) : -1;
            if (n <= 0) break;
            buffer.append(chunk, n);

            while (open) {
                const size_t start = buffer.find("\x02\x66");
                if (start == std::string::npos) {
                    // Лишаємо хвіст: заголовок міг прийти не цілим.
                    if (!buffer.empty()) buffer.erase(0, buffer.size() - 1);
                    break;
                }
                buffer.erase(0, start);
                if (buffer.size() < 5) break;
                const size_t length = 6 + (static_cast<unsigned char>(buffer[3]) << 8)
                                      + static_cast<unsigned char>(buffer[4]);
                if (buffer.size() < length) break;
                const std::string frame = buffer.substr(0, length);
                buffer.erase(0, length);
                lastRequest = Clock::now();
                open = Frame(s, frame);
            }
        }
        std::lock_guard<std::mutex> lock(mutex);
        clients.erase(s);
        shutdown(s, SD_BOTH);
        closesocket(s);
        Log("CLOSE");
    }

    bool Listen() {
        const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<u_short>(port));
        u_long nonBlocking = 1;
        if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(s, 8) != 0
            || ioctlsocket(s, FIONBIO, &nonBlocking) != 0) {
            closesocket(s);
            return false;
        }
        int size = sizeof(address);
        getsockname(s, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        listener = s;
        return true;
    }

    void CloseListener() {
        if (listener != INVALID_SOCKET) closesocket(listener);
        listener = INVALID_SOCKET;
    }

    void Accept() {
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!running) return;
                const SOCKET s = listener == INVALID_SOCKET ? INVALID_SOCKET : accept(listener, nullptr, nullptr);
                if (s != INVALID_SOCKET) {
                    u_long blocking = 0;
                    ioctlsocket(s, FIONBIO, &blocking);
                    clients.insert(s);
                    ++connections;
                    Log("CONNECT");
                    connThreads.emplace_back([this, s] { Serve(s); });
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    void Timer() {
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!running) return;
                Tick();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
};

SsiTerminalEmulator::SsiTerminalEmulator() : impl_(std::make_unique<Impl>()) {}
SsiTerminalEmulator::~SsiTerminalEmulator() { Stop(); }

bool SsiTerminalEmulator::Start(int port) {
    WSADATA data;
    if (!impl_->wsa) impl_->wsa = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    if (!impl_->wsa || impl_->running) return false;
    impl_->port = port;
    if (!impl_->Listen()) return false;
    impl_->running = true;
    impl_->acceptThread = std::thread([this] { impl_->Accept(); });
    impl_->timerThread = std::thread([this] { impl_->Timer(); });
    return true;
}

void SsiTerminalEmulator::Stop() {
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->running = false;
        impl_->CloseListener();
        impl_->ShutdownClients();
    }
    if (impl_->acceptThread.joinable()) impl_->acceptThread.join();
    if (impl_->timerThread.joinable()) impl_->timerThread.join();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        threads.swap(impl_->connThreads);
    }
    for (auto& thread : threads) thread.join();
    if (impl_->wsa) WSACleanup();
    impl_->wsa = false;
}

#define SSI_LOCK std::lock_guard<std::mutex> lock(impl_->mutex)

int SsiTerminalEmulator::Port() const { SSI_LOCK; return impl_->port; }
void SsiTerminalEmulator::SetOutcome(Outcome o) { SSI_LOCK; impl_->outcome = o; }
void SsiTerminalEmulator::SetStepMs(int cardMs, int bankMs) { SSI_LOCK; impl_->cardMs = cardMs; impl_->bankMs = bankMs; }
void SsiTerminalEmulator::SetMerchants(std::vector<std::string> ids) { SSI_LOCK; impl_->merchants = std::move(ids); }
void SsiTerminalEmulator::RejectNext(const std::string& method, const std::string& errorCode) {
    SSI_LOCK; impl_->faults.reject[method] = errorCode;
}
void SsiTerminalEmulator::DropAfter(const std::string& method, bool beforeReply) {
    SSI_LOCK; impl_->faults.dropAfter[method] = beforeReply;
}
void SsiTerminalEmulator::LoseNext(const std::string& method) { SSI_LOCK; impl_->faults.lose.insert(method); }
void SsiTerminalEmulator::SilenceNext(const std::string& method) { SSI_LOCK; impl_->faults.silence.insert(method); }
void SsiTerminalEmulator::DropWhenStatus(const std::string& status) { SSI_LOCK; impl_->faults.dropStatus = status; }
void SsiTerminalEmulator::SetIdleCloseMs(int ms) { SSI_LOCK; impl_->idleMs = ms; }
void SsiTerminalEmulator::SetLog(std::function<void(const std::string&)> log) { SSI_LOCK; impl_->log = std::move(log); }

void SsiTerminalEmulator::SetOnline(bool on) {
    SSI_LOCK;
    if (!on) {
        impl_->CloseListener();
        impl_->ShutdownClients();
    }
    else if (impl_->running && impl_->listener == INVALID_SOCKET && !impl_->Listen()) {
        impl_->Log("ПОМИЛКА: порт " + std::to_string(impl_->port) + " не вдалося відкрити знову");
    }
}

void SsiTerminalEmulator::ForeignOperation() {
    SSI_LOCK;
    ++impl_->invoice;
    ++impl_->sequence;
    Result r;
    r.present = true;
    r.params = impl_->Record(Impl::Shape::Success, "Purchase", "APPROVED_ONLINE", "00", "500",
                             "A" + Digits(impl_->sequence, 5), Digits(900000000000LL + impl_->sequence, 12),
                             "foreign-" + Digits(impl_->sequence, 6), impl_->merchants.empty() ? "" : impl_->merchants[0],
                             kPan, "");
    impl_->last = r;
    impl_->lastReceipt = Receipt(r.params);
    impl_->AddSuccess(r);
}

void SsiTerminalEmulator::EchoLastResult() {
    SSI_LOCK;
    Result r;
    r.present = true;
    r.params = impl_->Record(Impl::Shape::Success, "Echo", "APPROVED_ONLINE", "00", "", "", "", "",
                             impl_->merchants.empty() ? "" : impl_->merchants[0], "*", "");
    r.params.erase("transactionUid");
    r.params.erase("posEntryMode");
    impl_->last = r;
}

void SsiTerminalEmulator::Reset() {
    SSI_LOCK;
    impl_->op = Op{};
    impl_->SetStatus("S00");
    impl_->last = Result{};
    impl_->lastReceipt.clear();
    impl_->journal.clear();
    impl_->voided.clear();
    impl_->batch.clear();
    impl_->report = Json();
    impl_->invoice = 101;
}

std::string SsiTerminalEmulator::Status() const { SSI_LOCK; impl_->Tick(); return impl_->status; }
int SsiTerminalEmulator::Count(const std::string& method) const {
    SSI_LOCK;
    const auto it = impl_->counts.find(method);
    return it == impl_->counts.end() ? 0 : it->second;
}
std::vector<nlohmann::ordered_json> SsiTerminalEmulator::Received() const { SSI_LOCK; return impl_->received; }
int SsiTerminalEmulator::Connections() const { SSI_LOCK; return impl_->connections; }
