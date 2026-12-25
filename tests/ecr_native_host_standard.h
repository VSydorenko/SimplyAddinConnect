#pragma once
// Стандарт стику «1С - компонента» через головну DLL: пам'ять операцій, повтор ідентифікатора, ИтогОперацииJSON
// (docs/specs/2026-12-23-acquiring-standard-design.md §5.2). Частина ecr_native_host.cpp, після ecr_native_host_ssi.h.
// Кожен сценарій має власні емулятор і об'єкт, тож ідуть паралельно; ключ запуску --standard лишає тільки їх і
// сценарії з журналом (він один на процес), які main кличе перед ними.
#include <ctime>
#include <map>
#include <thread>

/// Термінал ПриватБанку, чиї відповіді сценарій міняє на ходу.
struct PrivatTerminal {
    std::atomic<int>  purchases{ 0 };
    std::atomic<int>  withdrawals{ 0 };
    std::atomic<int>  refunds{ 0 };
    std::atomic<int>  receipts{ 0 };            ///< скільки разів спитали останній чек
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
    std::string       receiptAfterPurchase;     ///< не порожньо - останній чек, щойно оплату проведено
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
            if (!receiptAfterPurchase.empty()) receipt = receiptAfterPurchase;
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
            ++receipts;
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
                                   { "approvalCode", "A12345" }, { "pan", "444455**1234" }, { "receipt", "СЛІП" },
                                   { "terminalId", "TSTSALE2" } } } }.dump();
    }
    void SetPurchase(const std::string& answer) { std::lock_guard<std::mutex> lk(m); purchase = answer; }
    /// Останній чек термінала: 100.50, щойно; типово оплата.
    static std::string Receipt(const char* rrn, const char* invoice, const char* type = "1") {
        const std::time_t now = std::time(nullptr);
        std::tm t{};
        localtime_s(&t, &now);
        char date[16], time[16];
        std::strftime(date, sizeof(date), "%d/%m/%Y", &t);
        std::strftime(time, sizeof(time), "%H:%M:%S", &t);
        return json{ { "method", "GetReceiptInfo" }, { "error", false },
                     { "params", { { "responseCode", "0000" }, { "amount", "100.50" }, { "txnType", type }, { "rrn", rrn },
                                   { "invoiceNumber", invoice }, { "date", date }, { "time", time } } } }.dump();
    }
    void SetReceipt(const char* rrn, const char* invoice, const char* type = "1") { AnswerReceipt(Receipt(rrn, invoice, type)); }
    void AnswerReceipt(const std::string& answer) { std::lock_guard<std::mutex> lk(m); receipt = answer; }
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

static bool PayAs(BpoDevice& d, const std::string& requestId, double amount = 100.50) {
    d.SetRequestId(requestId);
    return d.Command(BpoDevice::Pay, amount);
}
static bool Empty(const json& s) {
    return s.contains("amount") && s["amount"].is_null() && Str(s, "rrn").empty() && Str(s, "invoiceNumber").empty()
        && Str(s, "approvalCode").empty() && Str(s, "receiptText").empty() && Str(s, "reference").empty();
}

static void SetReference(BpoDevice& d, const std::string& reference) {
    d.Call(L"УстановитьРеквизитыИсходнойОперации", { json{ { "reference", reference } }.dump() });
}
/// Те саме посилання з іншою сумою (копійки) і правильною контрольною сумою. CRC-32 свій: кодека головної DLL тест не лінкує.
static std::string WithAmount(const std::string& reference, const std::string& kopecks) {
    const std::string body = reference.substr(0, reference.rfind(".s=")) + ".s=" + kopecks;
    unsigned crc = 0xFFFFFFFFu;
    for (const char c : body) {
        crc ^= static_cast<unsigned char>(c);
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    char tail[10];
    std::snprintf(tail, sizeof(tail), ".%08X", ~crc);
    return body + tail;
}

/// Сценарії 2, 3, 4: дві однакові оплати й обрив; обрив із чеком, що збігся; повтор ідентифікатора після review. І обрив повернення.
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
    check(Str(s, "verdict") == "review" && Empty(s)
              && Str(s, "description").find("це чек попередньої оплати") != std::string::npos,
          "чек першої другій не зараховано: review, поля порожні: " + s.dump());

    t.SetReceipt("555000333", "79");
    t.dropPurchase = true;
    check(!PayAs(d, "lost") && d.Error() == 17, "оплата обірвалась -> 17");
    check(WaitFor(20000, [&] { s = Summary(d, "lost"); return Str(s, "verdict") != "pending"; }), "її долю з'ясовано");
    check(Str(s, "verdict") == "review" && s.value("amount", json()) == 100.50
              && Str(s, "rrn") == "555000333" && Str(s, "invoiceNumber") == "79" && Str(s, "operation") == "sale"
              && !Str(s, "reference").empty(),
          "чек з усіма збігами -> review, поля й reference заповнено: " + s.dump());

    const bool again = PayAs(d, "lost");
    s = Summary(d, "lost");
    check(again && t.purchases == 4 && Str(s, "verdict") == "approved" && Str(s, "rrn") == "555000111",
          "повтор ідентифікатора після review іде на дріт, підсумок - про нову оплату: " + s.dump());

    check(PayAs(d, "sold"), "оплата, яку повернуть, проходить");
    t.SetReceipt("555000111", "1234567890", PrivatTerminal::kRefundType);   // RRN той самий, що в оплати 77
    t.dropRefund = true;
    BpoDevice::Slots original;
    original.rrn = "555000111";
    d.SetRequestId("lost-back");
    check(!d.Command(BpoDevice::Refund, 100.50, original) && d.Error() == 17 && t.refunds == 1, "її повернення обірвалось -> 17");
    check(WaitFor(20000, [&] { s = Summary(d, "lost-back"); return Str(s, "verdict") != "pending"; }), "долю повернення з'ясовано");
    check(Str(s, "verdict") == "review" && s.value("amount", json()) == 100.50
              && Str(s, "rrn") == "555000111" && Str(s, "invoiceNumber") == "1234567890" && Str(s, "operation") == "refund",
          "чек повернення з RRN оплати - свій: review, поля заповнено: " + s.dump());

    // Оплату 80 повернуто (чек 78, RRN той самий), нова до термінала не дійшла: чек 80 - не її.
    t.SetPurchase(PrivatTerminal::Answer("0000", "100.50", "555000112", "80"));
    original.rrn = "555000112";
    check(PayAs(d, "resold") && d.Command(BpoDevice::Refund, 100.50, original), "оплата 80 і її повернення проходять");
    t.SetReceipt("555000112", "80");
    t.dropPurchase = true;
    check(!PayAs(d, "after-back") && d.Error() == 17, "оплата після повернення обірвалась -> 17");
    check(WaitFor(20000, [&] { s = Summary(d, "after-back"); return Str(s, "verdict") != "pending"; }), "її долю з'ясовано");
    check(Str(s, "verdict") == "review" && Empty(s)
              && Str(s, "description").find("не схожий на цю операцію: це чек попередньої оплати") != std::string::npos,
          "чек поверненої оплати новій не зараховано: " + s.dump());
}

