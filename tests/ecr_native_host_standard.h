#pragma once
// Стандарт стику «1С - компонента» через головну DLL: пам'ять операцій, повтор ідентифікатора, ИтогОперацииJSON
// (docs/specs/2026-12-23-acquiring-standard-design.md §5.2). Частина ecr_native_host.cpp, після ecr_native_host_ssi.h.
// Кожен сценарій має власні емулятор і об'єкт, тож ідуть паралельно; лише вони - ключ запуску --standard.
#include <ctime>
#include <thread>

/// Термінал ПриватБанку, чиї відповіді сценарій міняє на ходу.
struct PrivatTerminal {
    std::atomic<int>  purchases{ 0 };
    std::atomic<int>  withdrawals{ 0 };
    std::atomic<int>  status{ 0 };              ///< не 0 - термінал зайнятий, з'ясування долі триває
    std::atomic<bool> dropPurchase{ false };    ///< наступну оплату прийняти й обірвати зв'язок
    std::mutex        m;
    std::string       purchase = Answer("0000", "100.50", "555000111", "77");
    std::string       refund = Answer("0000", "100.50", "555000222", "78", "Refund");
    std::string       withdrawal = kWithdrawn;
    std::string       cancelledInvoice;         ///< номер чека останнього Withdrawal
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
        emu.OnRequest("Purchase", [this](const json&) -> std::string {
            ++purchases;
            if (dropPurchase.exchange(false)) { emu.DropConnection(); return ""; }
            std::lock_guard<std::mutex> lk(m);
            return purchase;
        });
        emu.OnRequest("Refund", [this](const json&) {
            std::lock_guard<std::mutex> lk(m);
            return refund;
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

    static constexpr const char* kWithdrawn =
        R"({"method":"Withdrawal","params":{"responseCode":"0000","invoiceNumber":"91"},"error":false})";
    static std::string Answer(const char* code, const char* amount, const char* rrn, const char* invoice,
                              const char* method = "Purchase") {
        return json{ { "method", method }, { "error", false },
                     { "params", { { "responseCode", code }, { "amount", amount }, { "rrn", rrn }, { "invoiceNumber", invoice },
                                   { "approvalCode", "A12345" }, { "pan", "444455**1234" }, { "receiptText", "СЛІП" } } } }.dump();
    }
    void SetPurchase(const std::string& answer) { std::lock_guard<std::mutex> lk(m); purchase = answer; }
    /// Останній чек термінала: оплата 100.50, щойно.
    void SetReceipt(const char* rrn, const char* invoice) {
        const std::time_t now = std::time(nullptr);
        std::tm t{};
        localtime_s(&t, &now);
        char date[16], time[16];
        std::strftime(date, sizeof(date), "%d/%m/%Y", &t);
        std::strftime(time, sizeof(time), "%H:%M:%S", &t);
        std::lock_guard<std::mutex> lk(m);
        receipt = json{ { "method", "GetReceiptInfo" }, { "error", false },
                        { "params", { { "responseCode", "0000" }, { "amount", "100.50" }, { "txnType", "1" }, { "rrn", rrn },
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

/// Сценарії 2, 3, 4: дві однакові оплати й обрив; обрив із чеком, що збігся; повтор після review.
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
              && Str(s, "rrn") == "555000333" && Str(s, "invoiceNumber") == "79" && Str(s, "operation") == "sale",
          "чек з усіма збігами -> review, вирішує касир, поля заповнено: " + s.dump());

    check(!PayAs(d, "lost") && d.Error() == 17 && t.purchases == 3, "повтор після review -> 17, на дріт не йде");
    s = Summary(d, "lost");
    check(Str(s, "status") == "error" && Str(s, "description").find(kRepeatText) != std::string::npos && !s.contains("verdict"),
          "підсумок повтореного ідентифікатора -> error: " + s.dump());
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
    check(!PayAs(d, "odd") && d.Error(&text) == 23
              && text == "Оплату схвалено, але суму термінала не розпізнано («5000»). Звірте чек 80, НЕ повторюйте оплату карткою",
          "схвалено, але сума не розібрана -> Ложь, 23: " + text);
    json s = Summary(d, "odd");
    check(Str(s, "verdict") == "review" && !s.value("cashierMayConfirm", true) && s["amount"].is_null()
              && Str(s, "rrn") == "555000444" && t.withdrawals == 0,
          "її підсумок - review, вирішує оператор: " + s.dump());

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
    } rows[] = {
        { "менша сума", BpoDevice::Pay, "0000", "60.00", PrivatTerminal::kWithdrawn, 22, "rejected", "sale", "на 60.00 замість 100.50", "OK" },
        { "більша сума", BpoDevice::Pay, "0000", "200.00", PrivatTerminal::kWithdrawn, 22, "rejected", "sale", "на 200.00 замість 100.50", "OK" },
        { "0010, суму не розібрано", BpoDevice::Pay, "0010", "3000", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          "на нерозпізнану суму («3000») замість 100.50", "OK" },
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
            (sale ? t.purchase : t.refund) = PrivatTerminal::Answer(row.code, row.amount, "555000888", "94", sale ? "Purchase" : "Refund");
            t.withdrawal = row.withdrawal;
            t.cancelledInvoice.clear();
        }
        const int before = t.withdrawals;
        BpoDevice::Slots slots;
        if (!sale) slots.rrn = "555000111";
        d.SetRequestId(id);
        const bool ok = d.Command(row.kind, 100.50, slots);
        std::string text, machine;
        const long number = d.Error(&text);
        d.Call(L"ПоследняяОшибкаJSON", {}, nullptr, &machine);
        const json error = json::parse(machine, nullptr, false);
        const json s = Summary(d, id);
        check(ok == (row.number == 0) && number == row.number && Str(s, "verdict") == row.verdict
                  && Str(s, "operation") == row.operation && !s.value("cashierMayConfirm", true)
                  && (row.number == 22 ? Empty(s) : s["amount"] == std::stod(row.amount) && Str(s, "rrn") == "555000888"),
              std::string(row.what) + " -> " + std::to_string(row.number) + ": " + s.dump());
        check(t.withdrawals == before + (sale ? 1 : 0) && t.cancelledInvoice == (sale ? "94" : ""),
              std::string(row.what) + ": Withdrawal " + (sale ? "рівно один, за чеком оплати" : "немає"));
        if (row.number != 0)
            check(text.find(row.text) != std::string::npos && text.find("лише") == std::string::npos
                      && Str(error, "approvedAmount") == row.amount && Str(error, "requestedAmount") == "100.50"
                      && Str(error, "deviceCode") == row.code
                      && Str(s["diagnostic"], "cancelCode") == (row.cancelCode ? row.cancelCode : "<немає>"),
                  std::string(row.what) + ": обидві суми в тексті й машинних полях: " + text);
    }
}

/// Сценарії 6, 7, 8 однакові для обох банків і ревізій.
static void TestSummaryCommon(BpoDevice& d, int rev, const std::string& tag) {
    using D = BpoDevice;
    const auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };

    struct Refusal { const char* what; const char* operation; std::function<bool()> command; };
    std::vector<Refusal> refusals = {
        { "чужий ИДУстройства", "sale", [&] { D::Slots s; return d.Command(D::Pay, 100.50, s, "НЕ-ТОЙ"); } },
        { "суперечливі реквізити", "refund", [&] {
            d.Call(L"SetOriginalRef", { R"({"rrn":"X"})" });
            D::Slots s; s.rrn = "R1";
            return d.Command(D::Refund, 100.50, s);
        } },
        { "скасування без реквізитів", "void", [&] { return d.Command(D::Void, 100.50); } },
    };
    if (rev == 4000) {
        refusals.push_back({ "часткове скасування", "void", [&] {
            D::Slots s; s.rrn = "R1"; s.invoice = "000001";
            return d.Command(D::Void, 100.50, s, {}, 200.00);
        } });
        refusals.push_back({ "видача готівки", "sale", [&] {
            return d.Call(L"PayByPaymentCardWithCashWithdrawal", { d.Id(), "", "", "", "", "", "", "", "", "" });
        } });
    }
    for (std::size_t i = 0; i < refusals.size(); ++i) {
        const std::string id = "refused-" + std::to_string(i);
        d.SetRequestId(id);
        const bool ok = refusals[i].command();
        const json s = Summary(d, id);
        check(!ok && Str(s, "status") == "found" && Str(s, "verdict") == "rejected" && Empty(s)
                  && Str(s, "operation") == refusals[i].operation && !Str(s, "description").empty(),
              std::string("відмова до драйвера, ") + refusals[i].what + " -> rejected: " + s.dump());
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
    // Термінал назвав суму в копійках: 1С дістає її з вердикту.
    t.SetPurchase(PrivatTerminal::Answer("0000", "10050", "555000110", "76"));
    BpoDevice::Slots slots;
    CHECK(device->Command(BpoDevice::Pay, 100.50, slots) && slots.amount == 100.50,
          (tag + "\"10050\" -> СуммаОперации 100.50").c_str());
    t.SetPurchase(PrivatTerminal::Answer("0000", "100.50", "555000111", "77"));
    TestSummaryCommon(*device, rev, tag);
}

static void TestSsiSummary(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev) {
    const std::string tag = "L3-std-ssi" + std::to_string(rev) + ": ";
    SsiTerminalEmulator emu;
    CHECK(emu.Start(), (tag + "емулятор стартував").c_str());
    const auto device = SsiDevice(create, destroy, rev, emu.Port());
    CHECK(device->Created() && device->Connect(), (tag + "Подключить").c_str());
    if (device->Created()) TestSummaryCommon(*device, rev, tag);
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

static void TestStandard(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    std::vector<std::thread> all;
    for (const int rev : { 3004, 4000 }) {
        all.emplace_back([=] { TestPrivatSummary(create, destroy, rev); });
        all.emplace_back([=] { TestSsiSummary(create, destroy, rev); });
    }
    all.emplace_back([=] { TestPrivatLostPayment(create, destroy); });
    all.emplace_back([=] { TestPrivatRepeatAtGate(create, destroy); });
    all.emplace_back([=] { TestPrivatOneEntry(create, destroy); });
    all.emplace_back([=] { TestPrivatOtherAmount(create, destroy); });
    all.emplace_back([=] { TestSsiHeldByApproved(create, destroy); });
    using Outcome = SsiTerminalEmulator::Outcome;
    for (const Outcome reversal : { Outcome::Approve, Outcome::Decline, Outcome::WrongRrn })
        all.emplace_back([=] { TestSsiReversalUnknown(create, destroy, reversal); });
    all.emplace_back([=] { TestSsiReversalWrongRrn(create, destroy); });
    for (auto& thread : all) thread.join();
}
