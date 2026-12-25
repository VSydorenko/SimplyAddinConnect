#pragma once
// Сценарії БПО-фасадів через головну DLL: ECRSSIBPO3004/4000 проти емулятора SSI (спека SSI §5.4.9) і
// Отключить ПриватБанку після обриву (#138). Частина ecr_native_host.cpp: бере його HostConnect,
// HostMemoryManager, конвертації й CHECK, тож підключається після них.
#include <chrono>
#include <functional>
#include <memory>
#include <thread>
#include "support/SsiTerminalEmulator.h"

/// Фасад еквайрингу так, як його бачить 1С: короткі імена методів, позиції параметрів за ревізією.
class BpoDevice {
public:
    enum Kind { Pay, Refund, Void };
    /// Яким типом 1С передала суму: Number (R8) і I2..R4 - числа, решта - помилка каси.
    enum class As { Number, I2, I4, UI1, R4, Text, Bool, Date, Empty };
    /// Реквізити на позиціях НомерКарты..ТекстСлипЧека.
    struct Slots { std::string pan, invoice, rrn, auth, slip; double amount = 0.0; As amountAs = As::Number, originalAs = As::Empty; };

    BpoDevice(GetClassObjectPtr create, DestroyObjectPtr destroy, const wchar_t* cls, int rev)
        : destroy_(destroy), rev_(rev) {
        create(cls, &comp_);
        if (comp_) { comp_->Init(&conn_); comp_->setMemManager(&mem_); }
    }
    ~BpoDevice() { if (comp_) destroy_(&comp_); }
    BpoDevice(const BpoDevice&) = delete;
    BpoDevice& operator=(const BpoDevice&) = delete;

    bool Created() const { return comp_ != nullptr; }
    bool Has(const wchar_t* name) const { return comp_->FindMethod(name) >= 0; }

    /// Виклик функції; рядкові OUT-параметри повертаються в out.
    bool Call(const wchar_t* name, const std::vector<std::string>& args, std::vector<std::string>* out = nullptr,
              std::string* text = nullptr, long* number = nullptr) {
        std::vector<tVariant> p(args.empty() ? 1 : args.size());
        for (auto& v : p) tVarInit(&v);
        for (size_t i = 0; i < args.size(); ++i) Put(p[i], args[i]);
        tVariant ret; tVarInit(&ret);
        comp_->CallAsFunc(comp_->FindMethod(name), &ret, p.data(), (long)args.size());
        if (out) out->clear();
        for (auto& v : p) { if (out) out->push_back(Take(v)); else Take(v); }
        const bool ok = ret.vt == VTYPE_BOOL && ret.bVal;
        if (number) *number = ret.vt == VTYPE_I4 ? ret.lVal : -100;
        const std::string value = Take(ret);
        if (text) *text = value;
        return ok;
    }
    void Set(const char* name, const std::string& value) { Call(L"SetParameter", { name, value }); }
    void SetNumber(const char* name, double value) {   // 1С шле числовий параметр форми як VTYPE_R8
        tVariant p[2], ret; tVarInit(&p[0]); tVarInit(&p[1]); tVarInit(&ret);
        Put(p[0], name);
        p[1].vt = VTYPE_R8; p[1].dblVal = value;
        comp_->CallAsFunc(comp_->FindMethod(L"SetParameter"), &ret, p, 2);
        Take(p[0]);
    }
    void SetRequestId(const std::string& id) {
        tVariant p; tVarInit(&p); Put(p, id);
        comp_->CallAsProc(comp_->FindMethod(L"SetRequestId"), &p, 1);
        Take(p);
    }
    /// ИДУстройства попереднього вдалого підключення переживає невдале - як у 1С.
    bool Connect() {
        std::vector<std::string> out;
        const bool ok = Call(L"Connect", { "" }, &out);
        if (ok) id_ = out[0];
        return ok;
    }
    const std::string& Id() const { return id_; }
    bool Disconnect() { return Call(L"Disconnect", { id_ }); }