/// Нова команда й операція з невідомою долею: зайнятий термінал команді відмовляє, а долі попередньої не змінює; вільний
/// проводить її в тому самому виклику. Про попередню дізнаються й після Отключить, і після інших команд.
static void TestPrivatPrevious(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-previous: " + what).c_str()); };
    PrivatTerminal t;
    t.status = 10;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;
    const auto verdict = [&](const std::string& id) { return Str(Summary(d, id), "verdict"); };

    t.SetReceipt("555000333", "79");
    t.dropPurchase = true;
    check(!PayAs(d, "held") && d.Error() == 17 && verdict("held") == "pending", "оплата обірвалась -> 17, pending");
    const bool paid = PayAs(d, "next");
    const long number = d.Error();
    json s = Summary(d, "next");
    check(!paid && number == 2 && t.purchases == 1 && Str(s, "verdict") == "rejected" && Empty(s) && verdict("held") == "pending",
          "І2: термінал зайнятий -> нова оплата 2, rejected, на дроті нічого; попередня pending: " + s.dump());
    const bool again = PayAs(d, "held");
    check(!again && d.Error() == 2 && t.purchases == 1 && verdict("held") == "pending",
          "І9: повтор ідентифікатора, термінал зайнятий -> 2, підсумок першої досі pending");

    // Р-138-2: відомих доль забагато - забуто найстаршу з них, а не ту, що з'ясовується.
    BpoDevice::Slots none;
    for (int i = 0; i < 20; ++i) {
        d.SetRequestId("refused-" + std::to_string(i));
        d.Command(BpoDevice::Pay, 100.50, none, "НЕ-ТОЙ");
    }
    check(Str(Summary(d, "next"), "status") == "unknown_request" && Str(Summary(d, "refused-0"), "status") == "unknown_request"
              && verdict("refused-1") == "rejected" && verdict("held") == "pending",
          "після 20 нових команд забуто найстарші з відомою долею, pending лишилась");

    check(d.Disconnect() && verdict("held") == "pending" && d.Connect() && verdict("held") == "pending",
          "І6: Отключить і Подключить, термінал зайнятий -> pending");
    t.AnswerReceipt(R"({"method":"ServiceMessage","params":{"msgType":"deviceBusy"},"error":false})");
    const int asked = t.receipts;
    t.status = 0;
    check(WaitFor(20000, [&] { return t.receipts > asked; }) && verdict("held") == "pending", "І6: deviceBusy на запит чека -> pending");
    t.SetReceipt("555000333", "79");
    check(WaitFor(20000, [&] { s = Summary(d, "held"); return Str(s, "verdict") != "pending"; }) && Str(s, "verdict") == "review"
              && s.value("amount", json()) == 100.50 && Str(s, "rrn") == "555000333",
          "І2: термінал звільнився -> попередню з'ясовано за її чеком: " + s.dump());

    // Чека термінал не дає, доки не проведе нову оплату: суми рівні, час близький, і чек її легко прийняти за чек попередньої.
    t.AnswerReceipt(R"({"method":"ServiceMessage","params":{"msgType":"methodNotImplemented"},"error":true,"errorDescription":"Not implemented"})");
    { std::lock_guard<std::mutex> lk(t.m); t.receiptAfterPurchase = PrivatTerminal::Receipt("555000900", "95"); }
    t.SetPurchase(PrivatTerminal::Answer("0000", "100.50", "555000900", "95"));
    t.dropPurchase = true;
    check(!PayAs(d, "lost") && d.Error() == 17 && verdict("lost") == "pending", "оплата обірвалась, чека немає -> pending");
    check(PayAs(d, "after") && t.purchases == 3, "І3: доля попередньої невідома, наступна оплата проходить у тому самому виклику");
    s = Summary(d, "lost");
    check(Str(s, "verdict") == "review" && Empty(s) && Str(s["diagnostic"], "factsCode") == "SUPERSEDED",
          "І5: чек нової оплати попередній не приписано: " + s.dump());
    check(PayAs(d, "later") && Summary(d, "lost") == s, "вердикт, що не pending, остаточний: повторне читання дає те саме");
}

/// Істина лише з approved (інваріант 2); повтор ідентифікатора після 22; непрочитана доля обірваної оплати наступної не
/// зупиняє (І3).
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
    check(!PayAs(d, "part") && d.Error() == 22 && t.purchases == before + 1, "повтор ідентифікатора після 22 іде на дріт");

    t.SetPurchase(PrivatTerminal::Answer("0000", "100.50", "555000666", "92"));
    check(PayAs(d, "sync"), "оплата проходить");
    t.SetReceipt("555000670", "94");
    t.dropPurchase = true;
    const int receipts = t.receipts;
    check(!PayAs(d, "lost") && d.Error() == 17 && WaitFor(20000, [&] { return t.receipts == receipts + 1; }),
          "оплата обірвалась -> 17, фонове з'ясування дістало чек");
    const int wire = t.purchases;
    check(PayAs(d, "after") && t.purchases == wire + 1 && t.receipts == receipts + 1,
          "І3: доля з'ясована й непрочитана - наступна оплата проходить, чек питали раз");
    s = Summary(d, "lost");
    check(Str(s, "verdict") == "review" && s.value("amount", json()) == 100.50 && Str(s, "rrn") == "555000670"
              && Str(Summary(d, "sync"), "verdict") == "approved",
          "підсумок обірваної після наступної - за її чеком; пам'ять тримає й давніші: " + s.dump());
}

