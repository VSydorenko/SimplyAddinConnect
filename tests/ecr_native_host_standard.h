#pragma once
// Стандарт стику «1С - компонента» через головну DLL: пам'ять операцій, повтор ідентифікатора, ИтогОперацииJSON
// (docs/specs/2026-12-23-acquiring-standard-design.md §5.2). Частина ecr_native_host.cpp, після ecr_native_host_ssi.h.
// Кожен сценарій має власні емулятор і об'єкт, тож ідуть паралельно; ключ запуску --standard лишає тільки їх і
// TestJournalFacades, який main кличе перед ними.
#include <ctime>
#include <thread>

/// Термінал ПриватБанку, чиї відповіді сценарій міняє на ходу.
struct PrivatTerminal {
    std::atomic<int>  purchases{ 0 };
    std::atomic<int>  withdrawals{ 0 };
    std::atomic<int>  refunds{ 0 };
    std::atomic<int>  status{ 0 };              ///< не 0 - термінал зайнятий, з'ясування долі триває
    std::atomic<bool> dropPurchase{ false };    ///< наступну оплату прийняти й обірвати зв'язок
    std::atomic<bool> dropRefund{ false };      ///< те саме з поверненням
    std::mutex        m;
    std::string       purchase = Answer("0000", "100.50", "555000111", "77");
    std::string       refund = Answer("0000", "100.50", "555000222", "78", "Refund");
    std::string       withdrawal = kWithdrawn;
    std::string       cancelledInvoice;         ///< номер чека останнього Withdrawal
    std::string       refundedRrn;              ///< RRN останнього Refund
    std::string       merchant;                 ///< merchantId останньої Purchase
    std::string       receipt;
    TerminalEmulator  emu;                      ///< останнім: його потоки читають поля вище

    PrivatTerminal() {
        emu.OnRequest("PingDevice", [](const json&) {
            return std::string(R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})");
        });
        emu.OnRequest("ServiceMessage", [this](const json& q) -> std::string {
            const std::string type = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
            if (type == "identify")
                return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
            if (type == "getLastStatMsgCode")
                return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":")"
                     + std::to_string(status.load()) + R"("},"error":false})";
            return "";
        });
        emu.OnRequest("Purchase", [this](const json& q) -> std::string {
            ++purchases;
            if (dropPurchase.exchange(false)) { emu.DropConnection(); return ""; }
            std::lock_guard<std::mutex> lk(m);
            merchant = q.contains("params") ? q["params"].value("merchantId", std::string{}) : std::string{};
            return purchase;
        });
        // Як N950 (tests/data/ecr_privat/live-n950-20260829/run.jsonl): повернення має RRN оплати із запиту й txnType 5.
        emu.OnRequest("Refund", [this](const json& q) -> std::string {
            ++refunds;
            std::lock_guard<std::mutex> lk(m);
            refundedRrn = q.contains("params") ? q["params"].value("rrn", std::string{}) : std::string{};
            if (dropRefund.exchange(false)) { emu.DropConnection(); return ""; }
            json answer = json::parse(refund);
            answer["params"]["txnType"] = kRefundType;
            if (!refundedRrn.empty()) answer["params"]["rrn"] = refundedRrn;
            return answer.dump();
        });
        emu.OnRequest("Withdrawal", [this](const json& q) {
            ++withdrawals;
            std::lock_guard<std::mutex> lk(m);
            cancelledInvoice = q.contains("params") ? q["params"].value("invoiceNumber", std::string{}) : std::string{};
            return withdrawal;
        });
        emu.OnRequest("GetReceiptInfo", [this](const json&) {
            std::lock_guard<std::mutex> lk(m);
            return receipt;
        });
    }

    static constexpr const char* kRefundType = "5";
    static constexpr const char* kWithdrawn =
        R"({"method":"Withdrawal","params":{"responseCode":"0000","invoiceNumber":"91"},"error":false})";
    static std::string Answer(const char* code, const json& amount, const char* rrn, const char* invoice,
                              const char* method = "Purchase") {
        return json{ { "method", method }, { "error", false },
                     { "params", { { "responseCode", code }, { "amount", amount }, { "rrn", rrn }, { "invoiceNumber", invoice },
                                   { "approvalCode", "A12345" }, { "pan", "444455**1234" }, { "receiptText", "СЛІП" },
                                   { "terminalId", "TSTSALE2" } } } }.dump();
    }
    void SetPurchase(const std::string& answer) { std::lock_guard<std::mutex> lk(m); purchase = answer; }
    /// Останній чек термінала: 100.50, щойно; типово оплата.
    void SetReceipt(const char* rrn, const char* invoice, const char* type = "1") {
        const std::time_t now = std::time(nullptr);
        std::tm t{};
        localtime_s(&t, &now);
        char date[16], time[16];
        std::strftime(date, sizeof(date), "%d/%m/%Y", &t);
        std::strftime(time, sizeof(time), "%H:%M:%S", &t);
        std::lock_guard<std::mutex> lk(m);
        receipt = json{ { "method", "GetReceiptInfo" }, { "error", false },
                        { "params", { { "responseCode", "0000" }, { "amount", "100.50" }, { "txnType", type }, { "rrn", rrn },
                                      { "invoiceNumber", invoice }, { "date", date }, { "time", time } } } }.dump();
    }
};

static std::unique_ptr<BpoDevice> PrivatDevice(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev, int port) {
    auto device = std::make_unique<BpoDevice>(create, destroy, rev == 3004 ? L"ECRPrivatBPO3004" : L"ECRPrivatBPO4000", rev);
    if (device->Created()) {
        device->Set("EquipmentType", "ЭквайринговыйТерминал");
        device->Set("TransportKind", "tcp");
        device->Set("Host", "127.0.0.1");
        device->SetNumber("Port", port);
    }
    return device;
}

static json Summary(BpoDevice& d, const std::string& requestId) {
    std::string text;
    d.Call(L"ИтогОперацииJSON", { requestId }, nullptr, &text);
    const json j = json::parse(text, nullptr, false);
    return j.is_object() ? j : json::object();
}
static std::string Str(const json& j, const char* key) {
    return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string("<немає>");
}
static bool PayAs(BpoDevice& d, const std::string& requestId, double amount = 100.50) {
    d.SetRequestId(requestId);
    return d.Command(BpoDevice::Pay, amount);
}
static bool Empty(const json& s) {
    return s.contains("amount") && s["amount"].is_null() && Str(s, "rrn").empty() && Str(s, "invoiceNumber").empty()
        && Str(s, "approvalCode").empty() && Str(s, "receiptText").empty() && Str(s, "reference").empty();
}
static const char* const kRepeatText = "уже виконували";

/// Сценарії 2, 3, 4: дві однакові оплати й обрив; обрив із чеком, що збігся; повтор після review. І обрив повернення.
static void TestPrivatLostPayment(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-lost: " + what).c_str()); };
    PrivatTerminal t;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;

    check(PayAs(d, "twin-1"), "перша оплата проходить");
    t.SetReceipt("555000111", "77");   // друга до термінала не дійшла: останній чек - першої
    t.dropPurchase = true;
    check(!PayAs(d, "twin-2") && d.Error() == 17, "друга така сама обірвалась -> 17");
    json s;
    check(WaitFor(20000, [&] { s = Summary(d, "twin-2"); return Str(s, "verdict") != "pending"; }), "долю другої з'ясовано");
    check(Str(s, "verdict") == "review" && s.value("cashierMayConfirm", false) && Empty(s)
              && Str(s, "description").find("це чек попередньої оплати") != std::string::npos,
          "чек першої другій не зараховано: review, вирішує касир, поля порожні: " + s.dump());

    t.SetReceipt("555000333", "79");
    t.dropPurchase = true;
    check(!PayAs(d, "lost") && d.Error() == 17, "оплата обірвалась -> 17");
    check(WaitFor(20000, [&] { s = Summary(d, "lost"); return Str(s, "verdict") != "pending"; }), "її долю з'ясовано");
    check(Str(s, "verdict") == "review" && s.value("cashierMayConfirm", false) && s.value("amount", json()) == 100.50
              && Str(s, "rrn") == "555000333" && Str(s, "invoiceNumber") == "79" && Str(s, "operation") == "sale"
              && !Str(s, "reference").empty(),
          "чек з усіма збігами -> review, вирішує касир, поля й reference заповнено: " + s.dump());

    check(!PayAs(d, "lost") && d.Error() == 17 && t.purchases == 3, "повтор після review -> 17, на дріт не йде");
    s = Summary(d, "lost");
    check(Str(s, "status") == "error" && Str(s, "description").find(kRepeatText) != std::string::npos && !s.contains("verdict"),
          "підсумок повтореного ідентифікатора -> error: " + s.dump());

    check(PayAs(d, "sold"), "оплата, яку повернуть, проходить");
    t.SetReceipt("555000111", "1234567890", PrivatTerminal::kRefundType);   // RRN той самий, що в оплати 77
    t.dropRefund = true;
    BpoDevice::Slots original;
    original.rrn = "555000111";
    d.SetRequestId("lost-back");
    check(!d.Command(BpoDevice::Refund, 100.50, original) && d.Error() == 17 && t.refunds == 1, "її повернення обірвалось -> 17");
    check(WaitFor(20000, [&] { s = Summary(d, "lost-back"); return Str(s, "verdict") != "pending"; }), "долю повернення з'ясовано");
    check(Str(s, "verdict") == "review" && s.value("cashierMayConfirm", false) && s.value("amount", json()) == 100.50
              && Str(s, "rrn") == "555000111" && Str(s, "invoiceNumber") == "1234567890" && Str(s, "operation") == "refund",
          "чек повернення з RRN оплати - свій: review, вирішує касир, поля заповнено: " + s.dump());

    // Оплату 77 повернуто (чек 78, RRN той самий), нова до термінала не дійшла: чек 77 - не її.
    check(PayAs(d, "resold") && d.Command(BpoDevice::Refund, 100.50, original), "оплата 77 і її повернення проходять");
    t.SetReceipt("555000111", "77");
    t.dropPurchase = true;
    check(!PayAs(d, "after-back") && d.Error() == 17, "оплата після повернення обірвалась -> 17");
    check(WaitFor(20000, [&] { s = Summary(d, "after-back"); return Str(s, "verdict") != "pending"; }), "її долю з'ясовано");
    check(Str(s, "verdict") == "review" && s.value("cashierMayConfirm", false) && Empty(s)
              && Str(s, "description").find("не схожий на цю операцію: це чек попередньої оплати") != std::string::npos,
          "чек поверненої оплати новій не зараховано: " + s.dump());
}

