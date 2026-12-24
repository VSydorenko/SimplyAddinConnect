#include "../../core/pch.h"
#include "EcrSsiJsonAcquiring.h"
#include "../../helpers/ServiceTools.h"

/**
 * @file EcrSsiJsonAcquiring.cpp
 * @brief Параметри пристрою, вибір мерчанта й переклад операцій фасаду на драйвер SSI (спека SSI §5.4).
 */

namespace {
constexpr const char* kTag = "EcrSsiJsonAcquiring";
constexpr int kDefaultPort = 3000;

/// Рядки 1С бувають доповнені пробілами: пробіл у RRN дав би 17 після вдалого скасування, а номер чека з
/// самих пробілів обійшов би UNSUPPORTED.
std::string Trim(const std::string& s) {
    const auto begin = s.find_first_not_of(" \t\r\n");
    return begin == std::string::npos ? std::string() : s.substr(begin, s.find_last_not_of(" \t\r\n") - begin + 1);
}

OriginalRef Trim(const OriginalRef& orig) {
    return { Trim(orig.rrn), Trim(orig.approvalCode), Trim(orig.invoiceNumber) };
}

std::string Get(const std::map<std::string, std::string>& params, const char* name) {
    const auto it = params.find(name);
    return it == params.end() ? std::string() : Trim(it->second);
}

struct Target {
    std::string host;
    int port = kDefaultPort;
};

/// Ті самі дефолти й нормалізація для Open і TargetKey. false - параметри непридатні.
bool ReadTarget(const std::map<std::string, std::string>& params, Target& target) {
    target.host = Get(params, "Host");
    if (target.host.empty()) return false;
    const std::string port = Get(params, "Port");
    if (port.empty()) return true;
    if (port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return false;
    target.port = std::stoi(port);
    return target.port >= 1 && target.port <= 65535;
}

bool IsTrace(std::string level) {
    for (char& c : level) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return level == "trace";
}

/// Тип - той, що повертає call: спільний ResultEnvelope мовчки відрізав би вердикт.
template <class F>
auto Guarded(const char* operation, F&& call) -> decltype(call()) {
    try { return call(); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка ") + operation + ": " + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}
} // namespace

ResultEnvelope EcrSsiJsonAcquiring::Open(const std::map<std::string, std::string>& params) {
    return Guarded("Open", [&]() -> ResultEnvelope {
        Target target;
        if (!ReadTarget(params, target))
            return ResultEnvelope::Fail("BAD_INPUT",
                "Задайте IP-адресу термінала (Host) і порт (Port) від 1 до 65535");

        drv_.SetTrace(IsTrace(Get(params, "LogLevel")));
        // Мерчант і TID попереднього підключення не переживають нового.
        drv_.SetMerchant({});
        terminalId_.clear();

        // Відмова на будь-якому кроці закриває зв'язок: інакше команда старого ИДУстройства пішла б на нову
        // ціль без мерчанта.
        const auto refuse = [this](ResultEnvelope env) { drv_.Close(); return env; };
        ResultEnvelope opened = drv_.Open(target.host, target.port);
        if (!opened.ok) return refuse(std::move(opened));
        ResultEnvelope listed = drv_.MerchantList();
        if (!listed.ok) return refuse(std::move(listed));

        const std::string wanted = Get(params, "MerchantId");
        const auto& merchants = listed.payload.at("merchants");
        const nlohmann::json* chosen = nullptr;
        std::string known;
        for (const auto& merchant : merchants) {
            const std::string id = merchant.value("merchantId", std::string{});
            const std::string name = merchant.value("merchantName", std::string{});
            if (!known.empty()) known += ", ";
            known += name.empty() ? id : id + " (" + name + ")";
            if (wanted.empty() ? merchants.size() == 1 : id == wanted) chosen = &merchant;
        }
        if (!chosen) {
            const std::string text = merchants.empty() ? std::string("Термінал не повернув жодного мерчанта")
                : wanted.empty() ? "На терміналі кілька мерчантів, задайте параметр MerchantId: " + known
                                 : "Мерчанта " + wanted + " на терміналі немає. Є: " + known;
            return refuse(ResultEnvelope::Fail("BAD_INPUT", text));
        }
        drv_.SetMerchant(chosen->value("merchantId", std::string{}));
        terminalId_ = chosen->value("terminalId", std::string{});
        return ResultEnvelope::Ok();
    });
}

void EcrSsiJsonAcquiring::Close() { drv_.Close(); }
bool EcrSsiJsonAcquiring::IsConnected() const { return drv_.IsReady(); }
bool EcrSsiJsonAcquiring::HasSomethingToClose() const { return drv_.HasSomethingToClose(); }

std::string EcrSsiJsonAcquiring::Vendor() const { return "SSI"; }
std::string EcrSsiJsonAcquiring::Model() const { return "ECR JSON"; }

std::string EcrSsiJsonAcquiring::DriverName() const {
    return "Драйвер еквайрингового термінала SSI (SimplyAddinConnect)";
}
std::string EcrSsiJsonAcquiring::DriverDescription() const {
    return "Платіжний термінал із застосунком SSI, протокол SSI ECR JSON, TCP";
}

// Формат суворий: корінь Settings, тип у TypeValue (bpo-contract.md §3.1).
std::string EcrSsiJsonAcquiring::SettingsXml() const {
    return std::string(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<Settings>"
        "<Page Caption=\"Параметри\">"
        "<Group Caption=\"Підключення\">"
        "<Parameter Name=\"Host\" Caption=\"IP-адреса термінала\" TypeValue=\"String\" DefaultValue=\"\"/>"
        "<Parameter Name=\"Port\" Caption=\"Порт\" TypeValue=\"Number\" DefaultValue=\"3000\""
        " Description=\"Типовий порт термінала - 3000\"/>"
        "</Group>"
        "<Group Caption=\"Мерчант\">"
        "<Parameter Name=\"MerchantId\" Caption=\"Ідентифікатор мерчанта\" TypeValue=\"String\" DefaultValue=\"\""
        " Description=\"Порожньо - якщо на терміналі один мерчант. Якщо кілька, підключення покаже перелік\"/>"
        "</Group>"
        "<Group Caption=\"Поведінка операцій\">"
        "<Parameter Name=\"VoidAsRefund\" Caption=\"Скасування без номера чека виконувати поверненням\""
        " TypeValue=\"Boolean\" DefaultValue=\"true\""
        " Description=\"Без номера чека термінал не скасовує. Увімкнено - скасування виконується поверненням"
        " за RRN і кодом авторизації (зворотна транзакція). Вимкнено - операція відхиляється\"/>"
        "</Group>"
        "<Group Caption=\"Журналювання\">"
        "<Parameter Name=\"LogLevel\" Caption=\"Рівень деталізації\" TypeValue=\"String\" DefaultValue=\"Info\">"
        "<ChoiceList>"
        "<Item Value=\"Error\">Лише помилки</Item>"
        "<Item Value=\"Warn\">Попередження</Item>"
        "<Item Value=\"Info\">Звичайний</Item>"
        "<Item Value=\"Debug\">Детальний</Item>"
        "<Item Value=\"Trace\">Повний, з обміном</Item>"
        "</ChoiceList>"
        "</Parameter>"
        "<Parameter Name=\"LogPath\" Caption=\"Файл журналу\" TypeValue=\"String\" DefaultValue=\"\""
        " Description=\"Порожньо - журнал не пишеться у файл\"/>"
        "</Group>"
        "</Page>"
        "</Settings>");
}

// Друк на терміналі, часткове скасування та інші можливості лишаються false (спека SSI §5.4.2).
AcquiringCapabilities EcrSsiJsonAcquiring::Capabilities() const {
    AcquiringCapabilities c;
    c.terminalId = terminalId_;
    return c;
}

// MerchantId у ключ не входить: канал той самий для всіх мерчантів.
std::string EcrSsiJsonAcquiring::TargetKey(const std::map<std::string, std::string>& params) const {
    Target target;
    return ReadTarget(params, target) ? EcrSsiJsonDriver::TargetKeyOf(target.host, target.port) : std::string();
}

ResultEnvelope EcrSsiJsonAcquiring::Probe() {
    return Guarded("Probe", [&] { return drv_.Probe(); });
}
ResultEnvelope EcrSsiJsonAcquiring::TerminalIdentity() {
    return Guarded("TerminalIdentity", [&] { return drv_.TerminalIdentity(); });
}
AcquiringReply EcrSsiJsonAcquiring::Purchase(double amount) {
    return Guarded("Purchase", [&] { return drv_.Purchase(amount); });
}
AcquiringReply EcrSsiJsonAcquiring::Refund(double amount, const OriginalRef& orig) {
    return Guarded("Refund", [&] { return drv_.Refund(amount, Trim(orig)); });
}
AcquiringReply EcrSsiJsonAcquiring::Void(double amount, const OriginalRef& orig) {
    return Guarded("Void", [&] { return drv_.Void(amount, Trim(orig)); });
}
AcquiringReply EcrSsiJsonAcquiring::CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn) {
    // rrn - слова термінала, порівняють його з ними ж: не обрізаємо.
    return Guarded("CancelByReceipt", [&] { return drv_.CancelByReceipt(Trim(invoiceNumber), rrn); });
}
AcquiringReply EcrSsiJsonAcquiring::DayTotals() {
    return Guarded("DayTotals", [&] { return drv_.DayTotals(); });
}
ResultEnvelope EcrSsiJsonAcquiring::Audit() {
    return Guarded("Audit", [&] { return drv_.Audit(); });
}

std::string EcrSsiJsonAcquiring::ReferenceProtocol() const { return "ssi"; }

bool EcrSsiJsonAcquiring::StartPurchase(double amount) { return drv_.StartPurchase(amount); }
bool EcrSsiJsonAcquiring::StartRefund(double amount, const OriginalRef& orig) {
    return drv_.StartRefund(amount, Trim(orig));
}
int EcrSsiJsonAcquiring::OperationState() const { return static_cast<int>(drv_.OperationState()); }
bool EcrSsiJsonAcquiring::TryGetOperationResult(AcquiringReply& out) const {
    return drv_.TryGetOperationResult(out);
}
int EcrSsiJsonAcquiring::LastStatus() const { return drv_.LastStatus(); }
void EcrSsiJsonAcquiring::CancelOperation() { drv_.CancelOperation(); }

std::string EcrSsiJsonAcquiring::StuckOutcomeAdvice() const {
    return drv_.LastStatus() == kSsiNeedsZReport
        ? "Перевірте операцію на терміналі, потім зробіть Z-звіт на терміналі й повторіть звірку" : std::string{};
}
AcquiringReply EcrSsiJsonAcquiring::InquireLastOutcome() {
    return Guarded("InquireLastOutcome", [&] { return drv_.InquireLastOutcome(); });
}
std::optional<AcquiringReply> EcrSsiJsonAcquiring::InquireOutcomeOf(std::uint64_t generation) {
    return Guarded("InquireOutcomeOf", [&] { return drv_.InquireOutcomeOf(generation); });
}
void EcrSsiJsonAcquiring::SetRequestId(const std::string& id, bool repeated) { drv_.SetRequestId(id, repeated); }