/// Кадр без запиту може бути пізньою відповіддю на оплату, а нерозібраний - нести будь-що: у журналі є rx кожного, а даних
/// картки немає ні в рядках, ні в розібраних значеннях. Дані вигадані. Журнал один на процес, тож кличе main, сам.
static void TestPrivatStrayFrameLog(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-stray: " + what).c_str()); };
    PrivatTerminal t;
    const std::string late = R"({"method":"Refund","params":{"cardHolderName":"STRAY HOLDER","pan":"4111111111111111",)"
                             R"("track2":"4111111111111111=29121010000012300000","cardExpiryDate":"29/12"}})";
    const std::string cut = late.substr(0, late.size() - 1);
    t.SetPurchase(late + '\0' + cut + '\0' + PrivatTerminal::Answer("0000", "100.50", "555000111", "77"));
    check(t.emu.Start(), "емулятор стартував");
    const char* const temp = std::getenv("TEMP");
    const std::string path = std::string(temp ? temp : ".") + "\\ecr_native_host_stray_" + std::to_string(GetCurrentProcessId()) + ".log";
    std::remove(path.c_str());
    {
        const auto device = PrivatDevice(create, destroy, 3004, t.emu.Port());
        if (!device->Created()) { check(false, "об'єкт створено"); return; }
        device->Set("LogLevel", "Info");
        device->Set("LogPath", path);
        check(device->Connect() && PayAs(*device, "stray") && device->Disconnect(), "оплата проходить повз чужі кадри");
        // Отключить дописало чергу обміну: файл читаємо, доки об'єкт живий.
        const auto values = [](const json& node, const auto& self) -> std::string {   // рядки після розбору JSON
            if (node.is_string()) return node.get<std::string>() + "\n";
            std::string all;
            if (node.is_structured()) for (const auto& item : node) all += self(item, self);
            return all;
        };
        bool lateSeen = false, cutSeen = false;
        std::string text;
        std::ifstream file(path, std::ios::binary);
        for (std::string line; std::getline(file, line);) {
            const json event = json::parse(line, nullptr, false);
            text += line + "\n" + values(event, values);
            if (!event.is_object() || event.value("ev", "") != "rx" || event.value("state", "") != "frame") continue;
            const json& body = event["json"];
            lateSeen = lateSeen || (event["len"] == late.size() && Str(body, "method") == "Refund");
            cutSeen = cutSeen || (event["len"] == cut.size() && body == json{ { "~", "str" }, { "len", cut.size() } });
        }
        check(lateSeen && cutSeen, "у журналі є rx кадру без запиту й rx нерозібраного");
        std::string leaked;
        for (const char* secret : { "STRAY HOLDER", "4111111111111111", "29121010000012300000", "29/12" })
            if (text.find(secret) != std::string::npos) leaked += std::string(leaked.empty() ? "" : ", ") + secret;
        check(leaked.empty(), "даних картки в журналі немає" + (leaked.empty() ? std::string{} : ": " + leaked));
    }
    std::remove(path.c_str());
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

    auto bare = PrivatDevice(create, destroy, 3004, privat.emu.Port());   // LogPath не передано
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

/// Журнал оплати (#128, #129): реквізити й вердикт видно, картки, доріжки, імені, чека й посилання немає ні у файлі, ні в
/// тексті помилки для 1С. Сценарій іде сам: журнал один на процес.
static void TestJournalPayments(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-journal-pay: " + what).c_str()); };
    PrivatTerminal privat;
    SsiTerminalEmulator ssi;
    ssi.SetStepMs(20, 20);
    check(privat.emu.Start() && ssi.Start(), "емулятори стартували");
    json paid = json::parse(PrivatTerminal::Answer("0000", "100.50", "555000111", "77"));
    paid["params"].update({ { "pan", "411111******1111" }, { "cardHolderName", "JOURNAL HOLDER" }, { "cardExpiryDate", "2812" },
                            { "track2", "4111111111111111=2812101" }, { "receipt", "<div>JOURNAL SLIP</div><div>JOURNAL SHOP<br/>СУМА 100.50</div>" } });
    privat.SetPurchase(paid.dump());
    const char* const temp = std::getenv("TEMP");
    const std::string path = std::string(temp ? temp : ".") + "\\ecr_native_host_pay_" + std::to_string(GetCurrentProcessId()) + ".jsonl";
    std::remove(path.c_str());

    const std::vector<std::string> secrets{ "4000001234560001", "4111111111111111", "4111 1111", "2812101", "JOURNAL HOLDER", "JOURNAL SLIP", "JOURNAL SHOP",
                                            "СУМА 100.50", "ТЕСТОВИЙ МЕРЧАНТ", "SA1." };
    struct Bank { const char* name; std::unique_ptr<BpoDevice> device; double amount; const char* slip; };   // slip - рядки чека, які дістає 1С
    Bank banks[] = { { "privat", PrivatDevice(create, destroy, 3004, privat.emu.Port()), 100.50, "JOURNAL SLIP\nJOURNAL SHOP\nСУМА 100.50" },
                     { "ssi", SsiDevice(create, destroy, 4000, ssi.Port()), 1.00, "ТЕСТОВИЙ МЕРЧАНТ" } };
    for (Bank& bank : banks) {
        if (!bank.device->Created()) { check(false, "об'єкт створено"); return; }
        bank.device->Set("LogLevel", "Trace");
        bank.device->Set("LogPath", path);
        const std::string id = std::string("pay-") + bank.name;
        BpoDevice::Slots slots;
        bank.device->SetRequestId(id);
        check(bank.device->Connect(), std::string(bank.name) + ": Подключить");
        bank.device->SetRequestId(id);
        check(bank.device->Command(BpoDevice::Pay, bank.amount, slots) && slots.slip.find(bank.slip) != std::string::npos,
              std::string(bank.name) + ": оплату проведено, чек - звичайні рядки: " + slots.slip);
        const json summary = Summary(*bank.device, id);
        check(Str(summary, "reference").rfind("SA1.", 0) == 0 && Str(summary, "receiptText") == slots.slip,
              std::string(bank.name) + ": 1С дістає посилання й чек цілими");
    }
    // Слова термінала з карткою: 1С дістає запасний текст із кодом.
    privat.SetPurchase(json{ { "method", "Purchase" }, { "error", true }, { "errorDescription", "Картка 4111 1111 1111 1111 заблокована" },
                             { "params", { { "responseCode", "0005" } } } }.dump());
    check(!PayAs(*banks[0].device, "declined"), "відмова банку");
    std::string text;
    const long code = banks[0].device->Error(&text);
    check(code == 19 && text == "Банк відхилив операцію (код 0005)"
              && Str(Summary(*banks[0].device, "declined"), "description") == text,
          "текст відмови для 1С без номера картки: " + text);
    // Відмова й обрив другим боком: у журналі від них лишаються rx відмови, rx closed і close.
    ssi.RejectNext("Purchase", "E09");
    check(!PayAs(*banks[1].device, "refused"), "відмова SSI");
    privat.SetReceipt("555000333", "79");
    privat.dropPurchase = true;
    ssi.DropAfter("Purchase", true);
    for (Bank& bank : banks) {
        const bool proved = PayAs(*bank.device, std::string("lost-") + bank.name);
        check(proved == (&bank == &banks[1]), std::string(bank.name) + ": обрив під час оплати, долю в тому ж виклику доводить лише SSI");
        check(bank.device->Disconnect(), std::string(bank.name) + ": Отключить після обриву");
    }
    for (Bank& bank : banks) bank.device.reset();     // останній фасад закриває файл

    std::ifstream file(path, std::ios::binary);
    std::string all;
    std::map<std::string, json> summaries;            // requestId -> результат ИтогОперацииJSON у журналі
    int payments = 0;
    std::map<int, unsigned> objects;                  // порт термінала -> obj
    std::map<unsigned, std::map<std::string, int>> exchange;
    for (std::string line; std::getline(file, line);) {
        all += line + '\n';
        const json j = json::parse(line, nullptr, false);
        if (j.is_object()) {
            const std::string ev = Str(j, "ev");
            auto& seen = exchange[j.value("obj", 0u)];
            const json body = j.contains("json") && j["json"].is_object() ? j["json"] : json::object();
            const json params = body.contains("params") && body["params"].is_object() ? body["params"] : json::object();
            if (ev == "connect" && j["error"].is_null() && Str(j, "addr") == "127.0.0.1") {
                objects[j.value("port", 0)] = j.value("obj", 0u);
                ++seen["connect"];
            }
            if (ev == "tx" && Str(body, "method") == "Purchase"
                && (Str(params, "amount") == "100.50" || (Str(params, "transAmount") == "100" && Str(params, "transactionUid") == "pay-ssi")))
                ++seen["tx"];
            if (ev == "rx" && Str(j, "state") == "frame" && Str(body, "method") == "Purchase") {
                ++seen["rx"];
                if (body.value("error", false)) ++seen["refused"];
            }
            if (ev == "rx" && Str(j, "state") == "closed") ++seen["closed"];
            if (ev == "close") ++seen["close-" + Str(j, "by")];
        }
        if (!j.is_object() || j.value("ev", "") != "ret") continue;
        if (j.value("m", "") == "PayByPaymentCard" && j.value("ok", false) && j.contains("out") && j["out"].contains("RRN")
            && j["out"]["RRN"].is_string() && j["out"].contains("SlipText") && j["out"]["SlipText"].is_object()) ++payments;
        if (j.value("m", "") == "OperationSummaryJSON" && j.contains("result") && j["result"].contains("json"))
            summaries[j["result"]["json"].value("requestId", "")] = j["result"]["json"];
    }
    file.close();
    check(payments == 3, "ret обох оплат і доведеної після обриву: RRN видно, чек - позначка");
    for (const auto& [name, port] : { std::pair<const char*, int>{ "privat", privat.emu.Port() }, { "ssi", ssi.Port() } }) {
        const auto& seen = exchange[objects[port]];
        std::string missing;
        for (const char* what : { "connect", "tx", "rx", "refused", "closed", "close-peer", "close-component" })
            if (!seen.count(what)) missing += std::string(" ") + what;
        check(missing.empty(), std::string(name) + ": обмін оплати, відмови й обриву в журналі; немає:" + missing);
    }
    for (const Bank& bank : banks) {
        const json& s = summaries[std::string("pay-") + bank.name];
        check(s.is_object() && Str(s, "verdict") == "approved" && s.value("amount", 0.0) == bank.amount
                  && s.value("requestedAmount", 0.0) == bank.amount && Str(s, "description").rfind("Оплату схвалено", 0) == 0
                  && s["reference"].is_object() && s["receiptText"].is_object(),
              std::string(bank.name) + ": підсумок у журналі: " + s.dump());
    }
    check(summaries.count("declined") && summaries["declined"]["amount"].is_null(), "суми немає - у журналі null, а не нуль");
    for (const std::string& secret : secrets)
        check(all.find(secret) == std::string::npos, "у файлі немає: " + secret);
    if (g_failed) std::printf("  журнал: %s\n", path.c_str());
    else std::remove(path.c_str());
}

/// Сума не числом - 12 до дроту, а не нуль на термінал; СуммаОригинальнойОперации рядком не обходить відмови (§5.2.4).
static void TestAmountType(BpoDevice& d, const std::string& tag, int rev, const std::string& rrn, const std::function<int()>& commands) {
    using D = BpoDevice;
    int n = 0;
    const auto refused = [&](const std::string& what, const std::function<bool()>& command) {
        const std::string id = "amount-type-" + std::to_string(++n);
        const int before = commands();
        d.Call(L"УстановитьРеквизитыИсходнойОперации", { R"({"rrn":"STALE"})" });
        d.SetRequestId(id);
        const bool ok = command();
        const long number = d.Error();
        CHECK(!ok && number == 12 && commands() == before, (tag + what + " -> 12, на дроті нічого: " + std::to_string(number)).c_str());
        const json s = Summary(d, id);
        CHECK(Str(s, "verdict") == "rejected" && s["requestedAmount"].is_null(), (tag + what + ": підсумок " + s.dump()).c_str());
    };
    const std::pair<D::As, const char*> types[] = {
        { D::As::Text, "рядок" }, { D::As::Bool, "Булево" }, { D::As::Date, "Дата" }, { D::As::Empty, "порожній" } };
    for (const auto& [as, name] : types) {
        for (const auto kind : { D::Pay, D::Refund, D::Void })
            refused(std::string(name) + ", команда " + std::to_string(kind), [&, as = as] {
                D::Slots s; s.amountAs = as;
                return d.Command(kind, 100.50, s);
            });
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
        const bool sold = PayAs(*ssi, "zero-" + type, 5.00);
        SetReference(*ssi, Str(Summary(*ssi, "zero-" + type), "reference"));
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
    // Повні тексти ПолучитьОшибку: заміна однієї із сум чи номера чека валить рядок.
    const std::string charged = "Банк провів оплату на ";
    const std::string reversed = ", операцію скасовано (чек 94)";
    const std::string kept = ", скасувати не вдалося (чек 94, код 0005)";
    const std::string unnamed = ", скасувати не вдалося (номера чека немає, код BAD_INPUT)";
    const std::string full = " (банк повідомив про часткове схвалення, хоч назвав повну суму)";
    const std::string backed = " (чек 94), зворотної операції не проведено";
    const struct {
        const char* what; BpoDevice::Kind kind; const char* code; const char* amount; const char* withdrawal;
        long number; const char* verdict; const char* operation; std::string text; const char* cancelCode;
        bool nullAmount = false;        // amount підсумку - null
        const char* invoice = "94";
        bool asNumber = false;          // сума - числом JSON
    } rows[] = {
        { "менша сума", BpoDevice::Pay, "0000", "60.00", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "60.00 замість 100.50" + reversed, "OK" },
        { "більша сума", BpoDevice::Pay, "0000", "200.00", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "200.00 замість 100.50" + reversed, "OK" },
        { "0010, сума рівна", BpoDevice::Pay, "0010", "100.50", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "100.50" + full + reversed, "OK" },
        { "0010, сума рівна, повернення", BpoDevice::Refund, "0010", "100.50", declined, 23, "review", "refund",
          "Повернено 100.50" + full + backed, nullptr },
        { "0010, суму не розібрано", BpoDevice::Pay, "0010", "1.000", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "нерозпізнану суму («1.000») замість 100.50" + reversed, "OK" },
        { "копійки без роздільника", BpoDevice::Pay, "0000", "10050", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "10050.00 замість 100.50" + reversed, "OK" },
        { "суму не розібрано", BpoDevice::Pay, "0000", "сміття", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "нерозпізнану суму («сміття») замість 100.50" + reversed, "OK" },
        { "суму не розібрано, скасування відхилено", BpoDevice::Pay, "0000", "сміття", declined, 23, "review", "sale",
          charged + "нерозпізнану суму («сміття») замість 100.50" + kept, "BANK_DECLINED", true },
        { "суму не названо", BpoDevice::Pay, "0000", "", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "не названу терміналом суму замість 100.50" + reversed, "OK" },
        { "не названо ні суми, ні номера чека", BpoDevice::Pay, "0000", "", PrivatTerminal::kWithdrawn, 23, "review", "sale",
          charged + "не названу терміналом суму замість 100.50" + unnamed, "BAD_INPUT", true, "" },
        { "суму не названо, скасування відхилено", BpoDevice::Pay, "0000", "", declined, 23, "review", "sale",
          charged + "не названу терміналом суму замість 100.50" + kept, "BANK_DECLINED", true },
        { "номер чека із самих пробілів", BpoDevice::Pay, "0000", "60.00", PrivatTerminal::kWithdrawn, 23, "review", "sale",
          charged + "60.00 замість 100.50" + unnamed, "BAD_INPUT", false, "   " },
        { "число з часткою копійки", BpoDevice::Pay, "0000", "100.504", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "нерозпізнану суму («100.504») замість 100.50" + reversed, "OK", true, "94", true },
        { "0010, число з часткою копійки", BpoDevice::Pay, "0010", "100.504", PrivatTerminal::kWithdrawn, 22, "rejected", "sale",
          charged + "нерозпізнану суму («100.504») замість 100.50" + reversed, "OK", true, "94", true },
        { "повернення, суму не розібрано", BpoDevice::Refund, "0000", "сміття", declined, 23, "review", "refund",
          "Повернено нерозпізнану суму («сміття») замість 100.50" + backed, nullptr, true },
        { "повернення, суму не названо", BpoDevice::Refund, "0000", "", declined, 23, "review", "refund",
          "Повернено не названу терміналом суму замість 100.50" + backed, nullptr, true },
        { "скасування відхилено", BpoDevice::Pay, "0000", "60.00", declined, 23, "review", "sale",
          charged + "60.00 замість 100.50" + kept, "BANK_DECLINED" },
        { "повернення на іншу суму", BpoDevice::Refund, "0000", "200.00", declined, 23, "review", "refund",
          "Повернено 200.00 замість 100.50" + backed, nullptr },
        { "скасування поверненням на іншу суму", BpoDevice::Void, "0000", "60.00", declined, 23, "review", "void",
          "Повернено 60.00 замість 100.50" + backed, nullptr },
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
        std::string text;
        const long number = d.Error(&text);
        const json s = Summary(d, id);
        check(ok == (row.number == 0) && number == row.number && Str(s, "verdict") == row.verdict
                  && Str(s, "operation") == row.operation
                  && (row.number == 22 ? Empty(s)
                      : (row.nullAmount ? s["amount"].is_null() : s["amount"] == std::stod(row.amount)) && Str(s, "rrn") == (sale ? "555000888" : slots.rrn)),
              std::string(row.what) + " -> " + std::to_string(row.number) + ": " + s.dump());
        const bool cancels = sale && *row.invoice && *row.invoice != ' ';
        check(t.withdrawals == before + (cancels ? 1 : 0) && t.cancelledInvoice == (cancels ? row.invoice : ""),
              std::string(row.what) + ": Withdrawal " + (cancels ? "рівно один, за чеком оплати" : "немає"));
        if (row.number != 0)
            check(text == row.text && Str(s["diagnostic"], "deviceCode") == row.code
                      && Str(s["diagnostic"], "cancelCode") == (row.cancelCode ? row.cancelCode : "<немає>"),
                  std::string(row.what) + ": текст помилки й підсумок: " + text + " " + s.dump());
    }
}

/// SSI: суму, якої термінал не підтвердив рівною запитаній, скасовано раз; повернення й скасування - без зворотної команди
/// (§5.2.4). Запис скасування несе суму вихідної оплати, 9.00; рядок «на меншу суму» дає посилання, де вона інша.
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
    const std::string charged = "Банк провів оплату на ";
    const std::string reversed = ", операцію скасовано (чек 0001";
    const std::string refunded = "), зворотної операції не проведено";
    const struct { const char* what; D::Kind kind; const char* amount; long number; const char* verdict; std::string text;
                   const char* cancelCode = nullptr; double sum = 9.00; bool rrn = true; } rows[] = {
        { "суму не розібрано", D::Pay, "4,50", 22, "rejected",
          charged + "нерозпізнану суму («4,50») замість 9.00" + reversed, "OK" },
        { "суму не названо", D::Pay, "", 22, "rejected",
          charged + "не названу терміналом суму замість 9.00" + reversed, "OK" },
        { "повернення, суму не розібрано", D::Refund, "4,50", 23, "review",
          "Повернено нерозпізнану суму («4,50») замість 9.00 (чек 000107" + refunded },
        { "повернення, суму не названо", D::Refund, "", 23, "review",
          "Повернено не названу терміналом суму замість 9.00 (чек 000108" + refunded },
        { "суму не названо, скасування відхилено", D::Pay, "", 23, "review",
          charged + "не названу терміналом суму замість 9.00, скасувати не вдалося (чек 000109, код E07)", "BAD_INPUT" },
        { "суму не названо, термінал скасування не взяв", D::Pay, "", 23, "review",
          charged + "не названу терміналом суму замість 9.00, скасувати не вдалося (чек 000110, код E06)", "DEVICE_BUSY" },
        { "оплата без RRN", D::Pay, "4,50", 22, "rejected",
          charged + "нерозпізнану суму («4,50») замість 9.00" + reversed, "OK", 9.00, false },
        { "скасування на меншу суму", D::Void, "9.00", 23, "review",
          "Скасовано 9.00 замість 4.00 (чек 000114), зворотної операції не проведено", nullptr, 4.00 },
        { "скасування в точну суму", D::Void, "9.00", 0, "approved", "" },
        { "скасування без RRN оплати - повернення", D::Void, "900", 0, "approved", "", nullptr, 9.00, false },
    };
    for (const auto& row : rows) {
        D::Slots slots;
        if (row.kind == D::Void) {
            emu.SetRecordAmount(std::nullopt);
            emu.SetRrnNamed(row.rrn);
            const std::string id = std::string("оплата, ") + row.what;
            check(PayAs(d, id, 9.00), std::string(row.what) + ": вихідна оплата");
            const std::string reference = Str(Summary(d, id), "reference");
            SetReference(d, row.sum == 9.00 ? reference : WithAmount(reference, "400"));
        }
        emu.SetRecordAmount(row.amount);
        emu.SetRrnNamed(row.rrn);
        const int before = emu.Count("Void"), refunds = emu.Count("Refund");
        if (row.kind == D::Refund) { slots.rrn = sale.rrn; slots.auth = sale.auth; }
        if (row.kind == D::Pay && row.number == 23) emu.RejectNext("Void", row.cancelCode == std::string("DEVICE_BUSY") ? "E06" : "E07");
        d.SetRequestId(row.what);
        d.TakeReported();
        const bool ok = d.Command(row.kind, row.sum, slots);
        const std::string reported = d.TakeReported();
        if (row.number == 23) check(LogNamesCause(reported, !*row.amount), std::string(row.what) + ", журнал: " + reported);
        std::string text;
        const long number = d.Error(&text);
        const json s = Summary(d, row.what);
        const bool cancel = row.kind == D::Void, refund = row.kind == D::Refund || (cancel && !row.rrn);
        check(ok == (row.number == 0) && number == row.number && Str(s, "verdict") == row.verdict
                  && (cancel ? s["amount"] == 9.00 : s["amount"].is_null())
                  && text.find(row.text) != std::string::npos
                  && (row.number < 22 || Str(s["diagnostic"], "cancelCode") == (row.cancelCode ? row.cancelCode : "<немає>"))
                  && emu.Count("Void") == before + (refund ? 0 : 1) && emu.Count("Refund") == refunds + (refund ? 1 : 0),
              std::string(row.what) + " -> " + std::to_string(row.number) + ": " + text + " " + s.dump());
    }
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
        const struct { const char* what; std::function<bool()> command; } all[] = {
            { "оплата", [&] { return pay(D::Pay); } }, { "повернення", [&] { return pay(D::Refund); } },
            { "скасування", [&] { return pay(D::Void); } },
        };
        for (const auto& c : all) {
            const std::string id = std::string(c.what) + std::to_string(amount);
            const int before = commands();
            d.SetRequestId(id);
            const bool ok = c.command();
            std::string text;
            const long number = d.Error(&text);
            check(!ok && number == 12 && text.find("не більше двох знаків після коми") != std::string::npos && commands() == before
                      && Str(Summary(d, id), "verdict") == "rejected",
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
    const char* const names[] = { "status", "requestId", "verdict", "description", "operation", "requestedAmount",
                                  "amount", "rrn", "approvalCode", "invoiceNumber", "pan", "dateTime", "terminalId", "merchantId",
                                  "receiptText", "reference", "diagnostic" };
    bool keys = paid.size() == std::size(names);
    for (const char* key : names)
        if (!paid.contains(key)) { keys = false; std::printf("  немає ключа підсумку: %s\n", key); }
    check(keys && Str(paid, "verdict") == "approved" && paid["requestedAmount"] == 100.50 && paid["amount"] == 100.50
              && !Str(paid, "rrn").empty() && !Str(paid, "invoiceNumber").empty() && !Str(paid, "receiptText").empty()
              && paid["diagnostic"].is_object(),
          "підсумок оплати - approved, усі ключі й лише вони: " + paid.dump());

    // false змусив би базу друкувати чек самій: невдалий друк - аварійна відміна вже схваленої оплати.
    std::vector<std::string> can;
    check(d.Call(L"ПечатьКвитанцийНаТерминале", {}) && d.Call(L"ПараметрыТерминала", { d.Id(), "" }, &can)
              && can[1].find("PrintSlipOnTerminal=\"true\"") != std::string::npos,
          "друк чека забезпечено: базі не друкувати");

    check(!d.Call(L"АварийнаяОтменаОперации", { d.Id() }) && d.Error() == 3, "АварийнаяОтменаОперации -> 3");
    const bool same = Summary(d, "paid") == paid;
    const bool unknown = Str(Summary(d, "nobody"), "status") == "unknown_request";
    const bool empty = Str(Summary(d, ""), "status") == "error";
    check(same && unknown && empty && d.Error() == 3, "аварійна відміна пам'яті не чіпає, підсумок не чіпає ПолучитьОшибку");
    check(d.Disconnect() && Summary(d, "paid") == paid, "після Отключить підсумок читається");
}

/// Чек N950 - розмітка; 1С дістає чистий текст з тими самими словами. Зламаний чек оплати не змінює.
static void TestPrivatReceiptText(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev) {
    const auto check = [rev](bool ok, const std::string& what) {
        CHECK(ok, ("L3-std-receipt" + std::to_string(rev) + ": " + what).c_str());
    };
    PrivatTerminal t;
    check(t.emu.Start(), "емулятор стартував");
    const auto device = PrivatDevice(create, destroy, rev, t.emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;

    const auto pay = [&](const std::string& receipt, const std::string& id, BpoDevice::Slots& s) {
        json answer = json::parse(PrivatTerminal::Answer("0000", "100.50", "555000111", "77"));
        answer["params"]["receipt"] = receipt;
        t.SetPurchase(answer.dump());
        d.SetRequestId(id);
        return d.Command(BpoDevice::Pay, 100.50, s);
    };
    // Теги, class, id і їх порядок - як у чеку оплати N950, значення вигадані.
    const std::string live =
        R"(<div class="receipt"><div class="font-xl">ПРИВАТБАНК</div><div class="font-xs" id="receipt_header">     МАГАЗИН &amp; КО<br/>)"
        R"(        вул.Тестова 1<br/>         ЄДРПОУ: 00000000<br/> </div><div class="oper" id="oper">ОПЛАТА</div>)"
        R"(<div class="block" id="report_info"> <div class="block font-xl" id="amount">Сума: 100,50 грн.</div>     </div>)"
        R"(<div class="block5">Підпис власника картки не потрібен</div><div class="block5 align-right"> </div>)"
        R"(<div class="block" id="masked_pan"> VISA CREDIT 444455******1234</div><div class="block mt-10" id="aid"> AID: A0000000031010 </div>)"
        R"(<div class="block mb0 font-s"><div class="block5"><div class="pull-left" id="datetime"> 24.12.2026 12:00:30</div>)"
        R"(<div class="pull-right" id="receipt_id"> Чек № 0000000077 (Пакет: 1) </div></div>)"
        R"(<div class="block5"><div class="pull-left" id="merchant"> Мерчант: EMU00001 </div>)"
        R"(<div class="pull-right" id="terminal_name"> Термінал № EMU00001 </div></div>)"
        R"(<div class="block5"><div class="pull-left" id="approval_code"> Код авторизації: A12345 </div>)"
        R"(<div class="pull-right" id="rrn"> RRN: 555000111 </div></div></div></div>)";
    const std::string text =
        "ПРИВАТБАНК\nМАГАЗИН & КО\nвул.Тестова 1\nЄДРПОУ: 00000000\nОПЛАТА\nСума: 100,50 грн.\n"
        "Підпис власника картки не потрібен\nVISA CREDIT 444455******1234\nAID: A0000000031010\n"
        "24.12.2026 12:00:30 Чек № 0000000077 (Пакет: 1)\nМерчант: EMU00001 Термінал № EMU00001\n"
        "Код авторизації: A12345 RRN: 555000111";
    BpoDevice::Slots s;
    const bool paid = pay(live, "markup", s);
    check(paid && s.slip == text && Str(Summary(d, "markup"), "receiptText") == text,
          "чек розміткою -> чистий текст у ТекстСлипЧека й підсумку");

    const struct { const char* name; std::string receipt; } broken[] = {
        { "обірваний", live.substr(0, live.size() / 2) },
        { "незбалансований", "<div>ОПЛАТА</p></div>" },
        { "незнайома сутність", "<div>ОПЛАТА &whatever; 1</div>" },
        { "script", "<div>ОПЛАТА<script>1</script></div>" },
    };
    for (const auto& row : broken) {
        BpoDevice::Slots b;
        const bool ok = pay(row.receipt, row.name, b);
        const json summary = Summary(d, row.name);
        check(ok && d.Error() == 0 && b.slip.empty() && Str(summary, "receiptText").empty()
                  && Str(summary, "verdict") == "approved" && b.rrn == "555000111" && b.amount > 100.49,
              std::string("чек зламано (") + row.name + "): оплата схвалена, текст порожній");
    }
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

/// Термінал результату ще не показує: з'ясування лишає «очікує».
static void HideResults(SsiTerminalEmulator& emu, bool on) {
    for (const char* method : { "GetResultByUid", "GetLastResult" }) emu.SetError(method, on ? "E06" : "");
}

/// Нова команда й операція з невідомою долею на тому самому терміналі. Синхронна оплата SSI лишає долю невідомою, лише коли
/// термінал мовчить хвилину: час справжній.
static void TestSsiPrevious(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const auto check = [](bool ok, const std::string& what) { CHECK(ok, ("L3-std-ssi-previous: " + what).c_str()); };
    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    emu.SetStepMs(100, 1500);
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;
    const auto verdict = [&](const char* id) { return Str(Summary(d, id), "verdict"); };

    check(PayAndLose(d, emu, "first", "Purchase"), "оплата обірвалась -> pending");
    HideResults(emu, true);
    emu.SetOnline(true);
    emu.RejectNext("Purchase", "E06");
    const bool taken = PayAs(d, "busy", 9.00);
    const long number = d.Error();
    check(!taken && number == 2 && verdict("busy") == "rejected" && verdict("first") == "pending",
          "І2: термінал зайнятий -> нова оплата 2, rejected; попередня pending");
    emu.RejectNext("Purchase", "E06");
    const bool again = PayAs(d, "first", 9.00);
    check(!again && d.Error() == 2 && verdict("first") == "pending",
          "І9: повтор ідентифікатора, термінал зайнятий -> 2, підсумок першої досі pending");
    check(d.Disconnect() && verdict("first") == "pending" && d.Connect() && verdict("first") == "pending",
          "І6: Отключить і Подключить, результату ще не видно -> pending");
    HideResults(emu, false);

    const int sent = emu.Count("Purchase");
    check(PayAs(d, "second", 9.00) && emu.Count("Purchase") == sent + 1, "І3: наступна оплата проходить у тому самому виклику");
    const json first = Summary(d, "first"), second = Summary(d, "second");
    check(Str(first, "verdict") == "approved" && first["amount"] == 9.00 && Str(first, "rrn") == "900000000001"
              && Str(second, "verdict") == "approved" && Str(second, "rrn") == "900000000002",
          "І4: про попередню дізнались після нової, RRN у кожної свій: " + first.dump() + " " + second.dump());
}

/// Сценарій 5. Автоскасування лишило долю невідомою (обрив - справжня хвилина), далі термінал називає його результат.
/// Чужий RRN - заразом звірка під невідомою долею.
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
    const std::string charged = "Банк провів оплату на 4.50 замість 9.00, ";

    std::thread cut([&] {
        // Наслідок команди емулятор бере на її старті: оплата вже часткова, скасування дістане новий.
        WaitFor(10000, [&] { return emu.Count("Purchase") == 1; });
        emu.SetOutcome(reversal);
        WaitFor(20000, [&] { return emu.Count("Void") == 1 && emu.Status() == "S04"; });
        emu.SetOnline(false);
    });
    const bool paid = PayAs(d, "sale", 9.00);
    cut.join();
    std::string text;
    check(!paid && d.Error(&text) == 24 && emu.Count("Void") == 1
              && text == charged + "результат скасування невідомий (чек 000102)",
          "обрив на автоскасуванні -> 24: " + text);
    json s = Summary(d, "sale");
    check(Str(s, "verdict") == "pending" && Str(s, "description") == text && Str(s, "operation") == "sale" && s["requestedAmount"] == 9.00
              && Str(s, "reference").empty() && Str(s["diagnostic"], "reason") == "DISCONNECTED"
              && Str(s["diagnostic"], "cancelCode") == "UNKNOWN_OUTCOME",
          "підсумок - про оплату, а не про її приховане скасування; pending: " + s.dump());
    check(LastParam(emu, "Purchase", "transactionUid") == "sale" && LastParam(emu, "Void", "transactionUid").size() == 36,
          "О27: ідентифікатор каси несе оплата, а не автоскасування");

    emu.SetOnline(true);
    if (report)
        check(d.Call(L"CardDayTotals", { d.Id(), "" }) && emu.Count("ZReport") == 1, "звірка під невідомою долею йде");
    const bool settled = WaitFor(30000, [&] { s = Summary(d, "sale"); return Str(s, "verdict") != "pending"; });
    if (reversed)
        check(settled && Str(s, "verdict") == "rejected" && Empty(s) && s["requestedAmount"] == 9.00
                  && Str(s, "description") == charged + "операцію скасовано (чек 000102)",
              "оплата - rejected, поля порожні: " + s.dump());
    else
        check(settled && Str(s, "verdict") == "review" && s["amount"] == 4.50 && !Str(s, "rrn").empty()
                  && Str(s, "description") == charged + "скасування не підтверджено (чек 000102)",
              "оплата - review, поля оплати: " + s.dump());
    emu.SetOutcome(Outcome::Approve);
    check(PayAs(d, "next", 9.00) && emu.Count("Purchase") == 2 && Summary(d, "sale") == s, "наступна оплата проходить, підсумок попередньої той самий");
    const bool again = PayAs(d, "sale", 9.00);
    const long number = d.Error(&text);
    check(!again && number == 17 && emu.Count("Purchase") == 3 && emu.Count("Void") == 1 && Str(Summary(d, "sale"), "verdict") == "review",
          "повтор ідентифікатора: E22, запис на іншу суму -> 17, review, вдруге не скасовано: " + text);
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
    SetReference(d, reference);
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
        { "новіша версія", R"({"reference":"SA2.ssi.r=900000000001.F0C3B220"})", "", "новішою версією" },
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
    }
}

// Посилання чужих банків - еталони формату 1 (ecr_privatjson_selftest, TestReferenceCodec).
static const char* const kPrivatReference = "SA1.privat.r=555000111.185D539D";
static const char* const kSsiReference = "SA1.ssi.r=900000000001.a=A00001.i=000101.t=TERM0001.EC01EB17";   // без суми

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
    emu.SetFirstInvoice(101);   // перша оплата - та, яку називає kSsiReference
    check(emu.Start(), "емулятор стартував");
    const auto device = SsiDevice(create, destroy, 4000, emu.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    D& d = *device;

    check(PayAs(d, "sale", 9.00), "оплата проходить");
    const json paid = Summary(d, "sale");
    const std::string reference = Str(paid, "reference");
    check(d.Disconnect() && Summary(d, "sale") == paid && d.Connect(), "після Отключить підсумок і reference ті самі");
    const std::string old = kSsiReference;
    check(reference.rfind(old.substr(0, old.rfind('.')) + ".s=900.", 0) == 0 && ByReference(d, "back", D::Refund, reference, 4.00)
              && LastParam(emu, "Refund", "authCode") == Str(paid, "approvalCode"),
          "повернення самим reference -> Refund з кодом авторизації оплати: " + paid.dump());

    TestReferenceRefusals(d, tag, reference, kPrivatReference, [&] { return static_cast<int>(emu.Received().size()); });

    // Власне скасування - лише коли посилання доводить, що термінал зніме рівно запитане; решта - повернення.
    const auto refundedVoid = [&](const char* id, const std::string& original, double amount, const std::string& kopecks) {
        const int before = emu.Count("Refund");
        const bool ok = ByReference(d, id, D::Void, original, amount);
        const json s = Summary(d, id);
        check(ok && emu.Count("Refund") == before + 1 && emu.Count("Void") == 0
                  && LastParam(emu, "Refund", "transAmount") == kopecks && LastParam(emu, "Refund", "transactionUid") == id
                  && Str(s, "verdict") == "approved" && Str(s, "operation") == "void" && s["amount"] == amount,
              std::string("скасування, ") + id + " -> Refund на " + kopecks + ", жодного Void: " + s.dump());
    };
    check(PayAs(d, "hundred", 100.00), "оплата на 100.00 проходить");
    refundedVoid("40-of-100", Str(Summary(d, "hundred"), "reference"), 40.00, "4000");   // І7
    refundedVoid("no-amount", kSsiReference, 9.00, "900");   // І8: та сама перша оплата, посилання без суми
    emu.SetMerchants({ "MERCHANT0000001", "MERCHANT0000002" });
    d.Set("MerchantId", "MERCHANT0000002");
    check(d.Connect(), "Подключить до іншого термінала");
    refundedVoid("other", reference, 9.00, "900");
    check(ByReference(d, "other-back", D::Refund, reference, 1.00) && LastParam(emu, "Refund", "merchantId") == "MERCHANT0000002",
          "повернення на іншому терміналі дозволено");
    d.Set("MerchantId", "MERCHANT0000001");
    emu.SetTerminalNamed(false);
    check(d.Connect(), "Подключить, термінал не назвав свого номера");
    refundedVoid("unnamed", reference, 9.00, "900");
    emu.SetTerminalNamed(true);
    check(d.Connect(), "Подключить до свого термінала");

    check(ByReference(d, "void", D::Void, reference, 9.00) && emu.Count("Void") == 1
              && LastParam(emu, "Void", "invoiceNum") == Str(paid, "invoiceNumber") && Str(Summary(d, "void"), "reference").empty(),
          "скасування самим reference -> Void за чеком оплати");

    // І12: 1С читає опис і параметри, поставивши лише EquipmentType на підключеному пристрої.
    d.Set("VoidAsRefund", "false");
    check(d.Connect(), "Подключить з VoidAsRefund = ні");
    const auto refusedVoid = [&](const char* id, const std::string& what) {
        const std::size_t before = emu.Received().size();
        const bool ok = ByReference(d, id, D::Void, kSsiReference, 9.00);
        check(!ok && d.Error() == 3 && emu.Received().size() == before && Str(Summary(d, id), "verdict") == "rejected",
              what + " -> скасування дає 3, rejected, на дроті нічого");
    };
    d.Set("EquipmentType", "ЭквайринговыйТерминал");
    std::vector<std::string> description;
    check(d.Call(L"GetDescription", { "" }, &description) && d.Call(L"GetParameters", { "" }, &description), "опис прочитано");
    refusedVoid("described", "І12: опис прочитано на підключеному пристрої");
    check(!d.Connect() && d.Error() == 12, "Подключить без адреси -> 12, попередній зв'язок лишився");
    refusedVoid("failed-connect", "І12: невдалий Подключить");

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

/// І13: операцію з'ясовує лише її термінал. Під іншою адресою вона «очікує», і ні один термінал запитів не дістає.
static void TestSsiSwitchTerminal(GetClassObjectPtr create, DestroyObjectPtr destroy, bool reversal) {
    const auto check = [&](bool ok, const std::string& what) {
        CHECK(ok, (std::string("L3-std-switch, ") + (reversal ? "автоскасування: " : "оплата: ") + what).c_str());
    };
    using Outcome = SsiTerminalEmulator::Outcome;
    SsiTerminalEmulator first, second, gone;
    second.SetFirstRrn(700000000001);
    check(first.Start() && second.Start() && gone.Start(), "емулятори стартували");
    const int deadPort = gone.Port();
    gone.Stop();
    first.SetStepMs(100, 1500);
    if (reversal) first.SetOutcome(Outcome::Partial);
    const auto device = SsiDevice(create, destroy, 3004, first.Port());
    check(device->Created() && device->Connect(), "Подключить");
    if (!device->Created()) return;
    BpoDevice& d = *device;
    const std::string firstId = d.Id();
    const char* const method = reversal ? "Void" : "Purchase";
    std::thread approve([&] {   // часткова лише оплата, скасування термінал проведе
        WaitFor(10000, [&] { return first.Count("Purchase") == 1; });
        first.SetOutcome(Outcome::Approve);
    });
    const bool lost = PayAndLose(d, first, "first", method);
    approve.join();
    const std::string own = Str(Summary(d, "first"), "description");
    check(lost && (!reversal || own.find("4.50 замість 9.00") != std::string::npos), "обрив на першому терміналі -> pending: " + own);
    first.SetOnline(true);   // відповідь перший термінал уже має

    const std::string fact = "Операція на іншому терміналі; її результат з'ясовується лише за підключення до нього";
    const auto away = [&](const std::string& what) {
        const auto wire = [&] {
            return first.Received().size() + second.Received().size() + first.Connections() + second.Connections();
        };
        const std::size_t before = wire();
        const json s = Summary(d, "first");
        check(Str(s, "verdict") == "pending" && Str(s, "description") == (reversal ? own + ". " + fact : fact)
                  && Summary(d, "first") == s && wire() == before,
              what + " -> pending, факт названо раз, на дроті нічого: " + s.dump());
    };
    d.SetNumber("Port", deadPort);
    check(!d.Connect(), "інша адреса не відповідає");
    away("після невдалого Подключить");
    d.SetNumber("Port", second.Port());
    check(d.Connect() && PayAs(d, "second", 9.00) && second.Count("Purchase") == 1, "оплата на другому проходить з першого разу");
    away("після оплати на другому");

    HideResults(first, true);
    d.SetNumber("Port", first.Port());
    const bool back = d.Connect() && d.Id() == firstId;
    json s = Summary(d, "first");
    check(back && Str(s, "verdict") == "pending" && Str(s, "description") == own,
          "повернення: ИДУстройства той самий, факту про інший термінал уже немає: " + s.dump());
    HideResults(first, false);
    const bool settled = WaitFor(20000, [&] { s = Summary(d, "first"); return Str(s, "verdict") != "pending"; });
    check(settled && (reversal ? Str(s, "verdict") == "rejected" && Str(s, "description").find("4.50 замість 9.00, операцію скасовано") != std::string::npos
                               : Str(s, "verdict") == "approved" && Str(s, "rrn") == "900000000001")
              && AsksAbout(second, LastParam(first, method, "transactionUid")) == 0,
          "з'ясував перший термінал: " + s.dump());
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
    HideResults(emu, true);
    emu.SetOnline(true);

    d.Set("MerchantId", "MERCHANT0000002");
    check(d.Connect() && d.Id() != id && Str(Summary(d, "first"), "verdict") == "pending",
          "інший мерчант -> інший ИДУстройства, перша далі pending");
    d.SetNumber("Port", other.Port());
    const bool tested = d.Call(L"EquipmentTest", { "", "" }) && d.Call(L"GetTerminalSerialNumber", { "", "" });
    check(tested && other.Count("PingDevice") > 0 && other.Count("GetTerminalInfo") == 1
              && Str(Summary(d, "first"), "verdict") == "pending",
          "ТестУстройства й серійний номер з іншою адресою: перша далі pending");
    HideResults(emu, false);
    check(PayAs(d, "next", 9.00) && emu.Count("Purchase") == 2 && other.Count("Purchase") == 0,
          "наступна оплата йде на підключений термінал, а не на перевірений");
    json s;
    const bool settled = WaitFor(20000, [&] { s = Summary(d, "first"); return Str(s, "verdict") != "pending"; });
    check(settled && Str(s, "verdict") == "approved" && Str(s["diagnostic"], "merchantCheck") == "match" && AsksAbout(other, "first") == 0,
          "далі її з'ясовано на своєму терміналі: " + s.dump());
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

/// Версія контракту (§5.3.5): на БПО-фасадах без підключення й без сліду в ПолучитьОшибку.
static void TestContractVersion(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    const struct { const wchar_t* cls; int rev; } rows[] = {
        { L"ECRPrivatBPO3004", 3004 }, { L"ECRPrivatBPO4000", 4000 },
        { L"ECRSSIBPO3004", 3004 },    { L"ECRSSIBPO4000", 4000 },
    };
    for (const auto& row : rows) {
        const auto check = [&](bool ok, const std::string& what) {
            CHECK(ok, ("L3-std-version " + u16to8(row.cls, static_cast<uint32_t>(wcslen(row.cls))) + ": " + what).c_str());
        };
        BpoDevice d(create, destroy, row.cls, row.rev);
        if (!d.Created()) { check(false, "об'єкт створено"); continue; }
        const bool en = d.Has(L"AcquiringContractVersion"), ru = d.Has(L"ВерсияКонтрактаЭквайринга");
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
        all.emplace_back([=] { TestPrivatReceiptText(create, destroy, rev); });
        all.emplace_back([=] { TestSsiSummary(create, destroy, rev); });
    }
    all.emplace_back([=] { TestPrivatLostPayment(create, destroy); });
    all.emplace_back([=] { TestPrivatPrevious(create, destroy); });
    all.emplace_back([=] { TestPrivatOneEntry(create, destroy); });
    all.emplace_back([=] { TestPrivatOtherAmount(create, destroy); });
    all.emplace_back([=] { TestSsiOtherAmount(create, destroy); });
    all.emplace_back([=] { TestSsiPrevious(create, destroy); });
    using Outcome = SsiTerminalEmulator::Outcome;
    for (const Outcome reversal : { Outcome::Approve, Outcome::Decline, Outcome::WrongRrn })
        all.emplace_back([=] { TestSsiReversalUnknown(create, destroy, reversal); });
    all.emplace_back([=] { TestSsiReversalWrongRrn(create, destroy); });
    all.emplace_back([=] { TestPrivatReference(create, destroy); });
    all.emplace_back([=] { TestSsiReference(create, destroy); });
    all.emplace_back([=] { TestSsiDeviceIdentity(create, destroy); });
    for (const bool reversal : { false, true })
        all.emplace_back([=] { TestSsiSwitchTerminal(create, destroy, reversal); });
    all.emplace_back([=] { TestSsiSameTerminal(create, destroy); });
    all.emplace_back([=] { TestContractVersion(create, destroy); });
    all.emplace_back([=] { TestParametersOfNewDevice(create, destroy); });
    for (auto& thread : all) thread.join();
}