/// Повтор під гейтом не замінює запису операції, що з'ясовується (інваріант 1); previous живий (§5.2.3).
static void TestPrivatRepeatAtGate(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-gate: " + what).c_str()); };
    PrivatTerminal t;
    t.status = 10;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;

    t.SetReceipt("555000333", "79");
    t.dropPurchase = true;
    check(!PayAs(d, "held") && d.Error() == 17 && Str(Summary(d, "held"), "verdict") == "pending", "доля оплати з'ясовується");
    check(!PayAs(d, "held") && d.Error() == 17 && Str(Summary(d, "held"), "verdict") == "pending",
          "повтор під гейтом -> 17, запис першої лишився pending");
    check(!PayAs(d, "next") && d.Error() == 17, "нова оплата під гейтом -> 17");
    json s = Summary(d, "next");
    check(Str(s, "verdict") == "rejected" && Empty(s) && Str(s.value("previous", json()), "requestId") == "held"
              && Str(s["previous"], "verdict") == "pending" && !s["previous"].contains("previous"),
          "її підсумок - rejected, previous - перша: " + s.dump());
    t.status = 0;
    check(WaitFor(20000, [&] { s = Summary(d, "next"); return Str(s.value("previous", json()), "verdict") == "review"; }),
          "previous каже вердикт на мить питання");
    check(!PayAs(d, "held") && d.Error() == 17 && t.purchases == 1, "третя команда з тим самим номером на дріт не йде");
}

/// Істина лише з approved (інваріант 2); повтор після 22 (інваріант 3); чужий незабраний результат (інваріант 10).
static void TestPrivatOneEntry(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-entry: " + what).c_str()); };
    PrivatTerminal t;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;

    t.SetPurchase(PrivatTerminal::Answer("0000", "5000", "555000444", "80"));
    std::string text;
    check(!PayAs(d, "odd") && d.Error(&text) == 22 && text.find("на 5000.00 замість 100.50") != std::string::npos,
          "ціле без роздільника - гривні, інша сума -> Ложь, 22: " + text);
    json s = Summary(d, "odd");
    check(Str(s, "verdict") == "rejected" && Empty(s) && t.withdrawals == 1, "її підсумок - rejected, скасовано раз: " + s.dump());

    t.SetPurchase(PrivatTerminal::Answer("0010", "30.00", "555000555", "91"));
    check(!PayAs(d, "part") && d.Error() == 22, "часткове схвалення скасовано -> 22");
    const int before = t.purchases;
    check(!PayAs(d, "part") && d.Error() == 17 && t.purchases == before, "повтор після 22 на дріт не йде");

    t.SetPurchase(PrivatTerminal::Answer("0000", "100.50", "555000666", "92"));
    check(PayAs(d, "sync"), "оплата проходить");
    d.SetRequestId("async");
    check(d.StartPurchase(100.50) && WaitFor(20000, [&] { return d.Number(L"OperationState") == 3; }), "НачатьОплату завершено");
    check(Str(Summary(d, "sync"), "verdict") == "approved" && Str(Summary(d, "async"), "status") == "unknown_request",
          "підсумки: синхронна - approved, асинхронна - unknown_request");
    const int wire = t.purchases;
    check(!PayAs(d, "blocked") && d.Error() == 17 && t.purchases == wire,
          "підсумок не віддав незабраного результату: наступна оплата -> 17");
    s = Summary(d, "blocked");
    const json previous = s.value("previous", json());
    check(Str(s, "verdict") == "rejected" && Str(previous, "requestId") == "async" && Str(previous, "verdict") == "approved"
              && previous.value("amount", json()) == 100.50 && Str(previous, "rrn") == "555000666",
          "previous - асинхронна оплата зі знімка: " + s.dump());

    // Відповідь гейта несе вердикт попередньої операції з ознакою «інша сума»: скасовувати за ним не можна.
    t.SetPurchase(PrivatTerminal::Answer("0000", "50.00", "555000777", "93"));
    check(d.StartPurchase(100.50) && WaitFor(20000, [&] { return d.Number(L"OperationState") == 3; }), "НачатьОплату на іншу суму завершено");
    const int cancelled = t.withdrawals;
    const bool passed = PayAs(d, "guarded");
    s = Summary(d, "guarded");
    check(!passed && d.Error() == 17 && t.withdrawals == cancelled && Str(s, "verdict") == "rejected"
              && s["previous"].is_object() && s["previous"]["amount"] == 50.00,
          "гейт тримає оплата на іншу суму -> 17, автоскасування немає: " + s.dump());
}

/// Кадр без запиту може бути пізньою відповіддю на оплату: у журналі - лише method і розмір. Дані вигадані.
static void TestPrivatStrayFrameLog(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-stray: " + what).c_str()); };
    PrivatTerminal t;
    const std::string late = R"({"method":"Refund","params":{"cardHolderName":"STRAY HOLDER","pan":"4999990000000019"}})";
    const std::string cut = R"({"method":"Refund","params":{"cardHolderName":"STRAY HOLDER","pan":"4999990000000019")";
    t.SetPurchase(late + '\0' + cut + '\0' + PrivatTerminal::Answer("0000", "100.50", "555000111", "77"));
    check(t.emu.Start(), "емулятор стартував");
    const char* const temp = std::getenv("TEMP");
    const std::string path = std::string(temp ? temp : ".") + "\\ecr_native_host_stray_" + std::to_string(GetCurrentProcessId()) + ".log";
    std::remove(path.c_str());
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    if (!device->Created()) { check(false, "об'єкт створено"); return; }
    device->Set("LogLevel", "Debug");
    device->Set("LogPath", path);
    check(device->Connect() && PayAs(*device, "stray"), "оплата проходить повз чужі кадри");
    std::string log;
    const bool logged = WaitFor(10000, [&] {
        std::ifstream file(path, std::ios::binary);
        log.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        return log.find("Кадр без запиту: method Refund, байтів " + std::to_string(late.size())) != std::string::npos
            && log.find("Кадр без запиту: method не розібрано, байтів " + std::to_string(cut.size())) != std::string::npos;
    });
    check(logged && log.find("STRAY HOLDER") == std::string::npos && log.find("4999990000000019") == std::string::npos,
          "у журналі method і розмір, без імені й номера картки");
}

/// Журнал один на процес (#129): вмикають його фасади, паспорт каже про справжній стан, а не про параметр LogPath.
/// main кличе сценарій першим і сам: журналу ще ніхто не чіпав і паралельно не чіпає.
static void TestJournalFacades(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-journal: " + what).c_str()); };
    PrivatTerminal privat;
    SsiTerminalEmulator ssi;
    check(privat.emu.Start() && ssi.Start(), "емулятори стартували");
    const char* const temp = std::getenv("TEMP");
    const std::string path = std::string(temp ? temp : ".") + "\\ecr_native_host_journal_" + std::to_string(GetCurrentProcessId()) + ".log";
    std::remove(path.c_str());
    auto first = PrivatDevice(create, destroy, 3004, privat.emu.Port());
    auto second = SsiDevice(create, destroy, 4000, ssi.Port());
    if (!first->Created() || !second->Created()) { check(false, "об'єкти створено"); return; }

    const auto passport = [](BpoDevice& d, bool open, const std::string& logPath) {
        std::vector<std::string> out;
        d.Call(L"GetDescription", { "" }, &out);
        return out[0].find(std::string("LogIsEnabled=\"") + (open ? "true" : "false") + "\" LogPath=\"" + logPath + "\"")
            != std::string::npos;
    };
    /// Перший рядок журналу з такими ev і полем; немає - порожній об'єкт.
    const auto find = [&](const char* ev, const char* field, const std::string& part) {
        std::ifstream file(path, std::ios::binary);
        for (std::string line; std::getline(file, line);) {
            const json j = json::parse(line, nullptr, false);
            if (j.is_object() && j.value("ev", "") == ev && j.value(field, "").find(part) != std::string::npos) return j;
        }
        return json::object();
    };

    first->Set("LogPath", path);
    second->Set("LogPath", path);
    check(passport(*first, false, ""), "до Подключить журналу немає, хоч LogPath задано");
    check(first->Connect() && second->Connect(), "Подключить обох");
    check(passport(*first, true, path) && passport(*second, true, path), "паспорт: журнал відкрито, шлях справжній");
    const json writer = find("object", "cls", "ECRSSIBPO4000");
    check(find("object", "cls", "ECRPrivatBPO3004").value("protocol", "") == "privat" && writer.value("protocol", "") == "ssi",
          "рядок object фасаду термінала має protocol");

    first.reset();
    const std::string refusal = "JSON не прийнято";   // попередження власного методу другого фасаду
    check(find("msg", "text", refusal).empty(), "стан перед перевіркою: попередження ще немає");
    second->Call(L"УстановитьРеквизитыИсходнойОперации", { "не JSON" });
    const json written = find("msg", "text", refusal);
    check(!written.empty() && written.value("obj", 0) == writer.value("obj", -1), "один фасад знищено - другий пише");

    second->Set("LogPath", "");
    check(second->Connect() && passport(*second, false, ""), "порожній LogPath і Подключить вимикають журнал");

    auto bare = PrivatDevice(create, destroy, 3004, privat.emu.Port());   // як принтер: LogPath не передано
    bare->Call(L"ИспользоватьЛогирование", { "info", path });
    check(bare->Connect() && passport(*bare, true, path), "LogPath не передано: Подключить журналу не чіпає");

    // Відкритий журнал на запис більше ніхто не відкриє.
    const auto writable = [&] { return std::ofstream(path, std::ios::app).is_open(); };
    second.reset();
    check(!writable(), "живий ще один фасад - файл відкрито");
    bare.reset();
    check(writable(), "знищено останній фасад - файл закрито");
    std::remove(path.c_str());
}

