#include "../../core/pch.h"
#include "EcrPrivatJsonDriver.h"
#include "EcrJsonCodec.h"
#include "EcrPrivatJsonClassifier.h"
#include "../../transport/DeviceSession.h"
#include "../../transport/RequestTypes.h"
#include "../../transport/NullTerminatedFramer.h"
#include "../../transport/Transport_TCP.h"
#include "../../transport/Transport_COM.h"
#include "../AcquiringFields.h"
#include "../IAcquiringDriver.h"
#include "../../helpers/ServiceTools.h"
#include <algorithm>
#include <thread>
#include <cstdio>
#include <ctime>
#include <utility>

namespace {
constexpr int kHandshakeTimeoutMs = 5000;   // Ping/Identify — з запасом (Verifone 3-5с)
constexpr int kPostPingPauseMs    = 1000;   // пауза 1с після Ping (протокол §3, приклад клієнта)

// Дефолт pingTimeoutMs_ у заголовку продубльовано числом (константа живе в анонімному
// namespace цього .cpp і в .h не видима) - тримаємо їх у синхроні перевіркою компілятора.
static_assert(kHandshakeTimeoutMs == 5000, "pingTimeoutMs_ у .h ініціалізовано 5000 — оновити разом");

// Обов'язковий склад params оплати/повернення (протокол §5.1.1/§5.2.1): реальні
// термінали (Newland N950) без discount/merchantId відбивають
// запит кодом 1000 "Введіть discount" — еталонна каса ПриватБанк ці поля шле завжди.
// Дефолти НЕ перетирають значення, передані викликачем через extra. subMerchant
// свідомо НЕ додаємо: протокол дозволяє поле лише після реєстрації субмерчанта в банку.
void FillPaymentDefaults(nlohmann::json& p, bool withFacepay) {
    if (!p.contains("discount"))   p["discount"] = "";
    if (!p.contains("merchantId")) p["merchantId"] = "0";
    if (withFacepay && !p.contains("facepay")) p["facepay"] = "false";
}

// Індекс мерчанта, що йде на дріт у запиті. "0", порожнє й відсутнє - «усі мерчанти», у знімку й
// відповідності це порожній рядок (порожній MerchantIndex дає unknown, docs/architecture/ecrprivatjson.md §6.9).
std::string WireMerchantIndex(const nlohmann::json& params) {
    if (!params.is_object() || !params.contains("merchantId") || !params["merchantId"].is_string())
        return std::string{};
    const std::string v = params["merchantId"].get<std::string>();
    return v == "0" ? std::string{} : v;
}

// ISO 8601 UTC із мілісекундами. Дефолтний time_point (наміру не було) -> порожній рядок,
// щоб 1С не бачила фальшиве "1970-01-01".
std::string IsoUtc(std::chrono::system_clock::time_point tp) {
    if (tp == std::chrono::system_clock::time_point{}) return std::string{};
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()) % 1000;
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tmv{};
    gmtime_s(&tmv, &t);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec, static_cast<int>(ms.count()));
    return std::string(buf);
}

const char* LinkStateName(LinkState s) {
    switch (s) {
        case LinkState::Ready:      return "ready";
        case LinkState::Connecting: return "connecting";
        default:                    return "disconnected";
    }
}

/// responseCode з params як прийшов. Не рядок (число) - не кидаємо type_error, а беремо серіалізацію.
std::string ResponseCodeText(const nlohmann::json& params) {
    if (!params.is_object() || !params.contains("responseCode") || params["responseCode"].is_null()) return {};
    return params["responseCode"].is_string() ? params["responseCode"].get<std::string>() : params["responseCode"].dump();
}

/// Нормалізація коду: "05" == "0005", "10" == "0010"; порожній чи нечисловий - -1.
long long ResponseCodeNumber(const std::string& rc) {
    if (rc.empty() || !std::all_of(rc.begin(), rc.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) return -1;
    return rc.size() > 9 ? 999999999LL : std::stoll(rc);   // задовгі числа обрізаємо (це однаково >= 1000)
}

/// Значення поля для тексту касиру; порожньо - поля немає.
std::string FactText(const nlohmann::json& facts, const char* key) {
    if (!facts.is_object() || !facts.contains(key)) return {};
    const nlohmann::json& v = facts[key];
    if (v.is_string()) return v.get<std::string>();
    return v.is_number() ? v.dump() : std::string{};
}

std::string StringParam(const nlohmann::json& params, const char* key) {
    return params.is_object() && params.contains(key) && params[key].is_string() ? params[key].get<std::string>()
                                                                                 : std::string{};
}

// Поля протоколу в намірі: виходять у знімок як intent.rrn та intent.merchantIndex.
constexpr const char* kRrn           = "rrn";
constexpr const char* kMerchantIndex = "merchantIndex";
// Дані порту в намірі (AcquiringIntent::portData): живуть одну команду, у знімок і журнал не виходять.
constexpr const char* kParams         = "params";
constexpr const char* kTimeoutMs      = "timeoutMs";
constexpr const char* kStateSent      = "stateSent";        // подію state надіслано - отже буде й result
constexpr const char* kDesync         = "desync";           // сесія в desync одразу після відправки
constexpr const char* kPendingForTest = "pendingForTest";   // шов MarkPendingForTest: причина «доля невідома»
constexpr const char* kReceiptBefore  = "receiptBefore";    // останній відомий чек на старті операції
constexpr const char* kSessionTarget  = "sessionTarget";    // рядок підключення на старті операції

using LastReceipt = EcrPrivatJsonDriver::LastReceipt;

nlohmann::json ReceiptToJson(const LastReceipt& r) {
    return { { "state", static_cast<int>(r.state) }, { "rrn", r.rrn }, { "invoiceNumber", r.invoiceNumber } };
}

/// Знімка немає - чек невідомий: «пам'яті немає» дозволило б зарахувати чужий.
LastReceipt ReceiptFromJson(const nlohmann::json& portData) {
    LastReceipt r;
    r.state = LastReceipt::State::Unknown;
    if (!portData.is_object() || !portData.contains(kReceiptBefore)) return r;
    const nlohmann::json& j = portData[kReceiptBefore];
    return { static_cast<LastReceipt::State>(j["state"].get<int>()), StringParam(j, "rrn"), StringParam(j, "invoiceNumber") };
}

/// Чек без жодного реквізиту для порівняння - невідомий.
LastReceipt ReceiptOf(const nlohmann::json& facts) {
    LastReceipt r{ LastReceipt::State::Unknown, FactText(facts, "rrn"), FactText(facts, "invoiceNumber") };
    if (!r.rrn.empty() || !r.invoiceNumber.empty()) r.state = LastReceipt::State::Known;
    return r;
}

// ---- сума термінала (спека стандарту §5.2.4). Лише цілі копійки: похибка дробу скасувала б справжню оплату ----

enum class AmountIs { NotNamed, Requested, Other, Unparsed };

struct TerminalAmount {
    AmountIs                 is = AmountIs::NotNamed;
    std::optional<long long> kopecks;   ///< порожньо - не названо або не розібрано
    std::string              raw;       ///< для журналу й касира
};

/// Звичайний пробіл, U+00A0 і U+202F.
std::string WithoutSpaces(std::string s) {
    for (const char* space : { " ", "\xC2\xA0", "\xE2\x80\xAF" }) {
        const std::string what = space;
        for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at)) s.erase(at, what.size());
    }
    return s;
}