    /// Платіжний метод за розкладкою ревізії. s - вхідні реквізити, після виклику - OUT.
    /// device - чужий ИДУстройства; original - СуммаОригинальнойОперации скасування на 4000, тип - s.originalAs (Empty і
    /// original > 0 - R8).
    bool Command(Kind k, double amount, Slots& s, const std::string& device = {}, double original = 0.0) {
        const wchar_t* name = k == Pay ? L"PayByPaymentCard"
            : k == Refund ? L"ReturnPaymentByPaymentCard" : L"CancelPaymentByPaymentCard";
        const int count = rev_ == 3004 ? 7 : k == Void ? 10 : 9;
        const int sum = rev_ == 3004 ? 2 : 3;
        const int pan = rev_ == 3004 ? 1 : k == Void ? 5 : 4;
        const int invoice = rev_ == 3004 ? 3 : pan + 1;
        tVariant p[10], ret; tVarInit(&ret);
        for (auto& v : p) tVarInit(&v);
        Put(p[0], device.empty() ? id_ : device); Put(p[invoice], s.invoice); Put(p[invoice + 1], s.rrn); Put(p[invoice + 2], s.auth);
        PutAmount(p[sum], amount, s.amountAs);
        const bool given = rev_ == 4000 && k == Void && (original > 0.0 || s.originalAs != As::Empty);
        if (given) PutAmount(p[4], original, s.originalAs == As::Empty ? As::Number : s.originalAs);
        comp_->CallAsFunc(comp_->FindMethod(name), &ret, p, count);
        s.amount = p[sum].vt == VTYPE_R8 ? p[sum].dblVal : 0.0;
        s.pan = Take(p[pan]); s.invoice = Take(p[invoice]); s.rrn = Take(p[invoice + 1]);
        s.auth = Take(p[invoice + 2]); s.slip = Take(p[invoice + 3]);
        Take(p[0]); Take(p[sum]);
        if (given) Take(p[4]);
        return ret.vt == VTYPE_BOOL && ret.bVal;
    }
    bool Command(Kind k, double amount) { Slots s; return Command(k, amount, s); }

    long Error(std::string* text = nullptr) {
        std::vector<std::string> out;
        long code = 0;
        Call(L"GetLastError", { "" }, &out, nullptr, &code);
        if (text) *text = out[0];
        return code;
    }
    /// REPORT_ERROR від попереднього питання; порожньо - не було.
    std::string TakeReported() { return std::exchange(conn_.lastReported, {}); }
    long Number(const wchar_t* name) { long n = 0; Call(name, {}, nullptr, nullptr, &n); return n; }

private:
    static void PutAmount(tVariant& v, double amount, As as) {
        if (as == As::Number) { v.vt = VTYPE_R8; v.dblVal = amount; }
        else if (as == As::R4) { v.vt = VTYPE_R4; v.fltVal = static_cast<float>(amount); }
        else if (as == As::I2 || as == As::I4 || as == As::UI1) {
            v.vt = as == As::I2 ? VTYPE_I2 : as == As::I4 ? VTYPE_I4 : VTYPE_UI1;
            v.lVal = static_cast<int32_t>(amount);
        }
        else if (as == As::Bool) { v.vt = VTYPE_BOOL; v.bVal = true; }
        else if (as == As::Date) { v.vt = VTYPE_DATE; v.date = 45000.0; }
        else if (as == As::Text) {
            char text[32];
            snprintf(text, sizeof(text), "%.2f", amount);
            Put(v, text);
        }
    }
    static void Put(tVariant& v, const std::string& s) {
        if (s.empty()) return;   // незаповнений параметр 1С - VTYPE_EMPTY
        const std::wstring w = u8to16(s);
        v.vt = VTYPE_PWSTR;      // malloc: компонента звільняє вхідний рядок нашим менеджером пам'яті
        v.pwstrVal = (WCHAR_T*)malloc((w.size() + 1) * sizeof(wchar_t));
        memcpy(v.pwstrVal, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        v.wstrLen = (uint32_t)w.size();
    }
    static std::string Take(tVariant& v) {
        if (v.vt != VTYPE_PWSTR || !v.pwstrVal) return {};
        const std::string s = u16to8(reinterpret_cast<const wchar_t*>(v.pwstrVal), v.wstrLen);
        free(v.pwstrVal);
        tVarInit(&v);
        return s;
    }

    DestroyObjectPtr  destroy_;
    int               rev_;
    IComponentBase*   comp_ = nullptr;
    HostConnect       conn_;
    HostMemoryManager mem_;
    std::string       id_;
};

static json Summary(BpoDevice& d, const std::string& requestId) {
    std::string text;
    d.Call(L"ИтогОперацииJSON", { requestId }, nullptr, &text);
    const json j = json::parse(text, nullptr, false);
    return j.is_object() ? j : json::object();
}
static std::string Str(const json& j, const char* key) {
    return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string("<немає>");
}

static bool WaitFor(int limitMs, const std::function<bool()>& ready) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(limitMs);
    while (std::chrono::steady_clock::now() < until) {
        if (ready()) return true;
        Sleep(20);
    }
    return ready();
}