/// Сума не числом - 12 до дроту, а не нуль на термінал; СуммаОригинальнойОперации рядком не обходить відмови (§5.2.4).
static void TestAmountType(BpoDevice& d, const std::string& tag, int rev, const std::string& rrn, const std::function<int()>& commands) {
    using D = BpoDevice;
    int n = 0;
    const auto refused = [&](const std::string& what, bool summary, const std::function<bool()>& command) {
        const std::string id = "amount-type-" + std::to_string(++n);
        const int before = commands();
        d.Call(L"УстановитьРеквизитыИсходнойОперации", { R"({"rrn":"STALE"})" });
        d.SetRequestId(id);
        const bool ok = command();
        const long number = d.Error();
        CHECK(!ok && number == 12 && commands() == before, (tag + what + " -> 12, на дроті нічого: " + std::to_string(number)).c_str());
        if (!summary) return;
        const json s = Summary(d, id);
        CHECK(Str(s, "verdict") == "rejected" && s["requestedAmount"].is_null(), (tag + what + ": підсумок " + s.dump()).c_str());
    };
    const std::pair<D::As, const char*> types[] = {
        { D::As::Text, "рядок" }, { D::As::Bool, "Булево" }, { D::As::Date, "Дата" }, { D::As::Empty, "порожній" } };
    for (const auto& [as, name] : types) {
        for (const auto kind : { D::Pay, D::Refund, D::Void })
            refused(std::string(name) + ", команда " + std::to_string(kind), true, [&, as = as] {
                D::Slots s; s.amountAs = as;
                return d.Command(kind, 100.50, s);
            });
        refused(std::string(name) + ", НачатьОплату", false, [&, as = as] { return d.StartPurchase(100.50, as); });
        refused(std::string(name) + ", НачатьВозврат", false, [&, as = as] { return d.StartRefund(100.50, "", as); });
        if (rev != 4000 || as == D::As::Empty) continue;
        const int before = commands();
        D::Slots s; s.originalAs = as; s.rrn = rrn;
        const bool ok = d.Command(D::Void, 100.50, s, {}, 200.00);
        CHECK(!ok && d.Error() == 12 && commands() == before, (tag + "СуммаОригинальнойОперации, " + name + " -> 12, на дроті нічого").c_str());
    }
}

static void TestAmountTypes(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev) {
    const std::string tag = "L3-std-type" + std::to_string(rev);
    PrivatTerminal t;
    SsiTerminalEmulator emu;
    CHECK(t.emu.Start() && emu.Start(), (tag + ": емулятори стартували").c_str());
    const auto privat = PrivatDevice(create, destroy, rev, t.emu.Port());
    const auto ssi = SsiDevice(create, destroy, rev, emu.Port());
    const bool ready = privat->Created() && ssi->Created() && privat->Connect() && ssi->Connect();
    CHECK(ready, (tag + ": Подключить").c_str());
    if (!ready) return;
    TestAmountType(*privat, tag + "(ПриватБанк): ", rev, "555000111", [&] { return t.purchases + t.refunds + t.withdrawals; });
    TestAmountType(*ssi, tag + "(SSI): ", rev, "900000000001",
                   [&] { return emu.Count("Purchase") + emu.Count("Refund") + emu.Count("Void"); });
    // Відмова спалила реквізити; порожня СуммаОригинальнойОперации - «не задано».
    BpoDevice::Slots back;
    back.rrn = "555000111";
    const bool refunded = privat->Command(BpoDevice::Refund, 100.50) && t.refundedRrn.empty();
    CHECK(refunded && privat->Command(BpoDevice::Void, 100.50, back) && t.refunds == 2,
          (tag + ": реквізити спалено, скасування з порожньою СуммаОригинальнойОперации проходить").c_str());
    using As = BpoDevice::As;
    // 1С на 4000 завжди передає нуль - «повне скасування».
    if (rev == 4000) for (const As zero : { As::I4, As::Number }) {
        const std::string type = zero == As::I4 ? "I4" : "R8";
        BpoDevice::Slots cancel;
        cancel.rrn = "555000111"; cancel.originalAs = zero;
        const int refunds = t.refunds;
        CHECK(privat->Command(BpoDevice::Void, 100.50, cancel) && t.refunds == refunds + 1,
              (tag + "(ПриватБанк): СуммаОригинальнойОперации 0 (" + type + ") - скасування на дроті").c_str());
        BpoDevice::Slots paid;
        const bool sold = ssi->Command(BpoDevice::Pay, 5.00, paid);
        paid.originalAs = zero;
        const int voids = emu.Count("Void");
        CHECK(sold && ssi->Command(BpoDevice::Void, 5.00, paid) && emu.Count("Void") == voids + 1,
              (tag + "(SSI): СуммаОригинальнойОперации 0 (" + type + ") - скасування на дроті").c_str());
    }
    t.SetPurchase(PrivatTerminal::Answer("0000", "100.00", "555000111", "77"));
    for (const As as : { As::I2, As::I4, As::UI1, As::R4, As::Number }) {
        BpoDevice::Slots sale;
        sale.amountAs = as;
        CHECK(privat->Command(BpoDevice::Pay, 100.00, sale), (tag + ": числовий тип суми " + std::to_string(int(as)) + " проходить").c_str());
    }
}

/// 23 через не названу суму шукають у журналі за цим рядком, хоч який банк і команда; за інших 23 його немає.
static bool LogNamesCause(const std::string& reported, bool unnamed) {
    return !reported.empty() && (reported.find("не названу терміналом суму") != std::string::npos) == unnamed;
}

/// Сценарій 9 і скасування поверненням (§5.2.4).
static void TestPrivatOtherAmount(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-amount: " + what).c_str()); };
    PrivatTerminal t;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;

    const char* const declined =
        R"({"method":"Withdrawal","params":{"responseCode":"0005"},"error":true,"errorDescription":"Declined"})";
    const struct {
        const char* what; BpoDevice::Kind kind; const char* code; const char* amount; const char* withdrawal;
        long number; const char* verdict; const char* operation; const char* text; const char* cancelCode;
        const char* named = nullptr;    // approvedAmount, коли не дорівнює amount
        bool nullAmount = false;        // amount підсумку - null
        const char* invoice = "94";
        bool asNumber = false;          // сума - числом JSON
    } rows[] = {
        { "менша сума", BpoDevice::Pay, "0000", "60.00", PrivatTerminal::kWithdrawn, 22, "rejected", "sale", "на 60.00 замість 100.50", "OK" },
        { "більша сума", BpoDevice::Pay, "0000", "200.00", PrivatTerminal::kWithdrawn, 22, "rejected", "sale", "на 200.00 замість 100.50", "OK" },
        { "0010, сума рівна", BpoDevice::Pay, "0010", "100.50", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "Банк провів оплату на 100.50 (банк повідомив про часткове схвалення, хоч назвав повну суму), операцію скасовано", "OK" },
        { "0010, сума рівна, повернення", BpoDevice::Refund, "0010", "100.50", declined, 23, "review", "refund",
          "Повернено 100.50 (банк повідомив про часткове схвалення, хоч назвав повну суму) (чек 94), розберіть вручну", nullptr },
        { "0010, суму не розібрано", BpoDevice::Pay, "0010", "1.000", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "на нерозпізнану суму («1.000») замість 100.50", "OK" },
        { "копійки без роздільника", BpoDevice::Pay, "0000", "10050", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "на 10050.00 замість 100.50", "OK", "10050.00" },
        { "суму не розібрано", BpoDevice::Pay, "0000", "сміття", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "на нерозпізнану суму («сміття») замість 100.50", "OK" },
        { "суму не розібрано, скасування відхилено", BpoDevice::Pay, "0000", "сміття", declined, 23, "review", "sale",
          "на нерозпізнану суму («сміття») замість 100.50", "BANK_DECLINED", nullptr, true },
        { "суму не названо", BpoDevice::Pay, "0000", "", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "на не названу терміналом суму замість 100.50", "OK" },
        { "не названо ні суми, ні номера чека", BpoDevice::Pay, "0000", "", PrivatTerminal::kWithdrawn, 23, "review", "sale",
          "Банк провів оплату на не названу терміналом суму замість 100.50, номера чека немає. Перевірте операцію на терміналі, "
          "НЕ повторюйте оплату карткою. Термінал має надсилати касі повні дані, це налаштовує банк", "BAD_INPUT", nullptr, true, "" },
        { "суму не названо, скасування відхилено", BpoDevice::Pay, "0000", "", declined, 23, "review", "sale",
          "на не названу терміналом суму замість 100.50", "BANK_DECLINED", nullptr, true },
        { "номер чека із самих пробілів", BpoDevice::Pay, "0000", "60.00", PrivatTerminal::kWithdrawn, 23, "review", "sale",
          "на 60.00 замість 100.50", "BAD_INPUT", nullptr, false, "   " },
        { "число з часткою копійки", BpoDevice::Pay, "0000", "100.504", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "на нерозпізнану суму («100.504») замість 100.50", "OK", nullptr, true, "94", true },
        { "0010, число з часткою копійки", BpoDevice::Pay, "0010", "100.504", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "на нерозпізнану суму («100.504») замість 100.50", "OK", nullptr, true, "94", true },
        { "повернення, суму не розібрано", BpoDevice::Refund, "0000", "сміття", declined, 23, "review", "refund",
          "Повернено нерозпізнану суму («сміття») замість 100.50 (чек 94), розберіть вручну, НЕ повторюйте повернення", nullptr, nullptr, true },
        { "повернення, суму не названо", BpoDevice::Refund, "0000", "", declined, 23, "review", "refund",
          "Повернено не названу терміналом суму замість 100.50 (чек 94), розберіть вручну, НЕ повторюйте повернення", nullptr, nullptr, true },
        { "скасування відхилено", BpoDevice::Pay, "0000", "60.00", declined, 23, "review", "sale", "на 60.00 замість 100.50", "BANK_DECLINED" },
        { "повернення на іншу суму", BpoDevice::Refund, "0000", "200.00", declined, 23, "review", "refund", "Повернено 200.00 замість 100.50 (чек 94), розберіть вручну, НЕ повторюйте повернення", nullptr },
        { "скасування поверненням на іншу суму", BpoDevice::Void, "0000", "60.00", declined, 23, "review", "void", "Повернено 60.00 замість 100.50 (чек 94), розберіть вручну, НЕ повторюйте повернення", nullptr },
        { "скасування поверненням", BpoDevice::Void, "0000", "100.50", declined, 0, "approved", "void", "", nullptr },
    };
    int n = 0;
    for (const auto& row : rows) {
        const std::string id = "other-" + std::to_string(++n);
        const bool sale = row.kind == BpoDevice::Pay;
        {
            std::lock_guard<std::mutex> lk(t.m);
            const json amount = row.asNumber ? json::parse(row.amount) : json(row.amount);
            (sale ? t.purchase : t.refund) = PrivatTerminal::Answer(row.code, amount, "555000888", row.invoice, sale ? "Purchase" : "Refund");
            t.withdrawal = row.withdrawal;
            t.cancelledInvoice.clear();
        }
        const int before = t.withdrawals;
        BpoDevice::Slots slots;
        if (!sale) slots.rrn = "555000111";
        d.SetRequestId(id);
        d.TakeReported();
        const bool ok = d.Command(row.kind, 100.50, slots);
        const std::string reported = d.TakeReported();
        if (row.number == 23) check(LogNamesCause(reported, !*row.amount), std::string(row.what) + ", журнал: " + reported);
        std::string text, machine;
        const long number = d.Error(&text);
        d.Call(L"ПоследняяОшибкаJSON", {}, nullptr, &machine);
        const json error = json::parse(machine, nullptr, false);
        const json s = Summary(d, id);
        check(ok == (row.number == 0) && number == row.number && Str(s, "verdict") == row.verdict
                  && Str(s, "operation") == row.operation && !s.value("cashierMayConfirm", true)
                  && (row.number == 22 ? Empty(s)
                      : (row.nullAmount ? s["amount"].is_null() : s["amount"] == std::stod(row.amount)) && Str(s, "rrn") == (sale ? "555000888" : slots.rrn)),
              std::string(row.what) + " -> " + std::to_string(row.number) + ": " + s.dump());
        const bool cancels = sale && *row.invoice && *row.invoice != ' ';
        check(t.withdrawals == before + (cancels ? 1 : 0) && t.cancelledInvoice == (cancels ? row.invoice : ""),
              std::string(row.what) + ": Withdrawal " + (cancels ? "рівно один, за чеком оплати" : "немає"));
        if (row.number != 0)
            check(text.find(row.text) != std::string::npos && text.find("лише") == std::string::npos
                      && Str(error, "approvedAmount") == (row.named ? row.named : row.amount) && Str(error, "requestedAmount") == "100.50"
                      && Str(error, "deviceCode") == row.code
                      && Str(s["diagnostic"], "cancelCode") == (row.cancelCode ? row.cancelCode : "<немає>"),
                  std::string(row.what) + ": обидві суми в тексті й машинних полях: " + text);
    }
}

