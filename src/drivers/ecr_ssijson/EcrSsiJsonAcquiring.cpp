#include "../../core/pch.h"
#include "EcrSsiJsonAcquiring.h"
#include "../AcquiringFields.h"
#include "../../helpers/ServiceTools.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string_view>

/**
 * @file EcrSsiJsonAcquiring.cpp
 * @brief Параметри пристрою, вибір мерчанта й переклад операцій фасаду на драйвер SSI (спека SSI §5.4).
 */

namespace {
constexpr const char* kTag = "EcrSsiJsonAcquiring";
constexpr int kDefaultPort = 3000;

/// Рядки 1С бувають доповнені пробілами: пробіл у RRN дав би 17 після вдалого скасування, а код авторизації з самих
/// пробілів пішов би на термінал.
OriginalRef Trim(const OriginalRef& orig) {
    return { AcquiringTrim(orig.rrn), AcquiringTrim(orig.approvalCode), AcquiringTrim(orig.invoiceNumber), orig.amount,
             AcquiringTrim(orig.terminalId) };
}

std::string Get(const std::map<std::string, std::string>& params, const char* name) {
    const auto it = params.find(name);
    return it == params.end() ? std::string() : AcquiringTrim(it->second);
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
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка ") + operation + ": " + ServiceTools::Foreign(e.what()));
        return ResultEnvelope::Fail("EXCEPTION", ServiceTools::Foreign(e.what()));
    }
}

/// FNV-1a 64. Не std::hash: той різний на x86 і x64, а ИДУстройства мусить бути той самий у кожному сеансі.
constexpr std::uint64_t Fnv1a64(std::string_view bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const char c : bytes) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 0x100000001b3ull;
    }
    return hash;
}
// Відомі вектори FNV; останній - байти понад 0x7F.
static_assert(Fnv1a64("") == 0xcbf29ce484222325ull && Fnv1a64("a") == 0xaf63dc4c8601ec8cull
              && Fnv1a64("foobar") == 0x85944171f73967e8ull && Fnv1a64("\xd0\xb0") == 0x0af61807b7452c4dull);
} // namespace

ResultEnvelope EcrSsiJsonAcquiring::Open(const std::map<std::string, std::string>& params) {
    Target target;
    if (!ReadTarget(params, target))   // ціль та сама, живий зв'язок лишається
        return ResultEnvelope::Fail("BAD_INPUT",
            "IP-адреси термінала (Host) не задано, або порт (Port) не число від 1 до 65535");

    ResultEnvelope result = Guarded("Open", [&]() -> ResultEnvelope {
        drv_.SetTrace(IsTrace(Get(params, "LogLevel")));
        // Мерчант і TID попереднього підключення не переживають нового.
        drv_.SetMerchant({});
        terminalId_.clear();

        ResultEnvelope opened = drv_.Open(target.host, target.port);
        if (!opened.ok) return opened;
        ResultEnvelope listed = drv_.MerchantList();
        if (!listed.ok) return listed;

        const std::string wanted = Get(params, "MerchantId");
        const auto& merchants = listed.payload.at("merchants");
        const nlohmann::json* chosen = nullptr;
        std::string known;
        for (const auto& merchant : merchants) {
            const std::string id = merchant.value("merchantId", std::string{});
            const std::string shownId = ServiceTools::WorkAddress(id);
            const std::string name = merchant.value("merchantName", std::string{});
            if (!known.empty()) known += ", ";
            known += name.empty() ? shownId : shownId + " (" + ServiceTools::Foreign(name) + ")";
            if (wanted.empty() ? merchants.size() == 1 : id == wanted) chosen = &merchant;
        }
        if (!chosen) {
            const std::string text = merchants.empty() ? std::string("Термінал не повернув жодного мерчанта")
                : wanted.empty() ? "На терміналі кілька мерчантів, а параметр MerchantId порожній: " + known
                                 : "Мерчанта " + ServiceTools::WorkAddress(wanted) + " на терміналі немає. Є: " + known;
            NEUTRAL_REPORT_WARN(kTag, text);   // конверт з назвами мерчантів журнал ховає цілком
            return ResultEnvelope::Fail("BAD_INPUT", text);
        }
        const std::string merchantId = chosen->value("merchantId", std::string{});
        drv_.SetMerchant(merchantId);
        terminalId_ = chosen->value("terminalId", std::string{});
        // Обраний мерчант, а не параметр: порожній MerchantId і явний той самий - один пристрій.
        char hash[17];
        std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(
            Fnv1a64(EcrSsiJsonDriver::TargetKeyOf(target.host, target.port) + "|" + merchantId)));
        deviceIdentity_ = std::string("SSI-") + hash;
        return ResultEnvelope::Ok();
    });
    // Відмова на будь-якому кроці, зокрема виняток, закриває зв'язок: інакше команда старого ИДУстройства, ще чинного у
    // фасаді, пішла б на нову ціль без мерчанта.
    if (!result.ok) drv_.Close();
    return result;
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
        "<Parameter Name=\"VoidAsRefund\" Caption=\"Дозволити скасування поверненням\""
        " TypeValue=\"Boolean\" DefaultValue=\"true\""
        " Description=\"Термінал скасовує лише всю оплату, проведену на ньому самому. Решту скасувань, зокрема часткове,"
        " увімкнено - виконує повернення за кодом авторизації (зворотна транзакція), вимкнено - відхилено\"/>"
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