static std::unique_ptr<BpoDevice> SsiDevice(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev, int port) {
    auto device = std::make_unique<BpoDevice>(create, destroy, rev == 3004 ? L"ECRSSIBPO3004" : L"ECRSSIBPO4000", rev);
    if (device->Created()) {
        device->Set("EquipmentType", "ЭквайринговыйТерминал");
        device->Set("Host", " 127.0.0.1 ");
        device->SetNumber("Port", port);
    }
    return device;
}

static std::string LastParam(const SsiTerminalEmulator& emu, const char* method, const char* key) {
    std::string value;
    for (const auto& request : emu.Received())
        if (request.value("method", std::string{}) == method && request.contains("params"))
            value = request["params"].value(key, std::string{});
    return value;
}

/// §5.4.9 п. 1-7, без зникнення термінала.
static void TestSsiFacade(GetClassObjectPtr create, DestroyObjectPtr destroy, int rev) {
    const std::string tag = "L3-ssi" + std::to_string(rev) + ": ";
    const auto check = [&](bool ok, const std::string& what) { CHECK(ok, (tag + what).c_str()); };
    using D = BpoDevice;

    SsiTerminalEmulator emu;
    check(emu.Start(), "емулятор стартував");
    const auto device = SsiDevice(create, destroy, rev, emu.Port());
    check(device->Created(), "клас створено з головної DLL");
    if (!device->Created()) return;
    D& d = *device;
    check(d.Has(L"ОплатитьПлатежнойКартой") && d.Has(L"Подключить"), "методи мають кириличні імена");
    check(d.Number(L"GetInterfaceRevision") == rev, "ревізія інтерфейсу");

    // Подключить: вибір мерчанта.
    std::string text;
    emu.SetMerchants({ "MERCHANT0000001", "MERCHANT0000002" });
    check(!d.Connect() && d.Error(&text) == 12 && text.find("MERCHANT0000001") != std::string::npos
              && text.find("MERCHANT0000002") != std::string::npos,
          "два мерчанти без MerchantId -> Ложь, 12, перелік у тексті");
    d.Set("MerchantId", "MERCHANT0000002");
    check(d.Connect(), "MerchantId задано -> Подключить");
    check(d.Command(D::Pay, 1.00) && LastParam(emu, "Purchase", "merchantId") == "MERCHANT0000002",
          "оплата несе обраного мерчанта");
    // Невдале перепідключення: старий ИДУстройства ще живий, але команда не йде на дріт без мерчанта.
    d.Set("MerchantId", "MERCHANT0000009");
    int before = emu.Count("Purchase");
    const int statuses = emu.Count("GetStatus");
    check(!d.Connect() && d.Error() == 12, "невідомий MerchantId -> 12");
    check(!d.Command(D::Pay, 1.00) && d.Error() == 1 && emu.Count("Purchase") == before
              && emu.Count("GetStatus") == statuses,
          "після відмови через мерчанта зв'язок закрито: команда -> 1, на дроті нічого");
    emu.SetMerchants({ "MERCHANT0000001" });
    d.Set("MerchantId", "");
    check(d.Call(L"EquipmentTest", { "", "" }), "після відмови на Подключить ТестУстройства питає термінал, а не закритий драйвер");
    d.SetNumber("Port", 99999);
    check(!d.Call(L"EquipmentTest", { "", "" }) && d.Error() == 12, "після відмови ТестУстройства з хибним портом -> 12");
    d.SetNumber("Port", emu.Port());
    check(d.Connect(), "один мерчант -> Подключить без MerchantId");

    // Оплата: OUT на своїх позиціях.
    D::Slots paid;
    d.SetRequestId("paid");
    check(d.Command(D::Pay, 12.34, paid), "оплата -> Истина");
    check(paid.pan.find('*') != std::string::npos && paid.invoice.size() == 6 && paid.rrn.size() == 12
              && !paid.auth.empty() && paid.auth[0] == 'A' && paid.amount > 12.33 && paid.amount < 12.35,
          "оплата: НомерКарты, НомерЧека, СсылочныйНомер, КодАвторизации, сума на своїх позиціях");
    check(!paid.slip.empty(), "оплата: ТекстСлипЧека непорожній");

    // Власне скасування за посиланням; рядки 1С доповнено пробілами.
    D::Slots cancel;
    d.Call(L"SetOriginalRef", { json{ { "reference", Str(Summary(d, "paid"), "reference") } }.dump() });
    cancel.invoice = paid.invoice + "  "; cancel.rrn = paid.rrn + "  ";
    check(d.Command(D::Void, 12.34, cancel) && emu.Count("Void") == 1 && emu.Count("Refund") == 0
              && LastParam(emu, "Void", "invoiceNum") == paid.invoice,
          "скасування всієї оплати за reference -> Void на дроті, крайні пробіли обрізано");

    // Скасування без посилання -> повернення з ідентифікатором «Отмены».
    D::Slots sale;
    check(d.Command(D::Pay, 5.00, sale), "друга оплата");
    D::Slots back;
    back.invoice = sale.invoice; back.rrn = sale.rrn; back.auth = sale.auth;
    const std::string id = "void-as-refund-" + std::to_string(rev);
    d.SetRequestId(id);
    check(d.Command(D::Void, 5.00, back) && emu.Count("Void") == 1 && emu.Count("Refund") == 1
              && LastParam(emu, "Refund", "transactionUid") == id && LastParam(emu, "Refund", "authCode") == sale.auth,
          "скасування без reference, код авторизації є -> Refund з ідентифікатором команди «Отмена»");
    // 1С покладається на це: ідентифікатор живе одну команду, без нього номер операції створює драйвер.
    check(d.Command(D::Pay, 1.00) && LastParam(emu, "Purchase", "transactionUid") != id
              && LastParam(emu, "Purchase", "transactionUid").size() == 36,
          "друга команда без сетера -> власний номер, а не ідентифікатор першої");

    // Команда до драйвера не дійшла - її ідентифікатор не прилипає до наступної.
    int refusals = 0;
    const auto refused = [&](const std::string& what, long code, const std::function<bool()>& command) {
        const std::string stale = "stale-" + std::to_string(++refusals) + "-" + std::to_string(rev);
        d.SetRequestId(stale);
        const std::size_t wire = emu.Received().size();
        check(!command() && d.Error() == code && emu.Received().size() == wire && Str(Summary(d, stale), "verdict") == "rejected",
              what + " -> відмова " + std::to_string(code) + ", rejected, на дроті нічого");
        check(d.Command(D::Pay, 1.00) && LastParam(emu, "Purchase", "transactionUid") != stale,
              what + ": ідентифікатор погашено");
    };
    for (const auto kind : { D::Pay, D::Refund, D::Void })
        refused("чужий ИДУстройства, команда " + std::to_string(kind), 1,
                [&] { D::Slots s; return d.Command(kind, 1.00, s, "НЕ-ТОЙ"); });
    refused("скасування без НомерЧека й RRN", 12, [&] { return d.Command(D::Void, 5.00); });
    refused("скасування за НомерЧека й RRN без reference", 12, [&] {
        D::Slots s; s.invoice = sale.invoice; s.rrn = sale.rrn;
        return d.Command(D::Void, 5.00, s);
    });
    refused("суперечливі реквізити", 12, [&] {
        d.Call(L"SetOriginalRef", { R"({"rrn":"X"})" });
        D::Slots s; s.rrn = sale.rrn;
        return d.Command(D::Refund, 5.00, s);
    });
    refused("оплата, сума рядком", 12, [&] { D::Slots s; s.amountAs = D::As::Text; return d.Command(D::Pay, 1.00, s); });
    d.Set("VoidAsRefund", "false");
    check(d.Connect(), "Подключить зі знятим VoidAsRefund");
    refused("скасування зі знятим VoidAsRefund, лише RRN", 12, [&] { D::Slots s; s.rrn = sale.rrn; return d.Command(D::Void, 5.00, s); });
    d.Set("VoidAsRefund", "true");
    check(d.Connect(), "Подключить з VoidAsRefund");
    if (rev == 4000) {
        refused("часткове скасування", 3, [&] { D::Slots s; s.invoice = sale.invoice; return d.Command(D::Void, 1.00, s, {}, 5.00); });
        refused("видача готівки", 3, [&] {
            return d.Call(L"PayByPaymentCardWithCashWithdrawal", { d.Id(), "", "", "", "", "", "", "", "", "" });
        });
    }

    // Повернення: код авторизації від сеттера.
    before = emu.Count("Refund");
    check(!d.Command(D::Refund, 1.00) && d.Error() == 12 && emu.Count("Refund") == before,
          "повернення без коду авторизації -> 12, на дроті нічого");
    d.Call(L"SetOriginalRef", { R"({"approvalCode":"A77777"})" });
    check(d.Command(D::Refund, 1.00) && emu.Count("Refund") == before + 1
              && LastParam(emu, "Refund", "authCode") == "A77777",
          "повернення з кодом авторизації від сеттера -> Refund з authCode");

    // Обрив у S04: операція триває на терміналі, результат знайдено за номером.
    emu.SetStepMs(100, 1500);
    emu.DropWhenStatus("S04");
    const int links = emu.Connections();
    D::Slots recovered;
    check(d.Command(D::Pay, 7.00, recovered) && d.Error() == 0 && !recovered.rrn.empty()
              && emu.Connections() > links,
          "обрив у S04 -> 0 і результат");
    emu.SetStepMs(60, 60);

    // Перевірка пристрою й серійний номер.
    std::vector<std::string> out;
    check(d.Call(L"EquipmentTest", { "", "" }, &out) && out[0].find("tcp://127.0.0.1:") != std::string::npos,
          "ТестУстройства -> Истина, у тексті ціль");
    check(d.Call(L"GetTerminalSerialNumber", { "", "" }, &out) && out[0] == "SN00000001" && !out[1].empty(),
          "ПолучитьСерийныйНомерТерминала");
    check(d.Disconnect(), "Отключить");
}