/// SSI: суму, якої термінал не підтвердив рівною запитаній, скасовано раз; повернення й скасування - без зворотної команди
/// (§5.2.4). Запис скасування несе суму вихідної оплати, 9.00.
static void TestSsiOtherAmount(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-ssi-amount: " + what).c_str()); };
    using D = BpoDevice;
    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    D& d = *device;
    D::Slots sale;
    check(d.Command(D::Pay, 9.00, sale), "звичайна оплата проходить");
    const struct { const char* what; D::Kind kind; const char* amount; long number; const char* verdict; const char* text;
                   double sum = 9.00; bool rrn = true; } rows[] = {
        { "суму не розібрано", D::Pay, "4,50", 22, "rejected", "на нерозпізнану суму («4,50») замість 9.00" },
        { "суму не названо", D::Pay, "", 22, "rejected", "на не названу терміналом суму замість 9.00" },
        { "повернення, суму не розібрано", D::Refund, "4,50", 23, "review", "Повернено нерозпізнану суму («4,50») замість 9.00" },
        { "повернення, суму не названо", D::Refund, "", 23, "review", "Повернено не названу терміналом суму замість 9.00" },
        { "суму не названо, скасування відхилено", D::Pay, "", 23, "review", "на не названу терміналом суму замість 9.00" },
        { "оплата без RRN", D::Pay, "4,50", 22, "rejected", "на нерозпізнану суму («4,50») замість 9.00", 9.00, false },
        { "скасування на меншу суму", D::Void, "9.00", 23, "review", "Скасовано 9.00 замість 4.00 (чек ", 4.00 },
        { "скасування в точну суму", D::Void, "9.00", 0, "approved", "" },
        { "скасування без RRN оплати", D::Void, "", 12, "rejected", "Оформіть повернення", 9.00, false },
    };
    for (const auto& row : rows) {
        D::Slots slots;
        if (row.kind == D::Void) {
            emu.SetRecordAmount(std::nullopt);
            emu.SetRrnNamed(true);
            check(d.Command(D::Pay, 9.00, slots), std::string(row.what) + ": вихідна оплата");
            if (!row.rrn) slots.rrn = "   ";
        }
        emu.SetRecordAmount(row.amount);
        emu.SetRrnNamed(row.rrn);
        const int before = emu.Count("Void");
        if (row.kind == D::Refund) { slots.rrn = sale.rrn; slots.auth = sale.auth; }
        if (row.kind == D::Pay && row.number == 23) emu.RejectNext("Void", "E07");
        d.SetRequestId(row.what);
        d.TakeReported();
        const bool ok = d.Command(row.kind, row.sum, slots);
        const std::string reported = d.TakeReported();
        if (row.number == 23) check(LogNamesCause(reported, !*row.amount), std::string(row.what) + ", журнал: " + reported);
        std::string text, machine;
        const long number = d.Error(&text);
        d.Call(L"ПоследняяОшибкаJSON", {}, nullptr, &machine);
        const json s = Summary(d, row.what);
        const bool sent = row.number != 12, voided = row.kind == D::Void && sent;
        check(ok == (row.number == 0) && number == row.number && Str(s, "verdict") == row.verdict
                  && (voided ? s["amount"] == 9.00 : s["amount"].is_null()) && text.find(row.text) != std::string::npos
                  && (row.number < 22 || Str(json::parse(machine, nullptr, false), "approvedAmount") == row.amount)
                  && emu.Count("Void") == before + (row.kind != D::Refund && sent ? 1 : 0),
              std::string(row.what) + " -> " + std::to_string(row.number) + ": " + text + " " + s.dump());
    }
}

/// Рядок «сума у відповіді термінала -> конверт для 1С». approved == nullptr - контроль: сума рівна запитаній.
struct JsonAmountRow { const char* what; const char* code; json amount; const char* approved; const char* text; };

static bool JsonSaysAmount(const json& r, const JsonAmountRow& row, bool sale, const char* requested) {
    if (!r.is_object() || !r.contains("payload")) return false;
    const json& p = r["payload"];
    if (Str(r, "deviceCode") != row.code || Str(r, "source") != "bank" || Str(p, "rrn").empty() || Str(p, "rrn") == "<немає>"
        || Str(p, "invoiceNumber").empty() || Str(p, "invoiceNumber") == "<немає>") return false;
    if (!row.approved) return r.value("ok", false) && Str(r, "code") == "OK" && !p.contains("approvedAmount");
    const std::string text = Str(r, "description");
    return !r.value("ok", true) && Str(r, "code") == "PARTIAL_APPROVED" && Str(p, "approvedAmount") == row.approved
        && Str(p, "requestedAmount") == requested && text.find(row.text) != std::string::npos
        && text.find(sale ? "НЕ повторюйте оплату" : "НЕ повторюйте повернення") != std::string::npos;
}
static bool WaitDone(BpoDevice& d) { return WaitFor(20000, [&] { return d.Number(L"OperationState") == 3; }); }
static json JsonResult(BpoDevice& d) {
    std::string text;
    d.Call(L"РезультатОперацииJSON", {}, nullptr, &text);
    return json::parse(text, nullptr, false);
}

/// Результат JSON каже правду про суму (§5.2.4): прямий клас, синхронно й асинхронно, і асинхронна пара фасаду.
/// Скасування тут немає ніколи. Під гейтом вердикт чужий: лишається UNKNOWN_OUTCOME.
static void TestPrivatJsonAmount(GetClassObjectPtr create, DestroyObjectPtr destroy, bool direct) {
    const std::string tag = direct ? "L3-std-json(прямий): " : "L3-std-json(БПО): ";
    const auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };
    PrivatTerminal t;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = direct ? std::make_unique<BpoDevice>(create, destroy, L"ECRPrivatJSON", 0)
                               : PrivatDevice(create, destroy, 3004, t.emu.Port());
    check(device->Created() && (direct ? device->Call(L"Connect", { "tcp://127.0.0.1:" + std::to_string(t.emu.Port()) }) : device->Connect()),
          "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;
    if (direct) check(d.EnableEvents(), "ВключитьСобытия");
    // Подія - рівно одна й той самий конверт, що віддає читання; state - за ok.
    const auto sameEvent = [&](const json& result) {
        const std::vector<std::string> events = d.TakeResultEvents();
        json event = events.size() == 1 ? json::parse(events[0], nullptr, false) : json();
        if (!event.is_object() || !result.is_object()) return false;
        const std::string state = Str(event, "state");
        event.erase("state");
        return event == result && state == (result.value("ok", false) ? "Done" : "Error");
    };
    const std::vector<std::string> args[] = { { "100.50", "555000111" }, { "100.50" } };   // [sale]
    const auto start = [&](bool sale) {
        const bool started = direct ? d.Call(sale ? L"НачатьОплату" : L"НачатьВозврат", args[sale])
                                    : sale ? d.StartPurchase(100.50) : d.StartRefund(100.50, "555000111");
        return started && WaitDone(d);
    };

    const JsonAmountRow rows[] = {
        { "інша сума", "0000", "200.00", "200.00", "200.00 замість 100.50" },
        { "0010", "0010", "60.00", "60.00", "60.00 замість 100.50" },
        { "0010, сума рівна", "0010", "100.50", "100.50", "100.50 (банк повідомив про часткове схвалення, хоч назвав повну суму)" },
        { "суму не названо", "0000", "", "", "не названу терміналом суму замість 100.50" },
        { "суму не розібрано", "0000", 100.504, "100.504", "нерозпізнану суму («100.504») замість 100.50" },
        { "рівна сума", "0000", "100.50", nullptr, "" },
    };
    for (const JsonAmountRow& row : rows) for (const bool sale : { true, false }) {
        const std::string what = std::string(sale ? "оплата, " : "повернення, ") + row.what;
        {
            std::lock_guard<std::mutex> lk(t.m);
            (sale ? t.purchase : t.refund) =
                PrivatTerminal::Answer(row.code, row.amount, "555000888", "94", sale ? "Purchase" : "Refund");
        }
        const int sent = t.purchases + t.refunds;
        const bool done = start(sale);
        const json async = JsonResult(d);
        check(done && JsonSaysAmount(async, row, sale, "100.50") && t.purchases + t.refunds == sent + 1, what + ", асинхронно: " + async.dump());
        if (!direct) continue;
        check(sameEvent(async), what + ": подія асинхронної команди = результат");
        std::string text;
        d.Call(sale ? L"Оплата" : L"Возврат", args[sale], nullptr, &text);
        const json sync = json::parse(text, nullptr, false);
        check(JsonSaysAmount(sync, row, sale, "100.50") && JsonResult(d) == sync, what + ", синхронно й повторним читанням: " + sync.dump());
        check(sameEvent(sync), what + ": подія синхронної команди = результат");
    }

    // Незабраний результат на іншу суму тримає гейт: далі йде відповідь про ПОПЕРЕДНЮ операцію.
    t.SetPurchase(PrivatTerminal::Answer("0000", "200.00", "555000888", "95"));
    const int sent = t.purchases;
    const auto held = [&](const json& r) {
        return r.is_object() && !r.value("ok", true) && Str(r, "code") == "UNKNOWN_OUTCOME" && r["payload"].contains("outcome")
            && !r["payload"].contains("approvedAmount") && t.purchases == sent + 1;
    };
    json r;
    if (start(true) && start(true)) r = JsonResult(d);
    check(held(r), "друга НачатьОплату під гейтом -> UNKNOWN_OUTCOME: " + r.dump());
    if (direct) {
        t.SetPurchase(PrivatTerminal::Answer("0000", "200.00", "555000888", "96"));
        std::string text;
        if (start(true)) d.Call(L"Оплата", args[1], nullptr, &text);
        r = json::parse(text, nullptr, false);
        check(r.is_object() && Str(r, "code") == "UNKNOWN_OUTCOME" && r["payload"].contains("outcome") && t.purchases == sent + 2,
              "Оплата під гейтом -> UNKNOWN_OUTCOME: " + r.dump());
        check(d.TakeResultEvents().size() == 2, "подій result - лише від двох оплат, що дійшли до термінала; гейт їх не шле");
    }
    check(t.withdrawals == 0, "Withdrawal на дроті немає");
}