// Друк чека забезпечено типово; часткове скасування та інші можливості лишаються false (спека SSI §5.4.2).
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

std::string EcrSsiJsonAcquiring::DeviceIdentity() const { return deviceIdentity_; }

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
AcquiringReply EcrSsiJsonAcquiring::Void(double amount, const OriginalRef& original) {
    const OriginalRef orig = Trim(original);
    const long long kopecks = std::llround(amount * 100.0);
    if (orig.amount && kopecks > *orig.amount)
        return AcquiringRefused(ResultEnvelope::Fail("BAD_INPUT", "Сума скасування " + MoneyToString(amount)
            + " більша за суму оплати " + MoneyToString(static_cast<double>(*orig.amount) / 100.0)));

    // Команда Void суми не несе: термінал зняв би всю оплату з цим номером чека, а номер діє лише на своєму терміналі.
    // Тож невідома сума чи термінал - не рівні.
    const std::string current = AcquiringTrim(terminalId_);
    const char* const why =
        !orig.amount                                       ? "сума оплати невідома, посилання її не несе"
        : kopecks < *orig.amount                           ? "сума менша за суму оплати"
        : orig.terminalId.empty() || current.empty()       ? "термінал оплати або поточний невідомий"
        : orig.terminalId != current                       ? "оплату проведено на іншому терміналі"
        : orig.rrn.empty() || orig.invoiceNumber.empty()   ? "немає RRN або номера чека оплати" : nullptr;
    if (!why) return Guarded("Void", [&] { return drv_.Void(amount, orig); });

    // До входу в драйвер: ідентифікатор каси мусить дістатись відкатному Refund.
    if (!orig.approvalCode.empty()) return ResultEnvelope::Fail("UNSUPPORTED", why);
    return AcquiringRefused(ResultEnvelope::Fail("BAD_INPUT", "Немає коду авторизації оплати, скасувати її нічим"));
}
AcquiringReply EcrSsiJsonAcquiring::CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn) {
    // rrn - слова термінала, порівняють його з ними ж: не обрізаємо.
    return Guarded("CancelByReceipt", [&] { return drv_.CancelByReceipt(AcquiringTrim(invoiceNumber), rrn); });
}
AcquiringReply EcrSsiJsonAcquiring::DayTotals() {
    return Guarded("DayTotals", [&] { return drv_.DayTotals(); });
}
ResultEnvelope EcrSsiJsonAcquiring::Audit() {
    return Guarded("Audit", [&] { return drv_.Audit(); });
}

std::string EcrSsiJsonAcquiring::ReferenceProtocol() const { return "ssi"; }

std::optional<AcquiringReply> EcrSsiJsonAcquiring::InquireOutcomeOf(std::uint64_t generation) {
    return Guarded("InquireOutcomeOf", [&] { return drv_.InquireOutcomeOf(generation); });
}
void EcrSsiJsonAcquiring::SetRequestId(const std::string& id) { drv_.SetRequestId(id); }