/// Обрив, доки операцію ще веде банк: після 17 каса відключає й знову підключає пристрій, а термінал її не закінчив
/// (§5.4.1). Оплата чекає справжню хвилину.
static void TestSsiReconnectDuringOperation(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    SsiTerminalEmulator emu;
    CHECK(emu.Start(), "L3-ssi-off: емулятор стартував");
    emu.SetStepMs(100, 80000);   // банк відповідає вже після повторного Подключить
    const auto device = SsiDevice(create, destroy, 4000, emu.Port());
    CHECK(device->Created() && device->Connect(), "L3-ssi-off: Подключить");
    if (!device->Created()) return;
    std::thread cut([&] {
        WaitFor(10000, [&] { return emu.Status() == "S04"; });
        emu.SetOnline(false);
    });
    device->SetRequestId("off-1");
    const bool paid = device->Command(BpoDevice::Pay, 3.00);
    cut.join();
    CHECK(!paid && device->Error() == 17 && emu.Status() == "S04", "L3-ssi-off: зв'язку немає -> 17, термінал операцію ще веде");
    const auto verdict = [&] { return Str(Summary(*device, "off-1"), "verdict"); };
    CHECK(device->Disconnect() && verdict() == "pending", "L3-ssi-off: Отключить, доля «очікує»");

    emu.SetOnline(true);
    emu.SetError("GetMerchantListDetailed", "E06");
    std::string text;
    const bool reopened = device->Connect();
    const long code = device->Error(&text);
    CHECK(emu.Status() == "S04" && !reopened && code == 2 && text.find("Термінал зайнятий") != std::string::npos,
          "L3-ssi-off: Подключить під час операції, E06 -> 2, «Термінал зайнятий»");
    CHECK(verdict() == "pending", "L3-ssi-off: після відмови доля далі «очікує»");
    emu.SetError("GetMerchantListDetailed", "");
    CHECK(WaitFor(60000, [&] { return emu.Status() == "S00"; }), "L3-ssi-off: операція на терміналі скінчилась");
    CHECK(device->Connect(), "L3-ssi-off: наступний Подключить");
    CHECK(WaitFor(15000, [&] { return verdict() != "pending"; }) && verdict() == "approved" && emu.Count("Purchase") == 1,
          "L3-ssi-off: долю з'ясовано, approved; оплата на дроті одна");
}