static void TestSsiJsonAmount(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-json(SSI): " + what).c_str()); };
    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;
    BpoDevice::Slots paid;
    check(d.Command(BpoDevice::Pay, 9.00, paid), "оплата, яку повертатимуть, проходить");
    const JsonAmountRow rows[] = {   // SSI називає суму копійками
        { "інша сума", "00", "1800", "18.00", "18.00 замість 9.00" },
        { "суму не названо", "00", "", "", "не названу терміналом суму замість 9.00" },
        { "суму не розібрано", "00", "4,50", "4,50", "нерозпізнану суму («4,50») замість 9.00" },
        { "рівна сума", "00", "900", nullptr, "" },
    };
    for (const JsonAmountRow& row : rows) for (const bool sale : { true, false }) {
        emu.SetRecordAmount(row.amount.get<std::string>());
        if (!sale) d.Call(L"SetOriginalRef", { json{ { "rrn", paid.rrn }, { "approvalCode", paid.auth } }.dump() });
        const bool done = (sale ? d.StartPurchase(9.00) : d.StartRefund(9.00, paid.rrn)) && WaitDone(d);
        const json r = JsonResult(d);
        check(done && JsonSaysAmount(r, row, sale, "9.00"), std::string(sale ? "оплата, " : "повернення, ") + row.what + ": " + r.dump());
    }
    emu.SetRecordAmount("1800");
    const int sent = emu.Count("Purchase");
    json r;
    if (d.StartPurchase(9.00) && WaitDone(d) && d.StartPurchase(9.00) && WaitDone(d)) r = JsonResult(d);
    check(r.is_object() && !r.value("ok", true) && Str(r, "code") == "UNKNOWN_OUTCOME" && r["payload"].contains("outcome")
              && emu.Count("Purchase") == sent + 1,
          "друга НачатьОплату під гейтом -> UNKNOWN_OUTCOME: " + r.dump());
    check(emu.Count("Void") == 0, "Void на дроті немає");
}

/// Сценарії 6, 7, 8 однакові для обох банків і ревізій.
/// commands - скільки запитів термінал узагалі отримав.
static void TestSummaryCommon(BpoDevice& d, int rev, const std::string& tag, const std::function<int()>& commands) {
    using D = BpoDevice;
    const auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };

    // Сума з часткою копійки: запитане мусить дорівнювати переданому, тож округлити її не можна (§5.2.4).
    for (const double amount : { 100.504, 100.505 }) {
        const auto pay = [&](D::Kind kind) {
            D::Slots s; s.rrn = "R1"; s.auth = "A1"; s.invoice = "000001";
            return d.Command(kind, amount, s);
        };
        const struct { const char* what; bool summary; std::function<bool()> command; } all[] = {
            { "оплата", true, [&] { return pay(D::Pay); } }, { "повернення", true, [&] { return pay(D::Refund); } },
            { "скасування", true, [&] { return pay(D::Void); } }, { "НачатьОплату", false, [&] { return d.StartPurchase(amount); } },
            { "НачатьВозврат", false, [&] { return d.StartRefund(amount, "R1"); } },
        };
        for (const auto& c : all) {
            const std::string id = std::string(c.what) + std::to_string(amount);
            const int before = commands();
            d.SetRequestId(id);
            const bool ok = c.command();
            std::string text;
            const long number = d.Error(&text);
            check(!ok && number == 12 && text.find("не більше двох знаків після коми") != std::string::npos && commands() == before
                      && (!c.summary || Str(Summary(d, id), "verdict") == "rejected"),
                  id + " -> 12, на дроті нічого: " + text);
        }
    }

    struct Refusal { const char* what; const char* operation; long number; std::function<bool()> command; };
    std::vector<Refusal> refusals = {
        { "чужий ИДУстройства", "sale", 1, [&] { D::Slots s; return d.Command(D::Pay, 100.50, s, "НЕ-ТОЙ"); } },
        { "суперечливі реквізити", "refund", 12, [&] {
            d.Call(L"SetOriginalRef", { R"({"rrn":"X"})" });
            D::Slots s; s.rrn = "R1";
            return d.Command(D::Refund, 100.50, s);
        } },
        { "скасування без реквізитів", "void", 12, [&] { return d.Command(D::Void, 100.50); } },
        { "скасування на нуль", "void", 12, [&] {
            D::Slots s; s.rrn = "R1"; s.auth = "A1"; s.invoice = "000001";
            return d.Command(D::Void, 0.00, s);
        } },
    };
    if (rev == 4000) {
        refusals.push_back({ "часткове скасування", "void", 3, [&] {
            D::Slots s; s.rrn = "R1"; s.invoice = "000001";
            return d.Command(D::Void, 100.50, s, {}, 200.00);
        } });
        refusals.push_back({ "видача готівки", "sale", 3, [&] {
            return d.Call(L"PayByPaymentCardWithCashWithdrawal", { d.Id(), "", "", "", "", "", "", "", "", "" });
        } });
    }
    for (std::size_t i = 0; i < refusals.size(); ++i) {
        const std::string id = "refused-" + std::to_string(i);
        const int before = commands();
        d.SetRequestId(id);
        const bool ok = refusals[i].command();
        const long number = d.Error();
        const json s = Summary(d, id);
        check(!ok && number == refusals[i].number && commands() == before && Str(s, "status") == "found"
                  && Str(s, "verdict") == "rejected" && Empty(s)
                  && Str(s, "operation") == refusals[i].operation && !Str(s, "description").empty(),
              std::string("відмова до драйвера, ") + refusals[i].what + " -> " + std::to_string(number) + ", rejected, на дроті нічого: " + s.dump());
    }

    check(PayAs(d, "paid"), "оплата проходить");
    const json paid = Summary(d, "paid");
    bool keys = true;
    for (const char* key : { "status", "requestId", "verdict", "cashierMayConfirm", "description", "operation", "requestedAmount",
                             "amount", "rrn", "approvalCode", "invoiceNumber", "pan", "dateTime", "terminalId", "merchantId",
                             "receiptText", "reference", "previous", "diagnostic" })
        if (!paid.contains(key)) { keys = false; std::printf("  немає ключа підсумку: %s\n", key); }
    check(keys && Str(paid, "verdict") == "approved" && paid["requestedAmount"] == 100.50 && paid["amount"] == 100.50
              && !Str(paid, "rrn").empty() && !Str(paid, "invoiceNumber").empty() && !Str(paid, "receiptText").empty()
              && paid["previous"].is_null() && paid["diagnostic"].is_object(),
          "підсумок оплати - approved, усі ключі: " + paid.dump());

    check(!d.Call(L"АварийнаяОтменаОперации", { d.Id() }) && d.Error() == 3, "АварийнаяОтменаОперации -> 3");
    const bool same = Summary(d, "paid") == paid;
    const bool unknown = Str(Summary(d, "nobody"), "status") == "unknown_request";
    const bool empty = Str(Summary(d, ""), "status") == "error";
    check(same && unknown && empty && d.Error() == 3, "аварійна відміна пам'яті не чіпає, підсумок не чіпає ПолучитьОшибку");
    check(d.Disconnect() && Summary(d, "paid") == paid, "після Отключить підсумок читається");
}

static void TestPrivatSummary(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev) {
    const std::string tag = "L3-std-privat" + std::to_string(rev) + ": ";
    PrivatTerminal t;
    CHECK(t.emu.Start(), (tag + "емулятор стартував").c_str());
    const auto device = PrivatDevice(create, destroy, rev, t.emu.Port());
    CHECK(device->Created() && device->Connect(), (tag + "Подключить").c_str());
    if (!device->Created()) return;
    // Той самий запис суми з комою: 1С дістає її з вердикту.
    t.SetPurchase(PrivatTerminal::Answer("0000", "100,50", "555000110", "76"));
    BpoDevice::Slots slots;
    CHECK(device->Command(BpoDevice::Pay, 100.50, slots) && slots.amount == 100.50,
          (tag + "\"100,50\" -> СуммаОперации 100.50").c_str());
    t.SetPurchase(PrivatTerminal::Answer("0000", "100.50", "555000111", "77"));
    TestSummaryCommon(*device, rev, tag, [&] { return t.purchases + t.refunds + t.withdrawals; });
}