/// Гривні "100.50", "100,5", "350", ".50", "100." -> копійки; nullopt - нуль або не сума.
std::optional<long long> ParseKopecks(const std::string& s) {
    constexpr std::size_t kMaxDigits = 13;   // далі копійки могли б не вміститись
    const auto digits = [](const std::string& part) {
        return std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    const std::size_t separator = s.find_first_of(".,");
    std::string whole = s.substr(0, separator);
    std::string fraction = separator != std::string::npos ? s.substr(separator + 1) : std::string("0");
    if (!digits(whole) || !digits(fraction)) return std::nullopt;   // зокрема другий роздільник
    if (separator != std::string::npos && whole.empty() && fraction.empty()) return std::nullopt;
    if (fraction.size() > 2) return std::nullopt;   // "1.000" - це може бути й тисяча
    if (whole.empty()) whole = "0";
    whole.erase(0, (std::min)(whole.find_first_not_of('0'), whole.size() - 1));
    if (whole.size() > kMaxDigits) return std::nullopt;
    fraction.resize(2, '0');
    const long long kopecks = std::stoll(whole) * 100 + std::stoll(fraction);
    return kopecks != 0 ? std::optional<long long>(kopecks) : std::nullopt;
}

/// Сума рядком каси (прямий клас ECRPrivatJSON): частка копійки або запис, якого вердикт не прочитає: проведену за ним
/// оплату він назвав би незбігом. Нечисловий рядок, нуль і від'ємне судить термінал.
std::optional<ResultEnvelope> RefuseAmount(const std::string& amount) {
    std::string text = WithoutSpaces(amount);
    std::replace(text.begin(), text.end(), ',', '.');
    double value = 0.0;
    if (!TryMoneyFromString(text, value)) return std::nullopt;
    if (std::optional<ResultEnvelope> refused = AcquiringRefuseFraction(value)) return refused;
    if (!(value > 0.0) || ParseKopecks(amount)) return std::nullopt;
    return ResultEnvelope::Fail("BAD_INPUT", "Суму «" + AcquiringPrintable(amount) + "» записано не так: очікується гривні "
        "без пробілів і не більше двох знаків після роздільника, наприклад 100.50");
}

/// Збіг - лише той самий запис запитаної суми в гривнях. Здогадів немає, зокрема про копійки: сума мусить дорівнювати
/// запитаній (рішення власника 2026-12-24). Формат живого N950 виміряно на 1.00; більших сум не міряли (#60).
TerminalAmount ReadAmount(const nlohmann::json& params, const std::optional<long long>& requested) {
    TerminalAmount a;
    if (!params.is_object() || !params.contains("amount") || params["amount"].is_null()) return a;
    const nlohmann::json& value = params["amount"];
    const std::string text = value.is_string() ? value.get<std::string>()
                                               : value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    const std::string compact = WithoutSpaces(text);
    if (value.is_string() && compact.empty()) return a;

    a.raw = AcquiringPrintable(text);
    if (value.is_string() || value.is_number()) a.kopecks = ParseKopecks(compact);
    a.is = !a.kopecks               ? AmountIs::Unparsed
         : a.kopecks == requested   ? AmountIs::Requested : AmountIs::Other;
    return a;
}

/// Формат суми живого термінала видно лише звідси: кадрів через БПО журнал не пише. Даних картки тут немає.
void LogAmount(const std::string& method, const std::string& requested, const nlohmann::json& params) {
    if (!params.is_object() || params.empty()) return;
    const TerminalAmount a = ReadAmount(params, ParseKopecks(requested));
    const char* verdict = a.is == AmountIs::NotNamed  ? "не названо"
                        : a.is == AmountIs::Requested ? "збіг"
                        : a.is == AmountIs::Other     ? "інша" : "не розібрано";
    NEUTRAL_REPORT_INFO("ECRPrivatJSON", "Сума термінала: " + method + ", термінал "
                        + (a.raw.empty() ? std::string("немає") : "\"" + a.raw + "\"")
                        + ", запитана " + requested + ", висновок: " + verdict);
}

// ---- вердикт ----

std::string Hryvnias(long long kopecks) {
    const std::string rest = std::to_string(kopecks % 100);
    return std::to_string(kopecks / 100) + (rest.size() < 2 ? ".0" : ".") + rest + " грн";
}

/// Час термінала того самого вигляду, що дає AcquiringDateTime: такі рядки порівнюються як час.
std::string LocalTime(std::chrono::system_clock::time_point tp) {
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tmv{};
    localtime_s(&tmv, &t);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                  tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return std::string(buf);
}

const char* CommandWord(const AcquiringIntent& intent) { return intent.method == "Refund" ? "повернення" : "оплату"; }

/// Вирішує оператор: каса повторювати не сміє.
std::string OperatorAdvice(const AcquiringIntent& intent) {
    return std::string("; перевірте операцію на терміналі, не повторюйте ") + CommandWord(intent);
}

/// Поля результату з відповіді чи схожого чека.
void FillResult(AcquiringJudgement& j, const AcquiringIntent& intent, const nlohmann::json& facts,
                const TerminalAmount& amount) {
    j.amount = amount.kopecks;
    if (amount.is == AmountIs::Unparsed) j.amountText = amount.raw;
    j.rrn = AcquiringRrn(FactText(facts, "rrn"));
    j.invoiceNumber = AcquiringInvoiceNumber(FactText(facts, "invoiceNumber"));
    j.approvalCode = FactText(facts, "approvalCode");
    j.pan = AcquiringMaskPan(FactText(facts, "pan"));
    j.dateTime = AcquiringDateTime(FactText(facts, "date"), FactText(facts, "time"));
    j.terminalId = FactText(facts, "terminalId");
    j.merchantId = FactText(facts, "merchant");
    j.receiptText = FactText(facts, "receiptText");
    if (j.receiptText.empty()) j.receiptText = FactText(facts, "receipt");
    // Повернення й скасування (воно теж повернення) беруть лише RRN; terminalId відповіді - номер на хості, звірити його
    // нема з чим.
    if (intent.method == "Purchase" && !AcquiringTrim(j.rrn).empty()) j.reference.rrn = j.rrn;
}

void JudgeAnswer(AcquiringJudgement& j, const AcquiringIntent& intent, const ResultEnvelope& answer) {
    const bool partial = answer.code == "PARTIAL_APPROVED";
    if (answer.code != "OK" && !partial) {
        j.description = "Термінал не дав однозначної відповіді на операцію"
            + (answer.deviceCode.empty() ? std::string{} : " (код " + AcquiringPrintable(answer.deviceCode) + ")")
            + OperatorAdvice(intent);
        return;
    }
    const TerminalAmount amount = ReadAmount(answer.payload, j.requested);
    FillResult(j, intent, answer.payload, amount);
    const std::string requested = "запитано " + intent.amount + " грн";
    if (partial || amount.is != AmountIs::Requested) {
        // Не названа й не розібрана - теж незбіг. Термінал, що сам друкує чеки, за протоколом §5.1.2 може прислати лише
        // responseCode (залежить від його профілю; живцем не бачили): успіх без суми закрив би чек наосліп.
        // Код 0010 каже, що схвалено не все, тож рівна сума поруч із ним запитаної не підтверджує.
        j.otherAmountConfirmed = true;
        j.description = amount.is == AmountIs::Requested
            ? "Банк повідомив про часткове схвалення, хоч назвав повну суму: " + Hryvnias(*amount.kopecks) + OperatorAdvice(intent)
            : (partial ? "Банк схвалив операцію частково: " : "Термінал не підтвердив запитаної суми: ")
            + (amount.kopecks ? Hryvnias(*amount.kopecks)
               : amount.raw.empty() ? std::string("суму не названо") : "суму не розпізнано («" + amount.raw + "»)")
            + ", " + requested + OperatorAdvice(intent);
        return;
    }
    j.verdict = AcquiringVerdict::Approved;
    j.description = intent.method == "Refund" ? "Повернення проведено" : "Оплату схвалено";
}

/// Чим чек не схожий на операцію (спека §5.1.3, перевірки 1-4); порожньо - схожий.
std::vector<std::string> Mismatches(const AcquiringIntent& intent, const nlohmann::json& facts,
                                    const TerminalAmount& amount, const std::string& when, const LastReceipt& before) {
    std::vector<std::string> found;
    const std::string code = ResponseCodeText(facts);
    if (ResponseCodeNumber(code) != 0)
        found.push_back(code.empty() ? std::string("код чека не названо") : "код чека " + AcquiringPrintable(code));

    if (!amount.kopecks)
        found.push_back(amount.raw.empty() ? std::string("суму чека не названо")
                                           : "суму чека не розпізнано: \"" + amount.raw + "\"");
    else if (amount.is == AmountIs::Other)
        found.push_back("сума чека " + Hryvnias(*amount.kopecks) + " замість " + intent.amount + " грн");

    const std::string type = FactText(facts, "txnType");
    const bool refund = intent.method == "Refund";
    const int typeNumber = ResponseCodeNumber(type);
    // Повернення: 2 - за протоколом; 5 - N950 у відповіді на Refund (tests/data/ecr_privat/live-n950-20260829/run.jsonl),
    // хоча в переліку BPOS (docs/ECRCommXBPOS1_Protokol.md) це IdentifyCard.
    if (refund ? typeNumber != 2 && typeNumber != 5 : typeNumber != 1)
        found.push_back(type.empty() ? std::string("тип чека не названо")
                                     : "тип чека " + AcquiringPrintable(type) + (refund ? " - це не повернення" : " - це не оплата"));

    if (before.state != LastReceipt::State::None) {
        const LastReceipt now = ReceiptOf(facts);
        // Нова оплата чужого RRN мати не може: рівний RRN - чек попередньої, хоч між ними й було її повернення з іншим
        // номером. Повернення на N950 має RRN своєї оплати, тож його чек попередній, лише коли збіглось усе, що є в обох.
        // Самого номера замало, доки є RRN: нумерація після звірки може початись заново.
        const bool rrns = !before.rrn.empty() && !now.rrn.empty();
        const bool numbers = !before.invoiceNumber.empty() && !now.invoiceNumber.empty();
        const bool sameNumber = !numbers || before.invoiceNumber == now.invoiceNumber;
        if (before.state == LastReceipt::State::Unknown || (!rrns && !numbers))
            found.push_back("попередню операцію теж не з'ясовано, тож чек може бути її");
        else if (rrns ? before.rrn == now.rrn && (!refund || sameNumber) : sameNumber)
            found.push_back(refund ? "це чек попередньої операції" : "це чек попередньої оплати");
    }

    // Допуск на розбіжність годинників каси й термінала - гіпотеза до виміру (#60).
    constexpr std::chrono::minutes kClockSkew{ 5 };
    if (when.empty()) found.push_back("час чека не розпізнано");
    else if (when < LocalTime(intent.startedAt - kClockSkew)) found.push_back("чек давніший за операцію");
    return found;
}

void JudgeReceipt(AcquiringJudgement& j, const AcquiringEvidence& evidence, const std::string& merchantCheck,
                  const LastReceipt& before) {
    const AcquiringIntent& intent = evidence.intent;
    const std::string lost = "Зв'язок із терміналом обірвався. ";
    const nlohmann::json none;
    const nlohmann::json& facts = evidence.resolution ? evidence.resolution->facts : none;
    const std::string factsCode = evidence.resolution ? evidence.resolution->factsCode : std::string{};
    const TerminalAmount amount = ReadAmount(facts, j.requested);
    const bool partial = factsCode == "PARTIAL_APPROVED";
    const bool read = partial || (factsCode == "OK" && (amount.is != AmountIs::NotNamed
                                                        || ReceiptOf(facts).state == LastReceipt::State::Known));
    if (!read) {
        j.description = lost + "Чека операції термінал не віддав" + OperatorAdvice(intent);
        return;
    }

    // Реквізити чека, зокрема чужого, - лише в текст і журнал 1С: у поля йде тільки схожий.
    nlohmann::json& receipt = j.diagnostic["receipt"] = nlohmann::json::object();
    for (const char* key : { "responseCode", "amount", "txnType", "rrn", "invoiceNumber", "date", "time" })
        receipt[key] = FactText(facts, key);
    const std::string when = AcquiringDateTime(FactText(facts, "date"), FactText(facts, "time"));
    const std::string shown = AcquiringPrintable(FactText(facts, "date") + " " + FactText(facts, "time"));
    std::string time = "; час чека " + (WithoutSpaces(shown).empty() ? std::string("не названо") : shown);
    if (!when.empty() && when < LocalTime(intent.startedAt))
        time += ", це раніше за початок операції: чек може бути від попередньої оплати";

    const char* unproven = !evidence.sameTarget ? "Підключення змінено, і не доведено, що останній чек термінала від цієї операції"
        : partial ? (amount.is == AmountIs::Requested ? "Останній чек термінала - часткове схвалення, хоч названо повну суму"
                                                      : "Останній чек термінала - часткове схвалення, на іншу суму")
        : StringParam(intent.fields, kMerchantIndex).empty() || merchantCheck == "match" ? nullptr
        : merchantCheck == "mismatch" ? "Останній чек термінала належить іншому мерчанту"
                                      : "Не доведено, що останній чек термінала належить нашому мерчанту";
    if (unproven) {
        j.description = lost + unproven + time + OperatorAdvice(intent);
        return;
    }

    j.cashierMayConfirm = true;
    const std::vector<std::string> mismatches = Mismatches(intent, facts, amount, when, before);
    if (mismatches.empty()) {
        FillResult(j, intent, facts, amount);
        j.description = lost + "Останній чек термінала схожий на цю операцію: " + Hryvnias(*amount.kopecks)
            + (j.invoiceNumber.empty() ? std::string{} : ", номер чека " + j.invoiceNumber);
    } else {
        std::string list;
        for (const std::string& what : mismatches) list += (list.empty() ? "" : ", ") + what;
        j.description = lost + "Останній чек термінала не схожий на цю операцію: " + list;
    }
    j.description += time + "; перевірте операцію на терміналі, перш ніж повторювати";
}
}

EcrPrivatJsonDriver::EcrPrivatJsonDriver() : op_(*this) {}
EcrPrivatJsonDriver::~EcrPrivatJsonDriver() { Disconnect(); }

bool EcrPrivatJsonDriver::ParseConnString(const std::string& s, EcrConnParams& out) {
    if (s.rfind("tcp://", 0) == 0) {
        auto rest = s.substr(6);
        auto colon = rest.rfind(':');   // IPv6-літерали не підтримуються (LAN-термінал — IPv4)
        if (colon == std::string::npos) return false;
        out.kind = EcrConnParams::Kind::Tcp;
        out.host = rest.substr(0, colon);
        const std::string portStr = rest.substr(colon + 1);
        try {
            std::size_t pos = 0;
            out.tcpPort = std::stoi(portStr, &pos);
            if (pos != portStr.size()) return false;   // хвостове сміття ("80abc") → відхилити
        } catch (...) { return false; }
        return !out.host.empty() && out.tcpPort > 0;
    }
    if (s.rfind("COM", 0) == 0) {
        auto colon = s.find(':');
        out.kind = EcrConnParams::Kind::Com;
        out.comPort = (colon == std::string::npos) ? s : s.substr(0, colon);
        out.baud = 115200;   // дефолт; формат кадру завжди 8N1 (протокол §1), хвіст після baud ігнор
        if (colon != std::string::npos) {
            auto tail = s.substr(colon + 1);           // "115200,8,N,1"
            const std::string baudStr = tail.substr(0, tail.find(','));
            if (!baudStr.empty()) {                    // "COM3:" (порожній baud) → лишаємо дефолт
                try {
                    std::size_t pos = 0;
                    out.baud = std::stoi(baudStr, &pos);
                    if (pos != baudStr.size()) return false;   // сміття у baud → відхилити
                } catch (...) { return false; }
            }
        }
        return !out.comPort.empty();
    }
    return false;
}