/// Термінал зник назавжди -> 17 після 60 с. Час справжній, тож сценарій один на обидва класи.
static void TestSsiTerminalGone(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    SsiTerminalEmulator emu;
    CHECK(emu.Start(), "L3-ssi-gone: емулятор стартував");
    emu.SetOutcome(SsiTerminalEmulator::Outcome::StayInBank);
    const auto device = SsiDevice(create, destroy, 3004, emu.Port());
    CHECK(device->Created() && device->Connect(), "L3-ssi-gone: Подключить");
    if (!device->Created()) return;
    std::thread cut([&] {
        WaitFor(10000, [&] { return emu.Status() == "S04"; });
        emu.SetOnline(false);
    });
    device->SetRequestId("gone-1");
    BpoDevice::Slots slots;
    const bool paid = device->Command(BpoDevice::Pay, 9.00, slots);
    cut.join();
    CHECK(!paid && device->Error() == 17, "L3-ssi-gone: термінал зник -> Ложь, 17");
    CHECK(slots.invoice.empty() && slots.rrn.empty() && slots.auth.empty() && slots.slip.empty(),
          "L3-ssi-gone: OUT-параметри порожні");
    const json s = Summary(*device, "gone-1");
    CHECK(Str(s, "verdict") == "pending" && Str(s, "requestId") == "gone-1"
              && Str(s.value("diagnostic", json::object()), "reason") == "DISCONNECTED",
          ("L3-ssi-gone: підсумок - «очікує», DISCONNECTED, наш ідентифікатор: " + s.dump()).c_str());
    CHECK(device->Error() == 17, "L3-ssi-gone: підсумок не чіпає ПолучитьОшибку");
}