static void TestSsiSummary(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev) {
    const std::string tag = "L3-std-ssi" + std::to_string(rev) + ": ";
    SsiTerminalEmulator emu;
    CHECK(emu.Start(), (tag + "емулятор стартував").c_str());
    const auto device = SsiDevice(create, destroy, rev, emu.Port());
    CHECK(device->Created() && device->Connect(), (tag + "Подключить").c_str());
    if (!device->Created()) return;
    CHECK(device->Command(BpoDevice::Pay, 0.1 + 0.2), (tag + "0.1 + 0.2 - це 0.30, оплата проходить").c_str());
    TestSummaryCommon(*device, rev, tag, [&] { return static_cast<int>(emu.Received().size()); });
}

/// Сценарій 1. Синхронна оплата SSI лишає долю невідомою, лише коли термінал мовчить хвилину: час справжній.
static void TestSsiHeldByApproved(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-held: " + what).c_str()); };
    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    emu.SetStepMs(100, 1500);
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;

    std::thread cut([&] {
        WaitFor(10000, [&] { return emu.Status() == "S04"; });
        emu.SetOnline(false);   // банк відповідає вже без нас
    });
    const bool paid = PayAs(d, "first", 9.00);
    cut.join();
    check(!paid && d.Error() == 17 && Str(Summary(d, "first"), "verdict") == "pending", "оплата обірвалась -> 17, pending");
    emu.SetOnline(true);
    check(!PayAs(d, "second", 9.00) && d.Error() == 17 && emu.Count("Purchase") == 1, "нова оплата -> 17, на дріт не пішла");
    const json s = Summary(d, "second");
    const json previous = s.value("previous", json());
    check(Str(s, "verdict") == "rejected" && Str(previous, "requestId") == "first" && Str(previous, "verdict") == "approved"
              && previous.value("amount", json()) == 9.00 && !Str(previous, "rrn").empty(),
          "її підсумок - rejected, previous - перша, approved: " + s.dump());
}

/// Сценарій 5. Автоскасування лишило долю невідомою (обрив - справжня хвилина), далі термінал називає його результат.
/// Долю тут з'ясовує гейт: наступної оплати, а для чужого RRN - звірки.
static void TestSsiReversalUnknown(GetClassObjectPtr create, DestroyObjectPtr destroy, SsiTerminalEmulator::Outcome reversal) {
    using Outcome = SsiTerminalEmulator::Outcome;
    const bool reversed = reversal == Outcome::Approve;
    const bool report = reversal == Outcome::WrongRrn;
    const auto check = [&](bool ok, const std::string& what) {
        CHECK(ok, (std::string("L3-std-reversal, ") + (reversed ? "підтверджено: " : report ? "інший RRN: " : "відхилено: ") + what).c_str());
    };
    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    emu.SetStepMs(100, 1500);
    emu.SetOutcome(Outcome::Partial);
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;
    std::string text;
    const std::string charged = "Попередню оплату проведено на 4.50 замість 9.00, ";
    const std::string notDone = report ? "Звірку не виконано" : "Нову команду не виконано";
    const auto held = [&](const std::string& id) {   // true - відповідь гейта
        const bool ok = report ? d.Call(L"CardDayTotals", { d.Id(), "" }) : PayAs(d, id, 9.00);
        return !ok && d.Error(&text) == 17;
    };

    std::thread cut([&] {
        // Наслідок команди емулятор бере на її старті: оплата вже часткова, скасування дістане новий.
        WaitFor(10000, [&] { return emu.Count("Purchase") == 1; });
        emu.SetOutcome(reversal);
        WaitFor(20000, [&] { return emu.Count("Void") == 1 && emu.Status() == "S04"; });
        emu.SetOnline(false);
    });
    const bool paid = PayAs(d, "sale", 9.00);
    cut.join();
    check(!paid && d.Error() == 24 && emu.Count("Void") == 1, "обрив на автоскасуванні -> 24");
    const bool pending = held("next");
    check(pending && text == charged + "результат скасування ще з'ясовується. " + notDone + ", НЕ повторюйте оплату карткою",
          "гейт, доля невідома -> 17 про оплату: " + text);
    json s;
    if (!report) {
        s = Summary(d, "next");
        const json previous = s.value("previous", json());
        check(Str(s, "verdict") == "rejected" && Str(previous, "requestId") == "sale" && Str(previous, "verdict") == "pending"
                  && Str(previous, "operation") == "sale" && previous.value("requestedAmount", json()) == 9.00
                  && Str(previous, "reference").empty()
                  && Str(previous["diagnostic"], "reason") == "DISCONNECTED" && Str(previous["diagnostic"], "cancelCode") == "UNKNOWN_OUTCOME",
              "previous - оплата, а не її приховане скасування; pending: " + s.dump());
    }

    emu.SetOnline(true);
    const bool settled = WaitFor(30000, [&] { return !held("later") || text.find("ще з'ясовується") == std::string::npos; });
    const std::string expected = reversed ? "її скасовано. " + notDone + ", повторіть команду"
        : "скасування не підтверджено (чек 000102). " + notDone + ". Розберіть попередню операцію вручну, НЕ повторюйте оплату карткою";
    check(settled && text == charged + expected && emu.Count("Purchase") == 1 && emu.Count("ZReport") == 0,
          "гейт, долю з'ясовано -> 17 про оплату: " + text);
    s = Summary(d, "sale");
    if (reversed)
        check(Str(s, "verdict") == "rejected" && Empty(s) && s["requestedAmount"] == 9.00
                  && Str(s, "description").find("4.50 замість 9.00") != std::string::npos,
              "оплата - rejected, поля порожні: " + s.dump());
    else
        check(Str(s, "verdict") == "review" && !s.value("cashierMayConfirm", true) && s["amount"] == 4.50 && !Str(s, "rrn").empty()
                  && Str(s, "description").find("НЕ повторюйте") != std::string::npos,
              "оплата - review, вирішує оператор, поля оплати: " + s.dump());
    const bool repeated = PayAs(d, "sale", 9.00);
    const long number = d.Error(&text);
    check(!repeated && number == 17 && text.find(kRepeatText) != std::string::npos && emu.Count("Purchase") == 1,
          "повтор ідентифікатора оплати на дріт не йде: " + text);
}

/// Термінал скасував не ту операцію: це не 22, хоч скасування й успішне.
static void TestSsiReversalWrongRrn(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-wrongrrn: " + what).c_str()); };
    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    emu.SetOutcome(SsiTerminalEmulator::Outcome::Partial);
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    std::thread change([&] {
        WaitFor(10000, [&] { return emu.Count("Purchase") == 1; });
        emu.SetOutcome(SsiTerminalEmulator::Outcome::WrongRrn);
    });
    const bool paid = PayAs(*device, "sale", 9.00);
    change.join();
    const json s = Summary(*device, "sale");
    check(!paid && device->Error() == 24 && emu.Count("Void") == 1 && Str(s, "verdict") == "review" && s["amount"] == 4.50,
          "автоскасування з іншим RRN -> 24, review: " + s.dump());
}

/// Команда, у якої з реквізитів лише посилання.
static bool ByReference(BpoDevice& d, const std::string& requestId, BpoDevice::Kind kind, const std::string& reference, double amount) {
    d.Call(L"УстановитьРеквизитыИсходнойОперации", { json{ { "reference", reference } }.dump() });
    d.SetRequestId(requestId);
    return d.Command(kind, amount);
}

/// Рядки-відмови §5.3.3: BAD_INPUT до дроту. own - посилання оплати на цьому терміналі, foreign - іншого банку,
/// commands - скільки запитів термінал узагалі отримав.
static void TestReferenceRefusals(BpoDevice& d, const std::string& tag, const std::string& own, const std::string& foreign,
                                  const std::function<int()>& commands) {
    using D = BpoDevice;
    const struct { const char* what; std::string setter; const char* rrn; const char* text; bool accepted = true; } rows[] = {
        { "реквізит команди інший", json{ { "reference", own } }.dump(), "R-OTHER", "СсылочныйНомер команди не збігається" },
        { "ключ сеттера інший", json{ { "reference", own }, { "rrn", "R-OTHER" } }.dump(), "", "СсылочныйНомер не збігається з посиланням" },
        { "інший банк", json{ { "reference", foreign } }.dump(), "", "іншого банку" },
        { "обрізане", json{ { "reference", own.substr(0, own.size() - 1) } }.dump(), "", "пошкоджене" },
        { "новіша версія", R"({"reference":"SA2.ssi.r=900000000001.F0C3B220"})", "", "Оновіть компоненту" },
        { "reference не рядок", R"({"reference":123})", "", "передано з помилкою", false },
        { "обрізаний JSON", json{ { "reference", own } }.dump().substr(0, 20), "", "передано з помилкою", false },
        { "JSON не об'єкт", json(own).dump(), "", "передано з помилкою", false },
        { "сусідній ключ не рядок", json{ { "reference", own }, { "rrn", 555 } }.dump(), "", "передано з помилкою", false },
        { "лише ключ не рядок", R"({"rrn":555})", "", "передано з помилкою", false },
    };
    const auto refused = [&](const std::string& what, const char* text, const std::function<bool()>& command) {
        const int before = commands();
        const bool ok = command();
        std::string error;
        const long number = d.Error(&error);
        CHECK(!ok && number == 12 && error.find(text) != std::string::npos && error.find("SA") == std::string::npos
                  && commands() == before,
              (tag + what + " -> 12, на дроті нічого: " + error).c_str());
    };
    int n = 0;
    for (const auto& row : rows) {
        for (const auto kind : { D::Refund, D::Void }) {
            const std::string id = "ref-refused-" + std::to_string(++n);
            refused(std::string(row.what) + (kind == D::Refund ? ", повернення" : ", скасування"), row.text, [&] {
                const bool accepted = d.Call(L"УстановитьРеквизитыИсходнойОперации", { row.setter }) == row.accepted;
                d.SetRequestId(id);
                D::Slots s;
                s.rrn = row.rrn;
                return !accepted || d.Command(kind, 1.00, s);
            });
            CHECK(Str(Summary(d, id), "verdict") == "rejected", (tag + row.what + ": вердикт rejected").c_str());
        }
        refused(std::string(row.what) + ", НачатьВозврат", row.text, [&] {
            return d.Call(L"УстановитьРеквизитыИсходнойОперации", { row.setter }) != row.accepted || d.StartRefund(1.00, row.rrn);
        });
    }
}