std::unique_ptr<ITransport> EcrPrivatJsonDriver::MakeTransport(const EcrConnParams& p) const {
    if (transportFactory_) return transportFactory_(p);
    if (p.kind == EcrConnParams::Kind::Tcp)
        return std::make_unique<TransportTCP>(p.host, p.tcpPort);
    // COM: драйвер ЯВНО передає baud (дефолт TransportCOM = 9600), 8N1.
    return std::make_unique<TransportCOM>(p.comPort, p.baud, 8, 'N', 1.0f);
}

std::unique_ptr<DeviceSession> EcrPrivatJsonDriver::MakeSession(const EcrConnParams& p) {
    auto s = std::make_unique<DeviceSession>(MakeTransport(p),
                                             std::make_unique<NullTerminatedFramer>(),
                                             std::make_unique<EcrPrivatJsonClassifier>());
    // Колбеки — ЛИШЕ до Start() (DeviceSession: після Start — no-op+WARN).
    // deviceBusy без нашого запиту - лише пізній дубль на таймаутнутий запит (протокол §6.1);
    // інших самостійних нотифікацій протокол не документує. Логуємо, щоб wire-трасування
    // показувало, що прийшло без запиту. Вмісту не пишемо: у пізній відповіді на оплату - ім'я, строк дії й доріжка картки.
    s->SetUnsolicitedHandler([](std::vector<uint8_t> frame) {
        std::string method, msgType;
        const bool parsed = EcrJsonCodec::PeekMethod(frame, method, msgType);
        NEUTRAL_REPORT_DEBUG("ECRPrivatJSON", "Кадр без запиту: method " + (parsed ? AcquiringPrintable(method) : "не розібрано")
            + ", байтів " + std::to_string(frame.size()));
    });
    // Стан зв'язку слухає ЛИШЕ персистентна сесія - хук їй ставить Connect() (крок 3).
    // Короткоживучі hs/id його не мають: на момент їх створення session_ уже обнулено.
    s->SetConnectionStateHandler([](bool) {});
    if (traceEnabled_.load())
        s->SetWireTraceHandler([](bool tx, std::vector<uint8_t> b) {
            NEUTRAL_REPORT_TRACE("ECRPrivatJSON", std::string(tx ? "TX " : "RX ") + std::string(b.begin(), b.end()));
        });
    return s;
}

void EcrPrivatJsonDriver::GateSend() {
    std::lock_guard<std::mutex> lk(sendGateMutex_);
    auto now = std::chrono::steady_clock::now();
    auto next = lastSend_ + std::chrono::milliseconds(kSendGapMs);
    if (now < next) std::this_thread::sleep_for(next - now);
    lastSend_ = std::chrono::steady_clock::now();
}

bool EcrPrivatJsonDriver::Connect(const std::string& connString) {
    // Нова спроба — скидаємо ідентичність попереднього пристрою, щоб при невдалому
    // Identify (best-effort) Vendor()/Model() не віддавали стару ідентичність.
    vendor_.clear();
    model_.clear();
    // Непрочитаний результат переживає Подключить; у живої операції ознаку «прочитано» вже скинув Start.
    HideAsyncResultAfter({}, /*financial=*/false);
    if (!ParseConnString(connString, params_)) {
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Невірний рядок підключення: " + connString);
        return false;
    }
    closing_.store(true);
    bool opened = false;
    op_.Close([this, &opened, &connString] {
        CloseSession();
        {
            // Після CloseSession, де дочекались старого з'ясування, і до OpenSession, де стартує нове.
            std::lock_guard<std::mutex> lk(receiptMutex_);
            // Останній чек ІНШОГО термінала невідомий: порівняння з чеком попереднього нічого не доводить, а показаний
            // чек після повернення на старий термінал виглядав би новим.
            if (sessionTarget_ != connString && lastReceipt_.state == LastReceipt::State::Known)
                lastReceipt_ = { LastReceipt::State::Unknown, {}, {} };
            sessionTarget_ = connString;
        }
        // Саме ТУТ, а не після OpenSession: під closing_ хук up=true і EnsureRecoveryRunning виходять одразу,
        // і доля «очікує» лишилась би без виконавця.
        closing_.store(false);
        opened = OpenSession();
    });
    return opened;
}