/// ПриватБанк: Отключить у паузі перепідключення звільняє термінал для іншої каси (#138).
static void TestPrivatDisconnectAfterDrop(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    std::atomic<bool> busy{ true };   // доки термінал зайнятий, долі не з'ясувати й після перепідключення
    TerminalEmulator emu;
    const auto fixed = [&](const char* method, const char* reply) {
        emu.OnRequest(method, [reply](const json&) { return std::string(reply); });
    };
    fixed("PingDevice", R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})");
    fixed("GetReceiptInfo", R"({"method":"GetReceiptInfo","params":{"responseCode":"0000","invoiceNumber":"88","rrn":"555999000","amount":"3.00"},"error":false})");
    emu.OnRequest("ServiceMessage", [&busy](const json& q) -> std::string {
        const std::string type = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (type == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (type == "getLastStatMsgCode")
            return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":")"
                 + std::string(busy ? "10" : "0") + R"("},"error":false})";
        return "";
    });
    std::atomic<int> dropped{ 0 };    // з'єднань було на мить обриву
    emu.OnRequest("Purchase", [&](const json&) -> std::string {
        dropped = emu.Connections();
        emu.DropConnection();
        return "";
    });
    CHECK(emu.Start(), "L3-drop: емулятор ПриватБанку стартував");
    const int port = emu.Port();

    BpoDevice d(create, destroy, L"ECRPrivatBPO3004", 3004);
    CHECK(d.Created(), "L3-drop: компонента створена");
    if (!d.Created()) return;
    d.Set("EquipmentType", "ЭквайринговыйТерминал");
    d.Set("TransportKind", "tcp");
    d.Set("Host", "127.0.0.1");
    d.SetNumber("Port", port);
    CHECK(d.Connect(), "L3-drop: Подключить");

    // Термінал на місці, розірвано лише зв'язок: супервізор повернувся б за секунду. Отключить іде саме в цю паузу.
    d.SetRequestId("drop-1");
    CHECK(!d.Command(BpoDevice::Pay, 3.00) && d.Error() == 17, "L3-drop: обрив під час оплати -> 17");
    // Нового з'єднання після обриву ще немає - це й є пауза. Її могли проспати на завантаженій машині: тоді обрив
    // повторюємо, доля лишається «очікує».
    for (int i = 0; i < 5 && emu.Connections() != dropped; ++i) {
        dropped = emu.Connections();
        emu.DropConnection();
        Sleep(200);   // щоб обрив побачила й компонента
    }
    CHECK(emu.Connections() == dropped, "L3-drop: стан - пауза перепідключення, каналу немає");
    CHECK(d.Disconnect(), "L3-drop: Отключить");
    const int connections = emu.Connections();
    Sleep(2500);   // перша спроба супервізора - за 1 с
    CHECK(emu.Connections() == connections, "L3-drop: після Отключить компонента з терміналом не з'єднується");

    BpoDevice other(create, destroy, L"ECRPrivatBPO3004", 3004);
    other.Set("EquipmentType", "ЭквайринговыйТерминал");
    other.Set("TransportKind", "tcp");
    other.Set("Host", "127.0.0.1");
    other.SetNumber("Port", port);
    CHECK(other.Connect(), "L3-drop: інша каса з'єднується з терміналом");
    CHECK(other.Disconnect() && other.Disconnect(), "L3-drop: повторний Отключить безпечний");
    busy = false;
    const auto verdict = [&] { return Str(Summary(d, "drop-1"), "verdict"); };
    CHECK(verdict() == "pending" && d.Connect() && WaitFor(10000, [&] { return verdict() == "review"; }),
          "L3-drop: Отключить не загубив операції: після Подключить її долю з'ясовано");
}

static void TestSsiAndDisconnect(GetClassObjectPtr create, DestroyObjectPtr destroy) {
    TestPrivatDisconnectAfterDrop(create, destroy);
    // Сценарії не ділять ні емулятора, ні об'єкта; хвилину й довше тривають два.
    std::thread gone([&] { TestSsiTerminalGone(create, destroy); });
    std::thread offline([&] { TestSsiReconnectDuringOperation(create, destroy); });
    TestSsiFacade(create, destroy, 3004);
    TestSsiFacade(create, destroy, 4000);
    offline.join();
    gone.join();
}