// Посилання чужих банків - еталони формату 1 (ecr_privatjson_selftest, TestReferenceCodec).
static const char* const kPrivatReference = "SA1.privat.r=555000111.185D539D";
static const char* const kSsiReference = "SA1.ssi.r=900000000001.a=A00001.i=000101.t=TERM0001.EC01EB17";

/// Повернення й скасування самим reference (§5.3).
static void TestPrivatReference(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const std::string tag = "L3-std-ref-privat: ";
    const auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };
    using D = BpoDevice;
    PrivatTerminal t;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    D& d = *device;
    const auto refundedRrn = [&] { std::lock_guard<std::mutex> lk(t.m); return t.refundedRrn; };

    check(PayAs(d, "sale"), "оплата проходить");
    const json paid = Summary(d, "sale");
    const std::string reference = Str(paid, "reference");
    check(reference == kPrivatReference && Str(paid, "terminalId") == "TSTSALE2", "reference оплати - еталонний: " + paid.dump());
    for (const auto kind : { D::Refund, D::Void }) {
        const std::string what = kind == D::Refund ? "повернення" : "скасування поверненням";
        const int before = t.refunds;
        const bool ok = ByReference(d, what, kind, reference, 100.50);
        const json s = Summary(d, what);
        check(ok && t.refunds == before + 1 && refundedRrn() == "555000111" && Str(s, "verdict") == "approved"
                  && Str(s, "reference").empty(),
              what + " самим reference -> Refund з RRN оплати: " + s.dump());
    }
    TestReferenceRefusals(d, tag, reference, kSsiReference, [&] { return t.purchases + t.refunds + t.withdrawals; });

    D::Slots blank;
    blank.rrn = " ";
    const int before = t.refunds;
    check(d.Command(D::Refund, 100.50, blank) && t.refunds == before + 1 && refundedRrn().empty(),
          "RRN із самих пробілів - порожній");

    // Гроші списано на іншу суму й не повернуто: оператор мусить мати чим повернути.
    t.SetPurchase(PrivatTerminal::Answer("0000", "60.00", "555000999", "95"));
    { std::lock_guard<std::mutex> lk(t.m); t.withdrawal = R"({"method":"Withdrawal","params":{"responseCode":"0005"},"error":true,"errorDescription":"Declined"})"; }
    check(!PayAs(d, "charged") && d.Error() == 23, "оплату на іншу суму не скасовано -> 23");
    const std::string charged = Str(Summary(d, "charged"), "reference");
    { std::lock_guard<std::mutex> lk(t.m); t.refund = PrivatTerminal::Answer("0000", "60.00", "555000223", "96", "Refund"); }
    check(!charged.empty() && ByReference(d, "charged-back", D::Refund, charged, 60.00) && refundedRrn() == "555000999",
          "23: reference є, і повернення ним проходить");
}

static void TestSsiReference(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const std::string tag = "L3-std-ref-ssi: ";
    const auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };
    using D = BpoDevice;
    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    const auto device = SsiDevice(create, destroy, 4000, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    D& d = *device;

    check(PayAs(d, "sale", 9.00), "оплата проходить");
    const json paid = Summary(d, "sale");
    const std::string reference = Str(paid, "reference");
    check(d.Disconnect() && Summary(d, "sale") == paid && d.Connect(), "після Отключить підсумок і reference ті самі");
    check(!reference.empty() && ByReference(d, "back", D::Refund, reference, 4.00)
              && LastParam(emu, "Refund", "authCode") == Str(paid, "approvalCode"),
          "повернення самим reference -> Refund з кодом авторизації оплати: " + paid.dump());

    TestReferenceRefusals(d, tag, reference, kPrivatReference, [&] { return static_cast<int>(emu.Received().size()); });

    // Номер чека діє лише на своєму терміналі: оплата - TERM0001, підключено TERM0002.
    std::string text;
    const auto refusedVoid = [&](const char* id, const char* why) {
        const std::size_t before = emu.Received().size();
        const bool ok = ByReference(d, id, D::Void, reference, 9.00);
        return !ok && d.Error(&text) == 12 && text.find(why) != std::string::npos && emu.Received().size() == before;
    };
    emu.SetMerchants({ "MERCHANT0000001", "MERCHANT0000002" });
    d.Set("MerchantId", "MERCHANT0000002");
    const bool other = d.Connect() && refusedVoid("other", "на іншому терміналі");
    check(other, "скасування на іншому терміналі -> 12, на дроті нічого: " + text);
    check(ByReference(d, "other-back", D::Refund, reference, 1.00) && LastParam(emu, "Refund", "merchantId") == "MERCHANT0000002",
          "повернення на іншому терміналі дозволено");
    d.Set("MerchantId", "MERCHANT0000001");
    emu.SetTerminalNamed(false);
    const bool unnamed = d.Connect() && refusedVoid("unnamed", "не назвав");
    check(unnamed, "термінал не назвав свого номера -> 12, на дроті нічого: " + text);
    emu.SetTerminalNamed(true);
    check(d.Connect(), "Подключить до свого термінала");

    check(ByReference(d, "void", D::Void, reference, 9.00) && emu.Count("Void") == 1
              && LastParam(emu, "Void", "invoiceNum") == Str(paid, "invoiceNumber") && Str(Summary(d, "void"), "reference").empty(),
          "скасування самим reference -> Void за чеком оплати");

    // Порожнє посилання - окремі ключі, як до стандарту.
    d.Call(L"УстановитьРеквизитыИсходнойОперации", { R"({"reference":" ","approvalCode":"A77777"})" });
    check(d.Command(D::Refund, 1.00) && LastParam(emu, "Refund", "authCode") == "A77777", "reference порожнє -> окремі ключі");
}

/// Скільки запитів термінал дістав про операцію uid.
static int AsksAbout(const SsiTerminalEmulator& emu, const std::string& uid) {
    int count = 0;
    for (const auto& request : emu.Received())
        if (request.contains("params") && request["params"].is_object()
            && request["params"].value("transactionUid", std::string{}) == uid) ++count;
    return count;
}

/// Інваріант 9: команда для попереднього термінала не йде нікуди (§5.4 п. 1, 2).
static void TestSsiDeviceIdentity(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-identity: " + what).c_str()); };
    using D = BpoDevice;
    SsiTerminalEmulator first, second, gone;
    check(first.Start() && second.Start() && gone.Start(), "емулятори стартували");
    const int deadPort = gone.Port();
    gone.Stop();
    const auto device = SsiDevice(create, destroy, 3004, first.Port());
    const auto twin = SsiDevice(create, destroy, 4000, first.Port());
    if (!device->Created() || !twin->Created()) { check(false, "об'єкти створено"); return; }
    D& d = *device;
    const bool connected = d.Connect() && twin->Connect();
    const std::string firstId = d.Id();
    check(connected && firstId.size() == 20 && firstId.rfind("SSI-", 0) == 0 && twin->Id() == firstId,
          "однакові налаштування, два об'єкти -> той самий ИДУстройства: " + firstId);
    twin->Set("MerchantId", "MERCHANT0000001");
    check(twin->Connect() && twin->Id() == firstId, "порожній і явний мерчант -> той самий ИДУстройства");
    check(PayAs(d, "on-first") && first.Count("Purchase") == 1, "оплата на першому терміналі");

    int n = 0;
    const auto refused = [&](const std::string& what, const std::string& id) {
        const std::size_t before = first.Received().size() + second.Received().size();
        const std::string request = "stale-" + std::to_string(++n);
        d.SetRequestId(request);
        D::Slots slots;
        const bool paid = d.Command(D::Pay, 100.50, slots, id);
        const long payment = d.Error();
        const bool totals = d.Call(L"CardDayTotals", { id, "" });
        const std::size_t wire = first.Received().size() + second.Received().size() - before;
        check(!paid && payment == 1 && !totals && d.Error() == 1 && wire == 0 && Str(Summary(d, request), "verdict") == "rejected",
              what + " -> Ложь, 1, rejected; запитів до терміналів " + std::to_string(wire));
    };
    d.SetNumber("Port", second.Port());
    check(d.Connect() && d.Id() != firstId, "Подключить до другого -> інший ИДУстройства");
    refused("старий ИДУстройства", firstId);
    const bool closed = d.Call(L"Disconnect", { firstId });
    check(!closed && d.Error() == 1 && PayAs(d, "on-second") && second.Count("Purchase") == 1 && first.Count("Purchase") == 1,
          "Отключить зі старим ИДУстройства нового каналу не закриває");
    d.SetNumber("Port", deadPort);
    check(!d.Connect() && d.Error() == 1, "нова адреса не відповідає -> Ложь");
    refused("ИДУстройства, чинний до невдалого Подключить", d.Id());
}

/// Обірвати наступну команду method, коли її веде банк; синхронна оплата чекає справжню хвилину.
static bool PayAndLose(BpoDevice& d, SsiTerminalEmulator& emu, const std::string& id, const char* method) {
    std::thread cut([&] {
        WaitFor(20000, [&] { return emu.Count(method) == 1 && emu.Status() == "S04"; });
        emu.SetOnline(false);
    });
    const bool paid = PayAs(d, id, 9.00);
    cut.join();
    return !paid && Str(Summary(d, id), "verdict") == "pending";
}