bool EcrPrivatJsonDriver::OpenSession() {
    // 1) Хендшейк: коротка сесія, Ping із провідним 0x00.
    {
        auto hs = MakeSession(params_);
        if (!hs->Start()) { NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Хендшейк: не вдалося відкрити зв'язок"); return false; }
        auto ping = EcrJsonCodec::BuildRequest("PingDevice", 0, nullptr);
        GateSend();
        RequestResult r = hs->RequestPrimary(ping, kHandshakeTimeoutMs, FrameOptions{/*leadingDelimiter=*/true});
        // Busy приймаємо нарівні з Response - те саме рішення, що в EnsureReady (крок 0):
        // deviceBusy означає «термінал живий і чує нас, але зайнятий нашою ж нерозв'язаною
        // операцією», а не «зв'язку немає». Інакше ручний Отключить/Подключить під час
        // нерозв'язаної транзакції провалював би Connect цілком - тоді як автоматичний
        // реконект той самий стан обробляє правильно. Після коду 17 касир тисне
        // «перепідключити» саме в цьому стані.
        if (r.status != RequestStatus::Response && r.status != RequestStatus::Busy) {
            NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Хендшейк PingDevice не вдався");
            return false;
        }
        hs->Stop();   // дисконект (еталонна схема)
        std::this_thread::sleep_for(std::chrono::milliseconds(kPostPingPauseMs));
    }

    // 2) Identify: коротка сесія.
    {
        auto id = MakeSession(params_);
        if (!id->Start()) { NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Identify: не вдалося відкрити зв'язок"); return false; }
        auto ident = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType", "identify"}});
        GateSend();
        RequestResult r = id->RequestService(ident, kHandshakeTimeoutMs);
        if (r.status == RequestStatus::Response) {
            auto pr = EcrJsonCodec::Parse(r.frame);
            if (pr.valid && pr.params.is_object()) {
                vendor_ = pr.params.value("vendor", std::string{});
                model_  = pr.params.value("model", std::string{});
            }
        }
        id->Stop();   // дисконект
    }

    // 3) Постійний режим: сесія лишається відкритою (реконект - супервізор DeviceSession).
    session_ = MakeSession(params_);
    session_->SetConnectionStateHandler([this](bool up) {
        // Хук іде на dispatcher-потоці сесії: сигналізуємо й повертаємось, у мережу не ходимо
        // (блокуючий виклик звідси заморозив би dispatcher: він один, черга FIFO).
        if (up) { EnsureRecoveryRunning(); return; }   // TCP є -> Ping до готовності (крок 0)
        SetLinkState(LinkState::Connecting, "dropped");
    });
    // Ready ставимо ДО Start(): хендшейк-Ping пройшов секунду тому (крок 1), а хук up=true
    // після Start уже стоїть у черзі dispatcher-а. Якби Ready ставився після Start(), хук
    // побачив би Connecting і запустив би зайвий Ping рівно тоді, коли 1С після
    // Подключить одразу кличе Оплату -> CONCURRENT на першій оплаті зміни (ecrprivatjson.md §5.2).
    //
    // ⚠️ З ЯВНОЮ ЕПОХОЮ. Дефолтна 0 тут не годиться: Connect() починається з CloseSession(),
    // після якого linkEpoch_ >= 1, і SetLinkState(Ready, "") мовчки відкинувся б - Ready не
    // став би на КОЖНОМУ повторному Connect(). Між LinkEpoch() і записом хук нової сесії
    // спрацювати не може: Start() ще не викликано.
    SetLinkState(LinkState::Ready, "", LinkEpoch());
    if (!session_->Start()) {
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Постійний режим: не вдалося відкрити зв'язок");
        // Не "closed": це аварія підключення, а не прохання каси відключитись (ecrprivatjson.md §5.2).
        SetLinkState(LinkState::Disconnected, "connect_failed");
        // Stop() ПЕРЕД reset(): при opened==false Start() лишає dispatcher і
        // супервізор живими, хук уже стоїть - без Stop() хук міг би виконати EnsureRecoveryRunning()
        // над знищеною сесією (use-after-free у вікні до першої спроби реконекту).
        session_->Stop();
        // recoveryJob_.Join() ТУТ ЖЕ - для симетрії з CloseSession():
        // Stop() нічого не знає про recoveryJob_ і не приєднує його. Практично вікно перекрите
        // таймінгом супервізора (хук не встигає стартувати джоб до Stop), але це побічний ефект
        // конфігурації, а не гарантія - Join() тут прибирає залежність від таймінгу.
        recoveryJob_.Join();
        session_.reset();
        return false;
    }
    // Ручний реконект із 1С (Отключить/Подключить) при збереженому Pending: без Pending - no-op,
    // зайвого Ping не буде, бо linkState_ уже Ready.
    EnsureRecoveryRunning();
    return true;
}

bool EcrPrivatJsonDriver::StartOperation(const std::string& method, const nlohmann::json& params, int timeoutMs) {
    if (!IsFinancial(method)) {
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Асинхронно виконуються лише оплата й повернення, метод " + method);
        op_.SetRequestId({}, false);
        return false;
    }
    if (!IsConnected()) {
        op_.SetRequestId({}, false);   // відмова споживає ідентифікатор: інакше він прилип би до наступної, чужої команди
        return false;
    }
    // Скасування скидає вхід класу (у викликача), а НЕ worker: cancel одразу після Start не губиться (fix E).
    if (!op_.Start(MakeIntent(method, params, timeoutMs))) return false;
    asyncRead_.store(false);
    asyncHidden_.store(false);
    return true;
}

bool EcrPrivatJsonDriver::StartPurchase(const std::string& amount, const nlohmann::json& extra) {
    nlohmann::json p = extra.is_object() ? extra : nlohmann::json::object(); p["amount"] = amount;
    FillPaymentDefaults(p, /*withFacepay=*/true);
    return StartOperation("Purchase", p, kOperationTimeoutMs);
}

bool EcrPrivatJsonDriver::StartRefund(const std::string& amount, const std::string& rrn, const nlohmann::json& extra) {
    nlohmann::json p = extra.is_object() ? extra : nlohmann::json::object(); p["amount"] = amount; p["rrn"] = rrn;
    FillPaymentDefaults(p, /*withFacepay=*/false);
    return StartOperation("Refund", p, kOperationTimeoutMs);
}

JobState EcrPrivatJsonDriver::OperationState() const {
    const JobState s = op_.State();
    // Живу операцію видно завжди: ознаку Start скидає вже після старту потоку, а подія state може прийти раніше.
    return asyncHidden_.load() && !IsLive(s) ? JobState::Idle : s;
}

bool EcrPrivatJsonDriver::TryGetOperationResult(AcquiringReply& out) const {
    // Приховане не читаємо й у класі: прочитане там вважається відданим касі.
    if (asyncHidden_.load() || !op_.TryGetResult(out)) return false;
    asyncRead_.store(true);
    return true;
}

void EcrPrivatJsonDriver::HideAsyncResultAfter(const std::string& code, bool financial) {
    if (code == "CONCURRENT") return;
    // Непрочитаний результат ховає лише фінансова команда: його факти вже у знімку, і вона дістала їх із 17.
    if (financial || asyncRead_.load()) asyncHidden_.store(true);
}

void EcrPrivatJsonDriver::CancelOperation() { op_.Cancel(); }

void EcrPrivatJsonDriver::Disconnect() {
    closing_.store(true);      // ДО Close: хук, CaptureOutcome і WaitOutcomeBounded бачать і виходять
    op_.Close([this] { CloseSession(); });   // фінансову операцію НЕ рвемо, а чекаємо
    closing_.store(false);
}

void EcrPrivatJsonDriver::CloseSession() {
    if (session_) session_->Stop();   // усі pending -> Stopped негайно; dispatcher join-нуто,
                                      // тож нових хуків (і нових стартів джоба) більше не буде
    recoveryJob_.Join();       // швидкий: його запити вже повернули Stopped
    if (session_) {
        session_.reset();
        NEUTRAL_REPORT_INFO("ECRPrivatJSON", "Disconnect: сесію закрито");
    } else {
        // Повторний Отключить без активної сесії — легальний no-op; пишемо в лог,
        // щоб «нічого не сталося на терміналі» не виглядало як збій (2026-08-29).
        NEUTRAL_REPORT_INFO("ECRPrivatJSON", "Disconnect: сесії немає (вже відключено) — no-op");
    }
    SetLinkState(LinkState::Disconnected, "closed");   // ручний розрив - не аварія
}

bool EcrPrivatJsonDriver::IsConnected() const { return session_ && session_->IsConnected(); }
bool EcrPrivatJsonDriver::HasSession() const { return session_ != nullptr; }
std::string EcrPrivatJsonDriver::Vendor() const { return vendor_; }
std::string EcrPrivatJsonDriver::Model() const { return model_; }

bool EcrPrivatJsonDriver::IsReady() const {
    std::lock_guard<std::mutex> lk(linkMutex_);
    return linkState_ == LinkState::Ready;
}

std::uint64_t EcrPrivatJsonDriver::LinkEpoch() const {
    std::lock_guard<std::mutex> lk(linkMutex_);
    return linkEpoch_;
}

void EcrPrivatJsonDriver::SetLinkState(LinkState target, const char* reason, std::uint64_t epoch) {
    // Порядок подій "connection" (ecrprivatjson.md §6.1) = порядок переходів, остання отримана подія
    // відповідає поточному стану. Без цього лока джоб (ставить Ready, витісняється) і хук
    // (ставить Connecting, емітить одразу) можуть емітити "ready" ПІСЛЯ "connecting", хоча
    // фактичний стан УЖЕ Connecting - 1С побачила б ready останнім при живому Connecting.
    // Свідомий виняток із «жодного EmitEvent під locked-станом»: linkEmitMutex_ береться
    // ЗОВНІ linkMutex_ на ВЕСЬ виклик, EmitEvent лишається ПОЗА linkMutex_ (як і раніше), але
    // тепер ще й ПІД linkEmitMutex_. Порядок узяття - ЗАВЖДИ linkEmitMutex_ -> linkMutex_ і
    // linkEmitMutex_ -> eventMutex_ (усередині EmitEvent), НІКОЛИ навпаки: жоден обробник
    // події не кличе SetLinkState, дедлоку це не додає. НЕ прибирай цей лок - саме він і є
    // фіксом інверсії журналу подій.
    std::lock_guard<std::mutex> emitLk(linkEmitMutex_);
    {
        std::lock_guard<std::mutex> lk(linkMutex_);
        // Ping приніс Ready з епохи, яка вже мертва (сокет упав одразу після відповіді) - ігноруємо:
        // інакше Ready лишився б на мертвому сокеті, і наступний up=true його не полагодив би.
        if (target == LinkState::Ready && epoch != linkEpoch_) return;
        // linkEpoch_ - ПОКОЛІННЯ З'ЄДНАННЯ (ecrprivatjson.md §5.2):
        // росте на КОЖНОМУ записі не-Ready, ДО перевірки «той самий стан». Інкремент лише на
        // виході з Ready не годиться: в гонці «Ping відповіли, сокет упав» стан уже Connecting
        // (джоб у EnsureReady), хук вийшов би без інкременту, і Ready пройшов би guard.
        if (target != LinkState::Ready) ++linkEpoch_;
        if (linkState_ == target) return;                    // без події: стан не змінився
        linkState_ = target;
    }
    EmitEvent("connection", { {"state", LinkStateName(target)}, {"reason", reason ? reason : ""} });
}

ResultEnvelope EcrPrivatJsonDriver::MapResult(const RequestResult& r, const std::string& method) {
    switch (r.status) {
        case RequestStatus::Response: break;   // нижче
        case RequestStatus::Busy:          return ResultEnvelope::Fail("DEVICE_BUSY", "Термінал зайнятий");
        case RequestStatus::Unsupported:   return ResultEnvelope::Fail("UNSUPPORTED", "Метод не підтримується терміналом");
        case RequestStatus::Timeout:       return ResultEnvelope::Fail("TIMEOUT", "Немає відповіді термінала");
        case RequestStatus::Disconnected:  return ResultEnvelope::Fail("DISCONNECTED", "Обрив зв'язку з терміналом");
        case RequestStatus::SendFailed:    return ResultEnvelope::Fail("SEND_FAILED", "Помилка відправки");
        case RequestStatus::Stopped:       return ResultEnvelope::Fail("STOPPED", "Операцію перервано");
        case RequestStatus::Concurrent:    return ResultEnvelope::Fail("CONCURRENT", "Операція вже виконується");
        case RequestStatus::Desynchronized:return ResultEnvelope::Fail("DESYNC", "Потрібне відновлення зв'язку");
        default:                           return ResultEnvelope::Fail("UNKNOWN", "Невідомий статус");
    }
    ParsedResponse pr = EcrJsonCodec::Parse(r.frame);
    if (!pr.valid) return ResultEnvelope::Fail("BAD_RESPONSE", "Невалідна відповідь термінала");

    // Правило успіху - docs/architecture/ecrprivatjson.md §6.5. Протокол вимагає error:true при responseCode != 0000,
    // але компонента на прапорець не покладається: рішення приймається за rc, а error лише уточнює.
    // Нерядковий responseCode теж не кидає: інваріант «ok лише при rc 0/10/порожньому» лишається.
    const std::string rc = ResponseCodeText(pr.params);
    const long long rcNum = ResponseCodeNumber(rc);
    const bool rcNumeric = rcNum >= 0;
    const std::string rcText = rc.empty() ? std::string{} : " (код " + rc + ")";

    ResultEnvelope env;
    env.payload = pr.params;
    env.description = pr.errorDescription;

    // GetReceiptInfo: responseCode - код ТРАНЗАКЦІЇ, про яку питали (факт чека), а error належить самому методу.
    // Загальна таблиця тут не діє, rc лишається лише в payload.responseCode.
    if (method == "GetReceiptInfo") {
        env.ok = !pr.error;
        env.source = "terminal";
        if (env.ok) {
            env.code = "OK";
        } else {
            env.code = "TERMINAL_ERROR";
            if (rcNumeric && rcNum >= 1000) env.deviceCode = rc;   // помилка самого методу
            if (env.description.empty())
                env.description = env.deviceCode.empty() ? std::string("Помилка термінала")
                                                          : "Помилка термінала (код " + env.deviceCode + ")";
        }
        return env;
    }

    // Рядки таблиці правила успіху (ecrprivatjson.md §6.5) перевіряються згори вниз.
    env.deviceCode = rc;
    if (pr.error == false && (rc.empty() || (rcNumeric && rcNum == 0))) {
        env.ok = true; env.code = "OK"; env.source = rc.empty() ? "terminal" : "bank";
    } else if (pr.error == false && rcNumeric && rcNum == 10) {
        env.ok = true; env.code = "PARTIAL_APPROVED"; env.source = "bank";
        env.payload["partial"] = true;
        env.payload["approvedAmount"] = pr.params.contains("amount") ? pr.params["amount"] : nlohmann::json("");
    } else if (rcNumeric && rcNum == 1001) {
        env.ok = false; env.code = "CANCELLED_ON_TERMINAL"; env.source = "terminal";
        if (env.description.empty()) env.description = "Операцію скасовано на терміналі" + rcText;
    } else if (rcNumeric && rcNum >= 1000) {
        env.ok = false; env.code = "TERMINAL_ERROR"; env.source = "terminal";
        if (env.description.empty()) env.description = "Помилка термінала" + rcText;
    } else if (rcNumeric && rcNum >= 1) {
        env.ok = false; env.code = "BANK_DECLINED"; env.source = "bank";
        if (env.description.empty()) env.description = "Банк відхилив операцію" + rcText;
        if (!pr.error) {
            // Термінал порушив протокол: відмова з error:false. Прапорця error конверт не несе,
            // тож фасад відрізняє однозначну відмову від порушення лише за цим полем.
            env.payload["protocolViolation"] = true;
            NEUTRAL_REPORT_WARN("ECRPrivatJSON", "Термінал порушив протокол: error:false при відмові, метод "
                                                 + method + ", responseCode " + rc);
        }
    } else if (!pr.error) {
        // rc непорожній і нечисловий при error:false
        env.ok = false; env.code = "BAD_RESPONSE"; env.source = "component"; env.deviceCode.clear();
        if (env.description.empty()) env.description = "Невалідний код відповіді термінала: " + rc;
    } else {
        // error:true, rc порожній, нечисловий або 0
        env.ok = false; env.code = "TERMINAL_ERROR"; env.source = "terminal";
        if (env.description.empty()) env.description = "Помилка термінала" + rcText;
    }
    return env;
}

std::optional<AcquiringResolution> EcrPrivatJsonDriver::ResolutionOf(const ResultEnvelope& env, FactsOrigin origin,
                                                                     const std::string& intentAmount,
                                                                     bool terminalIdle) {
    const std::string rc = ResponseCodeText(env.payload);
    const long long rcNum = ResponseCodeNumber(rc);
    AcquiringResolution res;
    res.facts = env.payload;
    res.factsCode = env.code;
    res.terminalIdle = terminalIdle;

    if (origin == FactsOrigin::Receipt) {
        // Каса закрила б намір як невдалий за responseCode <> "0000", хоча гроші списано. Чек може бути й чужий:
        // розбір оператором безпечний в обох випадках.
        if (rcNum == 10) res.factsCode = "PARTIAL_APPROVED";
        else             res.factsOk = env.ok;
        return res;
    }

    const bool violation = env.payload.is_object() && env.payload.contains("protocolViolation");
    const bool refused = env.code == "CANCELLED_ON_TERMINAL" || env.code == "DEVICE_BUSY"
        || env.code == "UNSUPPORTED" || env.code == "CONCURRENT"
        || (env.code == "BANK_DECLINED" && !violation && rcNum != 10)
        || (env.code == "TERMINAL_ERROR" && rcNum >= 1000 && rcNum != 1008);   // 1008 - операцію вже проведено
    if (refused) return std::nullopt;

    // Термінал, що сам друкує чеки, може прислати лише responseCode: без суми каса вирішила б «не наш чек».
    res.factsOk = env.code == "OK" && rc == "0000" && !intentAmount.empty()
        && StringParam(env.payload, "amount") == intentAmount;
    return res;
}

AcquiringOutcome EcrPrivatJsonDriver::AnswerOutcome(ResultEnvelope env, const std::string& intentAmount) {
    // terminalIdle = true: термінал дав остаточну відповідь на команду.
    std::optional<AcquiringResolution> resolution =
        ResolutionOf(env, FactsOrigin::Answer, intentAmount, /*terminalIdle=*/true);
    // Команда вже на дроті, а запізніла відмова на опитування статусу приходить так само (#122): грошей вона не
    // виключає. Гейт і число - як були: розв'язки немає.
    if (!resolution && env.code == "UNSUPPORTED") return AcquiringOutcome::Known(std::move(env));
    if (!resolution) return AcquiringOutcome::Refused(std::move(env));
    return AcquiringOutcome::Known(std::move(env), std::move(resolution));
}

AcquiringJudgement EcrPrivatJsonDriver::JudgementOf(const AcquiringEvidence& evidence, const std::string& merchantCheck,
                                                    const LastReceipt& before) {
    const ResultEnvelope* answer = evidence.envelope;
    AcquiringJudgement j = AcquiringCommonJudgement(evidence);
    j.requested = ParseKopecks(evidence.intent.amount);
    if (answer) {
        j.diagnostic["code"] = answer->code;
        if (!answer->deviceCode.empty()) j.diagnostic["deviceCode"] = answer->deviceCode;
    }
    if (evidence.resolution) j.diagnostic["factsCode"] = evidence.resolution->factsCode;
    j.diagnostic["merchantCheck"] = merchantCheck;

    if (j.verdict == AcquiringVerdict::Pending)
        j.description = "Результат операції ще з'ясовується" + OperatorAdvice(evidence.intent);
    else if (j.verdict == AcquiringVerdict::Rejected)
        j.description = answer ? answer->description : std::string{};
    else if (answer)
        JudgeAnswer(j, evidence.intent, *answer);
    else
        JudgeReceipt(j, evidence, merchantCheck, before);
    return j;
}

int EcrPrivatJsonDriver::LastStatus() const { return lastStatus_.load(); }

void EcrPrivatJsonDriver::SetEventHandler(EventHandler h) {
    std::lock_guard<std::mutex> lk(eventMutex_);
    eventHandler_ = std::move(h);
}

void EcrPrivatJsonDriver::EmitEvent(const std::string& event, const nlohmann::json& data) {
    EventHandler h;
    { std::lock_guard<std::mutex> lk(eventMutex_); h = eventHandler_; }   // копія під локом
    if (!h) return;   // події вимкнено (за замовчуванням) → нічого не робимо
    // Виклик ПОЗА локом (PostExternalEvent у фасаді бере свій м'ютекс). UTF-8 JSON без винятків.
    h(event, data.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

std::string EcrPrivatJsonDriver::StatusText(int code) {
    switch (code) {
        case 0:  return "Готово / очікування";
        case 1:  return "Картку зчитано";
        case 2:  return "Використано чіп-картку";
        case 3:  return "Авторизація на хості...";
        case 4:  return "Очікування дій касира";
        case 5:  return "Друк чека";
        case 6:  return "Введіть PIN-код";
        case 7:  return "Картку вилучено";
        case 8:  return "Оберіть застосунок картки";
        case 9:  return "Вставте / піднесіть картку";
        case 10: return "Виконується...";
        case 11: return "Коригування транзакції";
        default: return "Статус " + std::to_string(code);
    }
}

void EcrPrivatJsonDriver::RequestInterrupt() { op_.Cancel(); }

void EcrPrivatJsonDriver::PollerLoop(std::atomic<bool>& stop, const AcquiringContext& ctx) {
    bool interruptSent = false;
    bool failureLogged = false;
    const auto logFailure = [&failureLogged](const char* what) {
        if (std::exchange(failureLogged, true)) return;   // раз на операцію: опитування йде двічі на секунду
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", std::string("Збій опитування статусу термінала: ") + what);
    };
    while (!stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kPollIntervalMs));
        if (stop.load() || !session_) break;
        // Виняток, що вийшов із потоку, - це std::terminate: процес 1С упав би посеред оплати.
        try {
            // Скасування: раз надсилаємо interrupt на service-доріжці; фінальну 1001 ловить потік операції.
            if (!interruptSent && ctx.CancelRequested()) {
                auto intr = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType", "interrupt"}});
                GateSend();
                session_->RequestService(intr, kServiceTimeoutMs);
                interruptSent = true;
            }
            int code = -1;
            if (PollStatusOnce(code) == RequestStatus::Response && code >= 0) {
                if (code != lastStatus_.exchange(code))   // статус змінився -> подія в 1С
                    EmitEvent("status", { {"code", code}, {"text", StatusText(code)}, {"state", "Running"} });
            }
        } catch (const std::exception& e) {
            logFailure(e.what());
        } catch (...) {
            logFailure("невідомий виняток");
        }
    }
}

AcquiringReply EcrPrivatJsonDriver::Execute(const std::string& method,
                                            const nlohmann::json& params, int timeoutMs) {
    const bool financial = IsFinancial(method);
    AcquiringReply env = financial
        ? op_.Run(MakeIntent(method, params, timeoutMs))
        // Без тексту гейта: Сверка, ХОтчет і Withdrawal під невідомою долею оплати дозволені.
        : op_.RunPlain([&](const AcquiringContext& ctx) { return RunPlainCommand(method, params, timeoutMs, ctx); });
    HideAsyncResultAfter(env.code, financial);
    return env;
}

AcquiringIntent EcrPrivatJsonDriver::MakeIntent(const std::string& method, const nlohmann::json& params, int timeoutMs) {
    AcquiringIntent intent;
    intent.method   = method;
    intent.amount   = StringParam(params, "amount");
    intent.fields   = { { kRrn, StringParam(params, "rrn") }, { kMerchantIndex, WireMerchantIndex(params) } };
    intent.portData = { { kParams, params }, { kTimeoutMs, timeoutMs } };
    return intent;
}

std::optional<ResultEnvelope> EcrPrivatJsonDriver::RefuseByLink() {
    // Різні стани - різні коди, саме в цій послідовності (ecrprivatjson.md §6.5). Гейт із 17 - раніше за обидва,
    // його тримає клас: при незавершеному намірі касир має бачити 17 із поясненням.
    // !IsReady() без IsConnected() перед ним перекрив би NOT_CONNECTED для всіх викликів
    // до Connect() і після Отключить - каса чекала б реконекту, якого нікому робити.
    if (!IsConnected()) return ResultEnvelope::Fail("NOT_CONNECTED", "Термінал не підключено");
    if (!IsReady()) {
        // Самозцілення Connecting без виконавця (docs/architecture/ecrprivatjson.md §6.8): Connecting, поставлений
        // запізно (таймаут Withdrawal після того, як джоб уже поставив Ready і вийшов), сам себе не
        // лікує - хук up уже відпрацював, а EnsureRecoveryRunning у потоці операції відбився, поки
        // джоб ще був Running. Виклик ідемпотентний: якщо джоб іде, нічого не робить.
        EnsureRecoveryRunning();
        return ResultEnvelope::Fail("RECONNECTING", "Зв'язок з терміналом відновлюється, повторіть за мить");
    }
    return std::nullopt;
}

RequestResult EcrPrivatJsonDriver::Exchange(const std::string& method, const nlohmann::json& params, int timeoutMs,
                                            const AcquiringContext& ctx, const std::function<void()>& onWire) {
    lastStatus_.store(-1);
    EmitEvent("state", { {"state", "Running"}, {"method", method} });   // старт операції → у 1С
    auto req = EcrJsonCodec::BuildRequest(method, 0, params.is_null() ? nlohmann::json(nullptr) : params);

    RequestResult r;
    {
        // RAII-джойнер (fix D): poller зупиняється й join-иться ДО desync-recovery і навіть
        // при винятку з RequestPrimary — service-доріжка вільна, std::terminate не станеться.
        std::atomic<bool> pollerStop{ false };
        std::thread poller([this, &pollerStop, &ctx] { PollerLoop(pollerStop, ctx); });
        struct PollerJoin {
            std::atomic<bool>& stop; std::thread& th;
            ~PollerJoin() { stop.store(true); if (th.joinable()) th.join(); }
        } pj{ pollerStop, poller };

        GateSend();
        if (onWire) onWire();
        r = session_->RequestPrimary(req, timeoutMs);
    }   // poller зупинено+join тут
    return r;
}

void EcrPrivatJsonDriver::EmitResult(const ResultEnvelope& env) {
    // Завершення операції → у 1С (фінальний результат: approved/declined/помилка).
    EmitEvent("result", { {"ok", env.ok}, {"code", env.code}, {"description", env.description},
                          {"deviceCode", env.deviceCode}, {"source", env.source},
                          {"state", env.ok ? "Done" : "Error"}, {"payload", env.payload} });
}

ResultEnvelope EcrPrivatJsonDriver::RunPlainCommand(const std::string& method, const nlohmann::json& params,
                                                    int timeoutMs, const AcquiringContext& ctx) {
    if (std::optional<ResultEnvelope> refused = RefuseByLink()) return std::move(*refused);
    // Скасування дає власний чек, тож останній чек термінала міняє й воно.
    const bool withdrawal = method == "Withdrawal";
    const LastReceipt before = CurrentReceipt();
    const RequestResult r = Exchange(method, params, timeoutMs, ctx, [&] { if (withdrawal) ForgetReceipt(); });
    const bool desync = session_ && session_->IsDesynchronized();

    // Withdrawal поза IsFinancial (docs/architecture/ecrprivatjson.md §6.8), але вікно desync після
    // нього закривається так само, як у Perform: після Timeout супервізор рве й
    // перевідкриває сесію, чесний стан - Connecting. EnsureRecoveryRunning ОДРАЗУ: Connecting,
    // поставлений тут запізно (джоб уже поставив Ready від Ping і вийшов), інакше лишився б без
    // виконавця. Без pending джоб відновлює лише готовність, з'ясування долі не запускає. Стоїть
    // тут, а не в обгортці Withdrawal(), щоб Execute("Withdrawal", ...) ішов тим самим шляхом.
    // ⚠️ Навмисно НЕ покрито тестом, але рядки не мертві: вікно між поверненням DoRequest
    // (Timeout ставить desync і будить супервізор в DeviceSession::DoRequest) і захопленням m_
    // супервізором (connected_ = false в DeviceSession::ReconnectLoop) тестом не відтворюється.
    // Вимір: 30 прогонів мутації (без SetLinkState), 0 червоних - Purchase щоразу отримувала
    // NOT_CONNECTED (#35). Без цього фіксу Purchase, що влізла у вікно, стала б pending.
    if (method == "Withdrawal" && (r.status == RequestStatus::Timeout || desync)) {
        SetLinkState(LinkState::Connecting, "timeout");
        EnsureRecoveryRunning();
    }
    // ⚠️ Гроші: desync без відповіді на Withdrawal - доля скасування НЕВІДОМА, навіть якщо статус
    // однозначний на вигляд. methodNotImplemented при обох pending (poller getLastStatMsgCode іде
    // під час будь-якої операції) класифікатор віддає як RejectBoth: primary отримує Unsupported,
    // хоча кадр міг відхиляти лише poller, а Withdrawal уже був на дроті. UNSUPPORTED тут фасад
    // прочитав би як «скасування однозначно не пройшло» (23, «X списано»), а чесне - 24
    // (docs/architecture/bpo-contract.md §4.3). Однозначний RejectPrimary desync не ставить і
    // лишається UNSUPPORTED.
    ResultEnvelope env = method == "Withdrawal" && desync && r.status != RequestStatus::Response
        ? ResultEnvelope::Fail("DESYNC", "Потрібне відновлення зв'язку; доля скасування невідома")
        : MapResult(r, method);
    if (withdrawal) RememberAnswer(env, before);
    EmitResult(env);
    return env;
}

// ---- порт класу операції ----

std::string EcrPrivatJsonDriver::TargetKey() {
    std::lock_guard<std::mutex> lk(merchantMutex_);
    return targetKey_;
}

AcquiringOutcome EcrPrivatJsonDriver::Perform(AcquiringIntent& intent, AcquiringContext& ctx) {
    const LastReceipt before = CurrentReceipt();
    intent.portData[kReceiptBefore] = ReceiptToJson(before);
    {
        std::lock_guard<std::mutex> lk(receiptMutex_);
        intent.portData[kSessionTarget] = sessionTarget_;
    }
    if (intent.portData.contains(kPendingForTest))
        return AcquiringOutcome::Unknown(intent.portData[kPendingForTest].get<std::string>());
    if (std::optional<ResultEnvelope> refused = RefuseAmount(intent.amount)) return AcquiringOutcome::Known(std::move(*refused));
    if (std::optional<ResultEnvelope> refused = RefuseByLink()) return AcquiringOutcome::Known(std::move(*refused));

    intent.portData[kStateSent] = true;
    const RequestResult r = Exchange(intent.method, intent.portData[kParams], intent.portData[kTimeoutMs].get<int>(),
                                     ctx, [&] { ForgetReceipt(); ctx.OnWire(); });

    // Тригер «доля невідома» (ecrprivatjson.md §6.7): чотири статуси АБО desync. Порядок перевірки
    // саме такий - статус має пріоритет над desync. Busy/Unsupported/Concurrent без
    // desync - відповідь, а не обрив, і тригером не є (чи доводить вона, що гроші не рухались, - AnswerOutcome).
    const bool desync = session_ && session_->IsDesynchronized();
    const char* reason = nullptr;
    switch (r.status) {
        case RequestStatus::Timeout:      reason = "TIMEOUT";      break;
        case RequestStatus::Disconnected: reason = "DISCONNECTED"; break;
        case RequestStatus::SendFailed:   reason = "SEND_FAILED";  break;
        case RequestStatus::Stopped:      reason = "STOPPED";      break;
        default:                          reason = desync ? "DESYNC" : nullptr; break;
    }
    if (reason) {
        // Після Timeout primary супервізор DeviceSession негайно робить connected_=false і
        // Close->Open (DeviceSession::ReconnectLoop), навіть якщо TCP був живий. Отже «зв'язок є»
        // тут - гонка; чесний стан - Connecting, а знімок зробить джоб після реконекту (крок 0).
        // ДО повернення: клас записує «очікує» вже після цього, і знімок несе connecting.
        if (r.status == RequestStatus::Timeout || desync)
            SetLinkState(LinkState::Connecting, "timeout");
        intent.portData[kDesync] = desync;
        return AcquiringOutcome::Unknown(reason);
    }

    ResultEnvelope env = MapResult(r, intent.method);
    LogAmount(intent.method, intent.amount, env.payload);
    RememberAnswer(env, before);
    // Відповідність мерчанта (docs/architecture/ecrprivatjson.md §6.9): лише успішна
    // Purchase/StartPurchase. Refund джерелом не є: повернення йде за rrn, і на чужий rrn
    // протокол не каже, чий номер прийде.
    if (intent.method == "Purchase" && env.ok) {
        const std::string idx  = StringParam(intent.fields, kMerchantIndex);
        const std::string name = StringParam(env.payload, "merchant");
        // Ключ - з наміру (захоплений на старті операції), не поточний targetKey_: Open міняє його, поки
        // StartPurchase старої цілі ще допрацьовує. Навмисно без тесту: гонку не відтворити. Не "спрощувати".
        if (!idx.empty() && !name.empty()) LearnMerchant(intent.targetKey, idx, name);
    }
    return AnswerOutcome(std::move(env), intent.amount);
}

std::optional<AcquiringResolution> EcrPrivatJsonDriver::TryResolve(const AcquiringQuery&, const AcquiringContext&) {
    EnsureRecoveryRunning();   // самозцілення (ecrprivatjson.md §6.6)
    return std::nullopt;
}

void EcrPrivatJsonDriver::OnPending(std::uint64_t generation, const AcquiringIntent& intent) {
    {
        std::lock_guard<std::mutex> lk(receiptMutex_);
        resolvingTarget_ = StringParam(intent.portData, kSessionTarget);
    }
    resolving_.store(generation);   // до решти кроків: джоб, що вже йде, прочитає його після готовності
    // Шов: ні джоба, ні очікування - його кличуть і з потоку recoveryJob_.
    if (intent.portData.contains(kPendingForTest)) return;
    EnsureRecoveryRunning();
    // ПОВНИЙ критерій: «зв'язок є» = сокет живий І сесія не в desync. Друга
    // умова - не формальність: після Timeout primary супервізор негайно рве й перевідкриває
    // сесію (DeviceSession::ReconnectLoop), тож IsConnected() у цю мить - гонка. При desync
    // іде шлях (б): 17 негайно, знімок - після реконекту через хук, крок 0 (Ping), крок 1.
    // «Зараз» де-факто лишається для SendFailed без закриття транспорту: там з'єднання
    // справді живе, desync не ставиться, реконекту не буде, і хук ніколи б не спрацював.
    // Ознака - з Perform, а не зі сесії: EnsureReady знімає desync перед кожним Ping, і тут
    // уже запущений джоб дав би чекання до 8 с замість негайної відповіді.
    if (IsConnected() && !intent.portData.value(kDesync, false)) WaitOutcomeBounded(generation);
}

void EcrPrivatJsonDriver::OnAnswerReady(const AcquiringIntent& intent, const AcquiringReply& reply) {
    // Подія йде касі повз фасад, тож мусить казати про суму те саме, що й результат.
    if (intent.portData.contains(kStateSent)) EmitResult(AcquiringOutwardEnvelope(reply));
}

AcquiringJudgement EcrPrivatJsonDriver::Judge(const AcquiringEvidence& evidence) {
    // Не Describe: він читає сесію, а судити можуть і паралельно з її закриттям.
    return JudgementOf(evidence, MerchantCheckOf(evidence.intent, evidence.resolution),
                       ReceiptFromJson(evidence.intent.portData));
}

EcrPrivatJsonDriver::LastReceipt EcrPrivatJsonDriver::CurrentReceipt() const {
    std::lock_guard<std::mutex> lk(receiptMutex_);
    return lastReceipt_;
}

void EcrPrivatJsonDriver::SetReceipt(LastReceipt receipt) {
    std::lock_guard<std::mutex> lk(receiptMutex_);
    lastReceipt_ = std::move(receipt);
    ++receiptWrites_;
}

void EcrPrivatJsonDriver::ForgetReceipt() { SetReceipt({ LastReceipt::State::Unknown, {}, {} }); }

void EcrPrivatJsonDriver::RememberAnswer(const ResultEnvelope& env, const LastReceipt& before) {
    if (env.code == "OK" || env.code == "PARTIAL_APPROVED") SetReceipt(ReceiptOf(env.payload));
    else if (AnswerOutcome(env, {}).refused) SetReceipt(before);   // нового чека не було
}

AcquiringLinkInfo EcrPrivatJsonDriver::Describe(const AcquiringIntent& intent, const AcquiringResolution* resolution) {
    AcquiringLinkInfo info;
    info.channelConnected = IsConnected();
    // Стан зв'язку рядком (ecrprivatjson.md §6.7). Розрізняє те, чого channelConnected не
    // розрізняє: "connecting" - сесія жива, супервізор перевідкриває канал, касі ЧЕКАТИ;
    // "disconnected" - сесії немає (хтось викликав Отключить - конфігурація після команди
    // або каса вручну), і без Подключить з'ясування не відновиться взагалі. Значення дає
    // та сама LinkStateName, що й подія "connection", тож два джерела не розійдуться.
    info.linkState = LinkStateNameNow();
    info.merchantCheck = MerchantCheckOf(intent, resolution);
    return info;
}

// Чи факти належать нашому мерчанту. unknown - номера немає: індекс порожній, відповідність ще не поповнена за
// життя драйвера або у facts немає merchant.
std::string EcrPrivatJsonDriver::MerchantCheckOf(const AcquiringIntent& intent,
                                                 const AcquiringResolution* resolution) const {
    const std::string idx = StringParam(intent.fields, kMerchantIndex);
    const std::string factsMerchant = resolution ? StringParam(resolution->facts, "merchant") : std::string{};
    if (idx.empty() || factsMerchant.empty()) return "unknown";
    std::lock_guard<std::mutex> lk(merchantMutex_);
    const auto it = merchantNames_.find(std::make_pair(intent.targetKey, idx));
    if (it == merchantNames_.end()) return "unknown";
    return it->second == factsMerchant ? "match" : "mismatch";
}

// Тексти - для КАСИРА: штатний код 1С показує саме description (ecrprivatjson.md §6.7).
// Імен методів компоненти тут не буває. Усі варіанти містять «попередньої» (тест гейта нової оплати).
std::string EcrPrivatJsonDriver::GateText(const AcquiringIntent&, const AcquiringResolution* resolution) {
    if (!resolution)
        return IsConnected()
            ? "Доля попередньої карткової операції ще з'ясовується; зачекайте кілька секунд і повторіть"
            : "Зв'язку з терміналом немає; доля попередньої карткової операції з'ясується після підключення";
    // Чи ці дані про нашу операцію, компонента не знає: слів «схвалено», «відхилено», «завершено» тут немає.
    std::string facts;
    const std::pair<const char*, const char*> fields[] = {
        { "amount", "сума " }, { "invoiceNumber", "номер чека " }, { "responseCode", "код " } };
    for (const auto& [key, label] : fields) {
        const std::string value = FactText(resolution->facts, key);
        if (!value.empty()) facts += (facts.empty() ? "" : ", ") + std::string(label) + value;
    }
    return "Результат попередньої карткової операції касі ще не віддано. "
         + (facts.empty() ? std::string("Чек не отримано, перевірте операцію на терміналі")
                          : "Дані термінала: " + facts)
         + ". Нову команду не виконано; звірте попередню операцію, перш ніж повторювати";
}

std::string EcrPrivatJsonDriver::UnknownOutcomeText(const AcquiringIntent&, const std::string& reason,
                                                    const AcquiringResolution*) {
    // Після обриву текст той самий і тоді, коли факти вже є: це останній чек термінала, можливо чужий.
    if (!reason.empty()) return "Зв'язок із терміналом обірвався під час операції; доля невідома";
    return "Результат попередньої карткової операції каса не прочитала; звірте її дані, перш ніж повторювати";
}

void EcrPrivatJsonDriver::SleepInterruptible(int ms) {
    constexpr int kStepMs = 100;
    for (int left = ms; left > 0 && !closing_.load(); left -= kStepMs)
        std::this_thread::sleep_for(std::chrono::milliseconds(left < kStepMs ? left : kStepMs));
}

void EcrPrivatJsonDriver::EnsureRecoveryRunning() {
    if (closing_.load() || !IsConnected()) return;   // без сокета ні Ping, ні з'ясування
    const bool needReady = !IsReady();
    if (!needReady && resolving_.load() == 0) return;
    // Покоління джобу НЕ передаємо: див. коментар у RecoveryJob.
    // false = джоб уже йде; це нормальний, найчастіший результат.
    recoveryJob_.Start([this] { return RecoveryJob(); });
}

ResultEnvelope EcrPrivatJsonDriver::RecoveryJob() {
    // Крок 0: спершу термінал має підтвердити, що чує нас. Полінг статусу в тишу монополії
    // дав би хибний TERMINAL_BUSY (ecrprivatjson.md §6.6).
    if (!EnsureReady()) return ResultEnvelope::Fail("ABORTED", "Зв'язок не підтверджено");
    // Покоління читаємо ТУТ, а не беремо захоплене на СТАРТІ джоба.
    // Джоб міг стартувати з хука up=true ще ДО того, як потік операції зафіксував
    // намір (OnPending): RAII-join поллера забирає до ~3.5 с, і супервізор встигає
    // реконектитись раніше. Порівняння зі "своїм" поколінням тоді давало "намір не мій",
    // джоб виходив Ok(), а свіжий Pending лишався без виконавця - рівно той клас, під який
    // самозцілення (ecrprivatjson.md §6.6) мало закрити. З'ясовуємо намір, що існує НА МОМЕНТ ГОТОВНОСТІ.
    const std::uint64_t current = resolving_.load();
    if (current == 0) return ResultEnvelope::Ok();   // готовність відновлено, питання про долю немає
    // Захист від перезапису чужим поколінням лишається: CaptureOutcome звіряє його в циклі полінгу,
    // а клас - на записі фактів (Complete).
    return CaptureOutcome(current);
}

bool EcrPrivatJsonDriver::EnsureReady() {
    int backoff = kReconnectDelayMs;
    while (!closing_.load() && IsConnected() && !IsReady()) {
        const std::uint64_t epoch = LinkEpoch();     // епоха, в якій шлемо цей Ping
        auto ping = EcrJsonCodec::BuildRequest("PingDevice", 0, nullptr);
        RequestResult r;
        // Desync і Ping (ecrprivatjson.md §5.2): до ДВОХ спроб на ітерацію - другу БЕЗ backoff.
        // Desynchronized недосяжний після MarkSynchronized нижче; лишається лише вузьке вікно
        // RejectBoth між зняттям і відправкою (DeviceSession::OnBytes). Обмежуємо повтор ОДНИМ
        // разом (не нескінченним continue): при потоці RejectBoth
        // нескінченний continue дав би цикл Ping-ів ~10 Гц (єдиний гальмівник - GateSend, 100 мс).
        for (int attempt = 0; attempt < 2; ++attempt) {
            GateSend();
            // ПЕРЕД КОЖНИМ Ping знімаємо desync (ecrprivatjson.md §5.2): після таймауту
            // primary DoRequest відбиває будь-який primary до дроту (DeviceSession::DoRequest) - Ping
            // теж, а Timeout самого Ping ставить desync знову. Гроші тут не захищає desync, а гейт
            // нової оплати (§6.7): «очікує» вже записано, фінансові виклики отримують 17, нефінансові - 18.
            session_->MarkSynchronized();
            // Той самий Ping, що в Connect: провідний 0x00 «закриває» півкадр, що міг лишитись
            // у буфері термінала після обриву посеред передачі (протокол, процедура хендшейку).
            r = session_->RequestPrimary(ping, pingTimeoutMs_.load(),
                                         FrameOptions{ /*leadingDelimiter=*/true });
            if (r.status != RequestStatus::Desynchronized) break;
            NEUTRAL_REPORT_WARN("ECRPrivatJSON", "EnsureReady: Desynchronized після MarkSynchronized - повтор");
        }
        if (r.status == RequestStatus::Response || r.status == RequestStatus::Busy) {
            // Тестовий шов (SetBeforeReadyHookForTest): МІЖ Response і SetLinkState тест сам рве з'єднання,
            // щоб детерміновано (без гонки потоків) відтворити «epoch пішла вперед, поки Ready
            // ще не записаний». У продакшені хук не встановлюється (nullptr) - без ефекту.
            if (beforeReadyHookForTest_) beforeReadyHookForTest_();
            // Busy = живий, зайнятий нашою операцією - теж «чує нас». Ready із мертвої епохи
            // SetLinkState відкине сам.
            SetLinkState(LinkState::Ready, "", epoch);
            return IsReady();
        }
        if (r.status == RequestStatus::Disconnected || r.status == RequestStatus::Stopped)
            return false;                            // сокет упав знову - перезапустить хук
        // Timeout тут (або Desynchronized ЩЕ РАЗ після повтору вище - вкрай малоймовірно) -
        // не аварія, а очікуваний стан «термінал ще тримає стару сесію» (монополія,
        // ecrprivatjson.md §5.1), тож повторюємо з backoff без обмеження кількості циклів.
        SleepInterruptible(backoff);
        const int next = backoff * 2;
        backoff = (next > kReconnectMaxDelayMs) ? kReconnectMaxDelayMs : next;
    }
    return IsReady();
}

ResultEnvelope EcrPrivatJsonDriver::CaptureOutcome(std::uint64_t generation) {
    NEUTRAL_REPORT_WARN("ECRPrivatJSON", "З'ясування долі операції: полінг статусу термінала");
    bool idle = false;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(outcomeIdleWaitMs_.load());
    while (std::chrono::steady_clock::now() < deadline) {
        if (closing_.load()) return ResultEnvelope::Fail("ABORTED", "Відключення");
        if (resolving_.load() != generation)
            return ResultEnvelope::Fail("ABORTED", "Знімок належить іншому поколінню");
        int code = -1;
        const RequestStatus st = PollStatusOnce(code);
        if (st == RequestStatus::Disconnected || st == RequestStatus::Stopped)
            // Продовжувати на непідтвердженому з'єднанні не можна: наступний up=true
            // приведе сюди знову - через крок 0 (Ping).
            return ResultEnvelope::Fail("ABORTED", "Зв'язок обірвався під час з'ясування");
        if (st == RequestStatus::Response && code >= 0) {
            lastStatus_.store(code);
            if (code == 0) { idle = true; break; }   // термінал у спокої (ecrprivatjson.md §6.2)
        }
        SleepInterruptible(kPollIntervalMs);
    }

    // Канал відкриваємо в ОБОХ випадках: після спокою - штатно; після вичерпання ліміту -
    // бо лишити desync назавжди нікому було б зняти (гейт після віддання фактів касі не діє), а нова
    // операція чесно отримає deviceBusy/Timeout від самого термінала. Різниця видима
    // у знімку: terminalIdle і factsCode.
    if (session_) session_->MarkSynchronized();

    // До запиту чека: команда, що піде на дріт пізніше, робить його вже не останнім.
    std::uint64_t writesBefore = 0;
    bool sameTarget = false;
    {
        std::lock_guard<std::mutex> lk(receiptMutex_);
        writesBefore = receiptWrites_;
        sameTarget = !resolvingTarget_.empty() && resolvingTarget_ == sessionTarget_;
    }
    ResultEnvelope facts = idle
        ? RequestReceiptFacts(std::string{})
        : ResultEnvelope::Fail("TERMINAL_BUSY", "Термінал не звільнився за відведений час");
    if (idle && (facts.code == "DISCONNECTED" || facts.code == "STOPPED"))
        return ResultEnvelope::Fail("ABORTED", "Зв'язок обірвався під час отримання чека");

    // Обнулити - лише якщо покоління ще те саме: новий намір міг лягти, поки джоб дописує цей.
    const auto finished = [this](std::uint64_t mine) { resolving_.compare_exchange_strong(mine, 0); };
    if (!op_.Complete(generation, *ResolutionOf(facts, FactsOrigin::Receipt, {}, idle), sameTarget)) {
        finished(generation);
        return ResultEnvelope::Fail("ABORTED", "Знімок належить іншому поколінню");
    }
    // Лише після вердикту: чек, показаний касі, стає попереднім для НАСТУПНОЇ операції. Чек іншого термінала
    // цієї операції не з'ясовує, тож для нього останній чек лишається невідомим.
    {
        const LastReceipt shown = facts.ok && sameTarget ? ReceiptOf(facts.payload)
                                                         : LastReceipt{ LastReceipt::State::Unknown, {}, {} };
        std::lock_guard<std::mutex> lk(receiptMutex_);
        if (receiptWrites_ == writesBefore) {
            lastReceipt_ = shown;
            ++receiptWrites_;
        }
    }
    // Читання без «віддано»: подія - не доказ, що каса факти отримала, і гейта вона не відкриває.
    const nlohmann::json outcome = op_.PeekOutcome();
    // Єдиний слід знімка, якщо каса його не забрала, а наступний Pending затер (ecrprivatjson.md §6.6
    // крок 6). БЕЗ pan і без тексту чека. Конкатенація, без printf-стилю (AGENTS.md). Обидва часи -
    // startedAt і capturedAt - на прохання боку 1С: спільний якір із їхнім реєстром при розборі.
    {
        const nlohmann::json intent = outcome.value("intent", nlohmann::json::object());
        LogAmount(StringParam(intent, "method"), StringParam(intent, "amount"), facts.payload);
        const auto fp = [&](const char* key) { return FactText(facts.payload, key); };
        NEUTRAL_REPORT_WARN("ECRPrivatJSON",
            "Доля операції з'ясована: generation=" + std::to_string(generation)
            + " reason=" + StringParam(outcome, "reason") + " requestId=" + StringParam(intent, "requestId")
            + " intent=" + StringParam(intent, "method") + "/" + StringParam(intent, "amount")
            + " startedAt=" + StringParam(intent, "startedAt")
            + " capturedAt=" + IsoUtc(std::chrono::system_clock::now())
            + " terminalIdle=" + std::string(idle ? "true" : "false")
            + " factsOk=" + std::string(outcome.value("factsOk", false) ? "true" : "false")
            + " factsCode=" + StringParam(outcome, "factsCode")
            + " responseCode=" + fp("responseCode") + " rrn=" + fp("rrn")
            + " invoiceNumber=" + fp("invoiceNumber") + " amount=" + fp("amount")
            + " date=" + fp("date") + " time=" + fp("time"));
    }
    // Подія несе ЛИШЕ об'єкт outcome (конверт є в result і в ИсходПоследнейОперацииJSON).
    EmitEvent("outcome", outcome);
    finished(generation);   // після події: WaitOutcomeBounded прокинеться, коли outcome вже надіслано раніше за result
    // Значення НЕ читається: факти вже у знімку класу.
    return ResultEnvelope::Ok();
}

void EcrPrivatJsonDriver::WaitOutcomeBounded(std::uint64_t generation) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(outcomeSyncWaitMs_.load());
    while (std::chrono::steady_clock::now() < deadline) {
        if (closing_.load()) return;   // Disconnect у процесі - не тримати слот до кінця syncWait
        if (resolving_.load() != generation) return;   // з'ясовано
        const JobState js = recoveryJob_.State();
        if (js != JobState::Running && js != JobState::Interrupting) return;   // працювати нікому
        std::this_thread::sleep_for(std::chrono::milliseconds(kPollIntervalMs));
    }
}

ResultEnvelope EcrPrivatJsonDriver::RequestReceiptFacts(const std::string& invoiceNumber) {
    if (!session_) return ResultEnvelope::Fail("NOT_CONNECTED", "Термінал не підключено");
    // Таймаут операційний, не хендшейковий: під авторизацією на хості 5с не вистачає.
    auto req = EcrJsonCodec::BuildRequest("GetReceiptInfo", 0,
                                          nlohmann::json{{"invoiceNumber", invoiceNumber}});
    GateSend();
    RequestResult r = session_->RequestPrimary(req, kOperationTimeoutMs);
    return MapResult(r, "GetReceiptInfo");
}

// ⚠️ WHITELIST фінансових методів - на нього спираються і гейт нової оплати, і наскрізний requestId,
// і сам тригер «доля невідома». Метод драйвера, що рухає гроші й не доданий сюди, ТИХО випаде з усіх
// трьох: жодної помилки збірки, а дефект - про гроші. Це НЕ гіпотетично: протокол ПриватБанку
// вже описує фінансові методи, яких драйвер поки не реалізує - Cashback (§5.16),
// Preauthorization (§5.26), SaleCompletion (§5.27), WithdrawalPartly, ServiceRefund,
// ServicePbP/ServiceRefPbP (docs/ECR_Privat_JSON_Protokol.md). Реалізуєш будь-який - додай сюди
// й у тести тригера.
//
// СВІДОМИЙ ВІДСТУП: Withdrawal (скасування за чеком, docs/architecture/ecrprivatjson.md §6.8) реалізовано, але
// сюди НЕ додано. Механізм з'ясування долі розрахований на операцію, яку замовила 1С: intent
// будується з params.amount/params.rrn (у Withdrawal їх немає), requestId уже спожив Purchase, а
// знімок питає ОСТАННІЙ чек (RequestReceiptFacts("")), а не чек invoiceNumber. З Withdrawal тут 1С
// звіряла б факти часткової оплати зі своїм наміром, бачила б 0010 != 0000 і закривала намір як
// невиконаний, хоча гроші списано. Обрив Withdrawal повертає звичайний TIMEOUT/DISCONNECTED/
// SEND_FAILED/DESYNC; вікно desync після нього закриває окрема гілка в RunPlainCommand.
//
// Скасування (Void) протокол не має: AcquiringFacadeBase::RunVoid відкочується
// на Refund, тому збіг переліку з командами БПО
// {Sales, Refund, Void} сьогодні тримається на цьому відкаті.
bool EcrPrivatJsonDriver::IsFinancial(const std::string& method) {
    return method == "Purchase" || method == "Refund";
}

void EcrPrivatJsonDriver::SetRequestId(std::string id, bool repeated) { op_.SetRequestId(std::move(id), repeated); }

void EcrPrivatJsonDriver::SetTargetKey(std::string key) {
    std::lock_guard<std::mutex> lk(merchantMutex_);
    targetKey_ = std::move(key);
}

void EcrPrivatJsonDriver::LearnMerchant(const std::string& targetKey, const std::string& merchantIndex,
                                        const std::string& merchantName) {
    bool mismatch = false;
    std::string previous;
    {
        std::lock_guard<std::mutex> lk(merchantMutex_);
        const auto key = std::make_pair(targetKey, merchantIndex);
        auto it = merchantNames_.find(key);
        if (it == merchantNames_.end()) {
            merchantNames_[key] = merchantName;
        } else if (it->second != merchantName) {
            // Не перезаписуємо: компонента невідповідності не довіряє в жоден бік. Наступні знімки
            // дають unknown, доки наступна Purchase не дасть номер знову.
            previous = it->second;
            merchantNames_.erase(it);
            mismatch = true;
        }
    }
    if (mismatch)
        NEUTRAL_REPORT_WARN("ECRPrivatJSON", "Номер мерчанта для індексу " + merchantIndex + " змінився ("
                            + previous + " -> " + merchantName + "); відповідність скинуто");
}

void EcrPrivatJsonDriver::SetTransportFactoryForTest(TransportFactory f) { transportFactory_ = std::move(f); }

void EcrPrivatJsonDriver::SetOutcomeTimingForTest(int idleWaitMs, int syncWaitMs, int pingTimeoutMs) {
    outcomeIdleWaitMs_.store(idleWaitMs);
    outcomeSyncWaitMs_.store(syncWaitMs);
    if (pingTimeoutMs > 0) pingTimeoutMs_.store(pingTimeoutMs);
}

void EcrPrivatJsonDriver::MarkPendingForTest(const std::string& method, const std::string& amount,
                                             const std::string& reason, const std::string& merchantIndex) {
    AcquiringIntent intent = MakeIntent(method, { { "amount", amount }, { "merchantId", merchantIndex } }, 0);
    intent.portData[kPendingForTest] = reason;
    op_.Run(std::move(intent));
}

void EcrPrivatJsonDriver::SetBeforeReadyHookForTest(std::function<void()> hook) {
    beforeReadyHookForTest_ = std::move(hook);
}

void EcrPrivatJsonDriver::StopSessionForTest() { if (session_) session_->Stop(); }

void EcrPrivatJsonDriver::MarkConnectingForTest() { SetLinkState(LinkState::Connecting, "test"); }

JobState EcrPrivatJsonDriver::RecoveryJobStateForTest() const { return recoveryJob_.State(); }

const char* EcrPrivatJsonDriver::LinkStateNameNow() const {
    std::lock_guard<std::mutex> lk(linkMutex_);
    return LinkStateName(linkState_);   // вказівник на строковий літерал — час життя необмежений
}

AcquiringReply EcrPrivatJsonDriver::InquireLastOutcome() {
    // Також без наміру (тоді лише Ping): вікно «Pending без виконавця» і «Connecting без виконавця» закривається тут.
    EnsureRecoveryRunning();
    AcquiringReply env = op_.Inquire();
    // Без наміру клас полів протоколу не знає, а форма знімка однакова завжди.
    nlohmann::json& intent = env.payload["outcome"]["intent"];
    for (const char* key : { kRrn, kMerchantIndex })
        if (!intent.contains(key)) intent[key] = "";
    return env;
}

std::optional<AcquiringReply> EcrPrivatJsonDriver::InquireOutcomeOf(std::uint64_t generation) {
    EnsureRecoveryRunning();   // як в InquireLastOutcome; полів протоколу не дописуємо - намір тут є завжди
    return op_.InquireOf(generation);
}

RequestStatus EcrPrivatJsonDriver::PollStatusOnce(int& code) {
    if (!session_) return RequestStatus::Disconnected;
    auto stat = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType", "getLastStatMsgCode"}});
    GateSend();
    RequestResult s = session_->RequestService(stat, kServiceTimeoutMs);
    if (s.status != RequestStatus::Response) return s.status;
    ParsedResponse pr = EcrJsonCodec::Parse(s.frame);
    if (pr.valid && pr.params.is_object()) {
        const std::string c = FactText(pr.params, "LastStatMsgCode");   // рядок або число: value<string> на числі кидає
        if (!c.empty()) { try { code = std::stoi(c); } catch (...) {} }
    }
    return s.status;
}

AcquiringReply EcrPrivatJsonDriver::Purchase(const std::string& amount, const nlohmann::json& extra) {
    nlohmann::json p = extra.is_object() ? extra : nlohmann::json::object();
    p["amount"] = amount;
    FillPaymentDefaults(p, /*withFacepay=*/true);
    AcquiringReply env = Execute("Purchase", p, kOperationTimeoutMs);
    // Суми запиту MapResult не бачить (RequestResult має лише status і frame) - дописуємо тут (docs/architecture/ecrprivatjson.md §6.8).
    if (env.code == "PARTIAL_APPROVED" && env.payload.is_object()) env.payload["requestedAmount"] = amount;
    return env;
}

AcquiringReply EcrPrivatJsonDriver::Refund(const std::string& amount, const std::string& rrn, const nlohmann::json& extra) {
    nlohmann::json p = extra.is_object() ? extra : nlohmann::json::object();
    p["amount"] = amount; p["rrn"] = rrn;
    FillPaymentDefaults(p, /*withFacepay=*/false);
    return Execute("Refund", p, kOperationTimeoutMs);
}

AcquiringReply EcrPrivatJsonDriver::Withdrawal(const std::string& invoiceNumber) {
    // Протокол §5.3: {"method":"Withdrawal","params":{"invoiceNumber":"..."}}; відповідь розбирає MapResult.
    if (invoiceNumber.empty())
        return ResultEnvelope::Fail("BAD_INPUT", "Не задано номер чека для скасування");
    return Execute("Withdrawal", nlohmann::json{{"invoiceNumber", invoiceNumber}}, kOperationTimeoutMs);
}

ResultEnvelope EcrPrivatJsonDriver::Audit(const std::string& merchantId) {
    // §5.17: X-звіт (підсумки БЕЗ вилучення) — {merchantId}; відповідь {receipt}.
    return Execute("Audit", {{"merchantId", merchantId}}, kOperationTimeoutMs);
}

AcquiringReply EcrPrivatJsonDriver::Verify(const std::string& merchantId) {
    // §5.18: Звірка (Загальний звіт) — підсумки на хост для звірки; йде до хоста,
    // тож таймаут операційний, як у Purchase.
    return Execute("Verify", {{"merchantId", merchantId}}, kOperationTimeoutMs);
}

ResultEnvelope EcrPrivatJsonDriver::GetMaskList() {
    // Службова доріжка, а не Execute: відповідь приходить як ServiceMessage, і класифікатор
    // корелює її з активним service-запитом за msgType. Під фінансовою операцією відмовляє слот класу; доріжку може
    // тримати ще й з'ясування долі - тоді DeviceSession сам віддасть Concurrent, а не змішає кадри.
    // Порядок станів - той самий, що в RefuseByLink (NOT_CONNECTED раніше за RECONNECTING).
    ResultEnvelope env = op_.RunPlain([this](const AcquiringContext&) {
        if (!IsConnected() || !session_) return ResultEnvelope::Fail("NOT_CONNECTED", "Термінал не підключено");
        if (!IsReady()) return ResultEnvelope::Fail("RECONNECTING", "Зв'язок з терміналом відновлюється, повторіть за мить");
        auto req = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType", "getMaskList"}});
        GateSend();
        return MapResult(session_->RequestService(req, kServiceTimeoutMs));
    });
    HideAsyncResultAfter(env.code, /*financial=*/false);
    return env;
}

ResultEnvelope EcrPrivatJsonDriver::CheckConnection() {
    return Execute("CheckConnection", nlohmann::json::object(), kHandshakeTimeoutMs);
}

ResultEnvelope EcrPrivatJsonDriver::GetReceiptInfo(const std::string& invoiceNumber) {
    return Execute("GetReceiptInfo", nlohmann::json{{"invoiceNumber", invoiceNumber}}, kHandshakeTimeoutMs);
}