/// Подключить до іншої адреси завершує «очікує» (§5.4 п. 3), зокрема автоскасування; інваріант 10 у цьому стику.
/// late - підсумок першої читають, коли знімок драйвера вже зайняла операція другого термінала.
static void TestSsiSwitchTerminal(GetClassObjectPtr create, DestroyObjectPtr destroy, bool reversal, bool late) {
    const auto check = [&](bool ok, const std::string& what) {
        CHECK(ok, (std::string("L3-std-switch, ") + (reversal ? "автоскасування" : "оплата") + (late ? ", пізній підсумок: " : ": ")
                   + what).c_str());
    };
    SsiTerminalEmulator first, second;
    check(first.Start() && second.Start(), "емулятори стартували");
    first.SetStepMs(100, 1500);
    if (reversal) first.SetOutcome(SsiTerminalEmulator::Outcome::Partial);
    const auto device = SsiDevice(create, destroy, 3004, first.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;
    const std::string firstId = d.Id();
    const char* const method = reversal ? "Void" : "Purchase";
    const bool pending = PayAndLose(d, first, "first", method);
    check(pending, "обрив на першому терміналі -> pending");
    first.SetOutcome(SsiTerminalEmulator::Outcome::Approve);
    first.SetOnline(true);   // відповідь перший термінал уже має: читати її не сміють
    const std::string uid = LastParam(first, method, "transactionUid");
    const int asks = AsksAbout(first, uid);

    d.SetNumber("Port", second.Port());
    check(d.Connect() && PayAs(d, "second", 9.00) && second.Count("Purchase") == 1, "оплата на другому проходить з першого разу");
    // Підсумку першої ще не читали: інакше запис уже не pending, і драйвера ніхто не спитав би.
    check(d.StartPurchase(7.00) && WaitFor(20000, [&] { return d.Number(L"OperationState") == 3; }), "НачатьОплату на другому завершено");
    json lost;
    const auto readLost = [&] {
        lost = Summary(d, "first");
        check(Str(lost, "verdict") == "review" && !lost.value("cashierMayConfirm", true) && Str(lost, "operation") == "sale"
                  && (reversal ? lost["amount"] == 4.50 && !Str(lost, "reference").empty() : Empty(lost)),
              "підсумок першої - review, вирішує оператор: " + lost.dump());
        check(Str(lost, "description").find("ПОПЕРЕДНЬОМУ терміналі") != std::string::npos
                  && Str(lost.value("diagnostic", json::object()), "factsCode") == "TARGET_CHANGED",
              "оператора послано на попередній термінал: " + Str(lost, "description"));
    };
    if (!late) readLost();
    const bool passed = PayAs(d, "blocked", 9.00);
    const json previous = Summary(d, "blocked").value("previous", json());
    check(!passed && d.Error() == 17 && second.Count("Purchase") == 2 && Str(previous, "verdict") == "approved"
              && previous.value("amount", json()) == 7.00,
          "незабраний результат другого далі під гейтом -> 17: " + previous.dump());
    if (late) readLost();

    d.SetNumber("Port", first.Port());
    const int purchases = first.Count("Purchase");
    const bool back = d.Connect() && d.Id() == firstId && PayAs(d, "back", 9.00);
    check(back && first.Count("Purchase") == purchases + 1 && Summary(d, "first") == lost
              && AsksAbout(first, uid) == asks && AsksAbout(second, uid) == 0,
          "повернення на перший: ИДУстройства той самий, з'ясування не поновлено");
}

/// Термінал той самий: інший мерчант (§5.4 п. 4) і перевірки з іншою адресою (п. 5) «очікує» не завершують.
static void TestSsiSameTerminal(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-same: " + what).c_str()); };
    SsiTerminalEmulator emu, other;
    check(emu.Start() && other.Start(), "емулятори стартували");
    emu.SetStepMs(100, 1500);
    for (SsiTerminalEmulator* each : { &emu, &other }) each->SetMerchants({ "MERCHANT0000001", "MERCHANT0000002" });
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    if (!device->Created()) { check(false, "об'єкт створено"); return; }
    BpoDevice& d = *device;
    d.Set("MerchantId", "MERCHANT0000001");
    check(d.Connect(), "Подключить");
    const std::string id = d.Id();
    check(PayAndLose(d, emu, "first", "Purchase"), "обрив -> pending");
    for (const char* method : { "GetResultByUid", "GetLastResult" }) emu.SetError(method, "E06");   // запису ще не показує
    emu.SetOnline(true);

    d.Set("MerchantId", "MERCHANT0000002");
    check(d.Connect() && d.Id() != id, "інший мерчант -> інший ИДУстройства");
    check(!PayAs(d, "held", 9.00) && d.Error() == 17 && emu.Count("Purchase") == 1 && Str(Summary(d, "first"), "verdict") == "pending",
          "інший мерчант: гейт тримає, перша далі pending");
    d.SetNumber("Port", other.Port());
    const bool tested = d.Call(L"EquipmentTest", { "", "" }) && d.Call(L"GetTerminalSerialNumber", { "", "" });
    check(tested && other.Count("PingDevice") > 0 && other.Count("GetTerminalInfo") == 1
              && Str(Summary(d, "first"), "verdict") == "pending",
          "ТестУстройства й серійний номер з іншою адресою: перша далі pending");
    for (const char* method : { "GetResultByUid", "GetLastResult" }) emu.SetError(method, "");
    json s;
    const bool settled = WaitFor(20000, [&] { s = Summary(d, "first"); return Str(s, "verdict") != "pending"; });
    check(settled && Str(s, "verdict") == "approved" && AsksAbout(other, "first") == 0,
          "далі її з'ясовано на своєму терміналі: " + s.dump());
    check(PayAs(d, "next", 9.00) && emu.Count("Purchase") == 2 && other.Count("Purchase") == 0,
          "наступна оплата йде на підключений термінал, а не на перевірений");
}

/// EquipmentType починає нову передачу параметрів (#138): непереданий параметр дістає типове значення, а не значення
/// попереднього пристрою. Відхилений тип нічого не змінює.
static void TestParametersOfNewDevice(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-params: " + what).c_str()); };
    PrivatTerminal t;
    t.emu.OnRequest("GetTerminalInfo", [](const json&) {
        return std::string(R"({"method":"GetTerminalInfo","params":{"responseCode":"0000"},"error":false})");
    });
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    if (!device->Created()) { check(false, "об'єкт створено"); return; }
    BpoDevice& d = *device;
    const auto merchant = [&] { std::lock_guard<std::mutex> lk(t.m); return t.merchant; };

    d.Set("MerchantIndex", "2");
    check(!d.Call(L"SetParameter", { "EquipmentType", "BarcodeScanner" }), "чужий тип обладнання відхилено");
    check(d.Connect() && PayAs(d, "first") && merchant() == "2", "параметри пережили відхилений тип: мерчант 2 на дроті");
    check(d.Disconnect(), "Отключить");

    d.Set("EquipmentType", "ЭквайринговыйТерминал");
    d.Set("TransportKind", "tcp");
    d.Set("Host", "127.0.0.1");
    d.SetNumber("Port", t.emu.Port());
    check(d.Call(L"EquipmentTest", { "", "" }), "ТестУстройства після нової передачі");
    check(d.Connect() && PayAs(d, "second") && merchant() == "0",
          "другий пристрій без індексу мерчанта: на дроті типовий 0, а не 2, фактично " + merchant());
}

/// Версія контракту (§5.3.5): на БПО-фасадах без підключення й без сліду в ПолучитьОшибку; у прямого класу методу немає.
static void TestContractVersion(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const struct { const wchar_t* cls; int rev; bool has; } rows[] = {
        { L"ECRPrivatBPO3004", 3004, true }, { L"ECRPrivatBPO4000", 4000, true },
        { L"ECRSSIBPO3004", 3004, true },    { L"ECRSSIBPO4000", 4000, true },
        { L"ECRPrivatJSON", 0, false },
    };
    for (const auto& row : rows) {
        const auto check = [&](bool ok, const std::string& what) {
            CHECK(ok, ("L3-std-version " + u16to8(row.cls, static_cast<uint32_t>(wcslen(row.cls))) + ": " + what).c_str());
        };
        BpoDevice d(create, destroy, row.cls, row.rev);
        if (!d.Created()) { check(false, "об'єкт створено"); continue; }
        const bool en = d.Has(L"AcquiringContractVersion"), ru = d.Has(L"ВерсияКонтрактаЭквайринга");
        if (!row.has) { check(!en && !ru, "методу немає"); continue; }
        const auto one = [&] {
            return en && ru && d.Number(L"AcquiringContractVersion") == 1 && d.Number(L"ВерсияКонтрактаЭквайринга") == 1;
        };
        std::string was, now;
        long before = d.Error(&was);
        const bool fresh = one() && d.Error(&now) == before && now == was;
        d.Command(BpoDevice::Pay, 1.00);   // без зв'язку: лишає ненульову помилку
        before = d.Error(&was);
        const bool failed = one() && before != 0 && d.Error(&now) == before && now == was;
        check(fresh && failed, "1 за обома іменами без Подключить, ПолучитьОшибку не змінено");
    }
}

static void TestStandard(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    std::vector<std::thread> all;
    for (const int rev : { 3004, 4000 }) {
        all.emplace_back([=] { TestAmountTypes(create, destroy, rev); });
        all.emplace_back([=] { TestPrivatSummary(create, destroy, rev); });
        all.emplace_back([=] { TestSsiSummary(create, destroy, rev); });
    }
    all.emplace_back([=] { TestPrivatLostPayment(create, destroy); });
    all.emplace_back([=] { TestPrivatRepeatAtGate(create, destroy); });
    all.emplace_back([=] { TestPrivatStrayFrameLog(create, destroy); });
    all.emplace_back([=] { TestPrivatOneEntry(create, destroy); });
    all.emplace_back([=] { TestPrivatOtherAmount(create, destroy); });
    all.emplace_back([=] { TestSsiOtherAmount(create, destroy); });
    for (const bool direct : { true, false }) all.emplace_back([=] { TestPrivatJsonAmount(create, destroy, direct); });
    all.emplace_back([=] { TestSsiJsonAmount(create, destroy); });
    all.emplace_back([=] { TestSsiHeldByApproved(create, destroy); });
    using Outcome = SsiTerminalEmulator::Outcome;
    for (const Outcome reversal : { Outcome::Approve, Outcome::Decline, Outcome::WrongRrn })
        all.emplace_back([=] { TestSsiReversalUnknown(create, destroy, reversal); });
    all.emplace_back([=] { TestSsiReversalWrongRrn(create, destroy); });
    all.emplace_back([=] { TestPrivatReference(create, destroy); });
    all.emplace_back([=] { TestSsiReference(create, destroy); });
    all.emplace_back([=] { TestSsiDeviceIdentity(create, destroy); });
    for (const bool reversal : { false, true })
        for (const bool late : { false, true }) all.emplace_back([=] { TestSsiSwitchTerminal(create, destroy, reversal, late); });
    all.emplace_back([=] { TestSsiSameTerminal(create, destroy); });
    all.emplace_back([=] { TestContractVersion(create, destroy); });
    all.emplace_back([=] { TestParametersOfNewDevice(create, destroy); });
    for (auto& thread : all) thread.join();
}
