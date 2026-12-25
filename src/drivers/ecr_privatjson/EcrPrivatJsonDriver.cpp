#include "../../core/pch.h"
#include "EcrPrivatJsonDriver.h"
#include "EcrJsonCodec.h"
#include "EcrPrivatHidingRules.h"
#include "EcrPrivatJsonClassifier.h"
#include "PrivatReceipt.h"
#include "../../transport/DeviceSession.h"
#include "../../transport/RequestTypes.h"
#include "../../transport/NullTerminatedFramer.h"
#include "../../transport/Transport_TCP.h"
#include "../../transport/Transport_COM.h"
#include "../AcquiringFields.h"
#include "../IAcquiringDriver.h"
#include "../../helpers/ServiceTools.h"
#include "../../platform/HidingRules.h"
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

// Індекс мерчанта, що йде на дріт у запиті. "0", порожнє й відсутнє - «усі мерчанти», у намірі й
// відповідності це порожній рядок (порожній MerchantIndex дає unknown, docs/architecture/ecrprivatjson.md §6.9).
std::string WireMerchantIndex(const nlohmann::json& params) {
    if (!params.is_object() || !params.contains("merchantId") || !params["merchantId"].is_string())
        return std::string{};
    const std::string v = params["merchantId"].get<std::string>();
    return v == "0" ? std::string{} : v;
}

// ISO 8601 UTC із мілісекундами; час не задано - порожній рядок.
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

// Поле протоколу в намірі.
constexpr const char* kMerchantIndex = "merchantIndex";
// Дані порту в намірі (AcquiringIntent::portData): живуть одну команду, у журнал не виходять.
constexpr const char* kParams         = "params";
constexpr const char* kTimeoutMs      = "timeoutMs";
constexpr const char* kDesync         = "desync";           // сесія в desync одразу після відправки
constexpr const char* kPendingForTest = "pendingForTest";   // шов MarkPendingForTest: причина «доля невідома»
constexpr const char* kReceiptBefore  = "receiptBefore";    // останній відомий чек на старті операції
constexpr const char* kSessionTarget  = "sessionTarget";    // рядок підключення на старті операції
constexpr const char* kAnswerDoubt    = "answerDoubt";      // текст: чому відповідь на оплату не вважаємо її відповіддю

constexpr const char* kStaleReason    = "STALE_ANSWER";      // «доля невідома»: прийшла відповідь на попередню оплату
constexpr const char* kUnprovenReason = "UNPROVEN_ANSWER";   // «доля невідома»: чия це відповідь, не доведено
constexpr const char* kSuperseded  = "SUPERSEDED";     // код долі: чек операції витіснила нова команда

ResultEnvelope NotConnected() { return ResultEnvelope::Fail("NOT_CONNECTED", "Термінал не підключено"); }
ResultEnvelope Reconnecting() {
    return ResultEnvelope::Fail("RECONNECTING", "Зв'язок з терміналом відновлюється");
}

/// Кадр команди на дріт не пішов: це відмова, а не невідома доля.
ResultEnvelope NotSent(RequestStatus status) {
    return status == RequestStatus::Disconnected || status == RequestStatus::Stopped ? NotConnected() : Reconnecting();
}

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

/// Сума рядком каси: частка копійки або запис, якого вердикт не прочитає: проведену за ним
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

/// Як прочитано суму термінала: сам кадр у журналі поруч, а висновку в ньому немає.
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

std::string AmountText(long long kopecks) {
    const std::string rest = std::to_string(kopecks % 100);
    return std::to_string(kopecks / 100) + (rest.size() < 2 ? ".0" : ".") + rest;
}

std::string Hryvnias(long long kopecks) { return AmountText(kopecks) + " грн"; }

/// Сума, номер чека й час для тексту: лише те, що термінал назвав і що розібрано.
std::string RecordText(const nlohmann::json& facts, const TerminalAmount& amount) {
    return AcquiringRecordText(amount.kopecks ? AmountText(*amount.kopecks) : std::string{},
                               AcquiringTrim(AcquiringInvoiceNumber(FactText(facts, "invoiceNumber"))),
                               AcquiringDateTime(FactText(facts, "date"), FactText(facts, "time")));
}

/// Той самий запис там, де вердикт - review.
std::string NamedRecord(const std::string& record) {
    return record.empty() ? std::string{} : "; запис термінала: " + record;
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

const std::string kUnproven = std::string("; ") + kAcquiringUnproven;

/// Чистий текст чека. Збій перетворення результату операції не міняє: чек порожній, причина й довжина - у журналі.
std::string SlipText(const std::string& receipt) {
    const char* fault = nullptr;
    std::string text = PrivatReceiptToText(receipt, fault);
    if (fault)
        NEUTRAL_REPORT_WARN("ECRPrivatJSON", "Чек термінала не розібрано, текст порожній: " + std::string(fault) + ", довжина "
            + std::to_string(receipt.size()));
    return text;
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
    j.receiptText = SlipText(FactText(facts, "receipt"));
    // Повернення й скасування (воно теж повернення) беруть лише RRN; terminalId відповіді - номер на хості, звірити його
    // нема з чим.
    if (intent.method == "Purchase" && !AcquiringTrim(j.rrn).empty()) j.reference.rrn = j.rrn;
}

/// Успіх без підтвердженої запитаної суми: що саме сказав термінал.
std::string OtherAmountText(const TerminalAmount& amount, bool partial, const std::string& requested) {
    if (partial && amount.is == AmountIs::Requested)
        return "Банк повідомив про часткове схвалення, хоч назвав повну суму: " + Hryvnias(*amount.kopecks);
    return (partial ? "Банк схвалив операцію частково: " : "Термінал не підтвердив запитаної суми: ")
        + (amount.kopecks ? Hryvnias(*amount.kopecks)
           : amount.raw.empty() ? std::string("суму не названо") : "суму не розпізнано («" + amount.raw + "»)")
        + ", запитано " + requested + " грн";
}

/// Чому відповідь на оплату не вважаємо її відповіддю; порожньо - такого не було.
std::string AnswerDoubt(const AcquiringIntent& intent) {
    return intent.portData.is_object() ? intent.portData.value(kAnswerDoubt, std::string{}) : std::string{};
}

void JudgeAnswer(AcquiringJudgement& j, const AcquiringIntent& intent, const ResultEnvelope& answer) {
    const bool partial = answer.code == "PARTIAL_APPROVED";
    if (answer.code != "OK" && !partial) {
        j.description = "Термінал не дав однозначної відповіді на операцію"
            + (answer.deviceCode.empty() ? std::string{} : " (код " + AcquiringPrintable(answer.deviceCode) + ")")
            + kUnproven;
        return;
    }
    const TerminalAmount amount = ReadAmount(answer.payload, j.requested);
    FillResult(j, intent, answer.payload, amount);
    const std::string record = RecordText(answer.payload, amount);
    if (partial || amount.is != AmountIs::Requested) {
        // Не названа й не розібрана - теж незбіг. Термінал, що сам друкує чеки, за протоколом §5.1.2 може прислати лише
        // responseCode (залежить від його профілю; живцем не бачили): успіх без суми закрив би чек наосліп.
        // Код 0010 каже, що схвалено не все, тож рівна сума поруч із ним запитаної не підтверджує.
        j.otherAmountConfirmed = true;
        j.description = OtherAmountText(amount, partial, intent.amount) + NamedRecord(record);
        return;
    }
    j.verdict = AcquiringVerdict::Approved;
    j.description = intent.method == "Refund" ? "Повернення проведено" : "Оплату схвалено";
    if (!record.empty()) j.description += ": " + record;
}

struct ReceiptDoubts {
    std::vector<std::string> mismatches;               ///< чим чек не схожий на операцію
    bool                     previousUnknown = false;  ///< чек може бути попередньої операції: її чека компонента не знає
};

/// Перевірки 1-4 (спека §5.1.3).
ReceiptDoubts DoubtsOf(const AcquiringIntent& intent, const nlohmann::json& facts,
                       const TerminalAmount& amount, const std::string& when, const LastReceipt& before) {
    ReceiptDoubts doubts;
    std::vector<std::string>& found = doubts.mismatches;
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
            doubts.previousUnknown = true;
        else if (rrns ? before.rrn == now.rrn && (!refund || sameNumber) : sameNumber)
            found.push_back(refund ? "це чек попередньої операції" : "це чек попередньої оплати");
    }

    // Допуск на розбіжність годинників каси й термінала - гіпотеза до виміру (#60).
    constexpr std::chrono::minutes kClockSkew{ 5 };
    if (when.empty()) found.push_back("час чека не розпізнано");
    else if (when < LocalTime(intent.startedAt - kClockSkew)) found.push_back("чек давніший за операцію");
    return doubts;
}

void JudgeReceipt(AcquiringJudgement& j, const AcquiringEvidence& evidence, const std::string& merchantCheck,
                  const LastReceipt& before) {
    const AcquiringIntent& intent = evidence.intent;
    const std::string doubt = AnswerDoubt(intent);
    const std::string lost = doubt.empty() ? std::string("Зв'язок із терміналом обірвався. ") : doubt + ". ";
    const nlohmann::json none;
    const nlohmann::json& facts = evidence.resolution ? evidence.resolution->facts : none;
    const std::string factsCode = evidence.resolution ? evidence.resolution->factsCode : std::string{};
    if (factsCode == kSuperseded) {
        j.description = lost + "Після операції на термінал надіслано іншу команду, тож чека цієї операції вже не дізнатись"
            + kUnproven;
        return;
    }
    const TerminalAmount amount = ReadAmount(facts, j.requested);
    const bool partial = factsCode == "PARTIAL_APPROVED";
    const bool read = partial || (factsCode == "OK" && (amount.is != AmountIs::NotNamed
                                                        || ReceiptOf(facts).state == LastReceipt::State::Known));
    if (!read) {
        j.description = lost + "Чека операції термінал не віддав" + kUnproven;
        return;
    }

    // Реквізити чека, зокрема чужого, - лише в текст і журнал 1С: у поля йде тільки схожий.
    nlohmann::json& receipt = j.diagnostic["receipt"] = nlohmann::json::object();
    for (const char* key : { "responseCode", "amount", "txnType", "rrn", "invoiceNumber", "date", "time" })
        receipt[key] = FactText(facts, key);
    const std::string when = AcquiringDateTime(FactText(facts, "date"), FactText(facts, "time"));
    const std::string shown = AcquiringPrintable(FactText(facts, "date") + " " + FactText(facts, "time"));
    const std::string record = RecordText(facts, amount);
    std::string time;
    if (when.empty()) time = "; час чека " + (WithoutSpaces(shown).empty() ? std::string("не названо") : shown);
    else if (when < LocalTime(intent.startedAt))
        time = "; час чека раніший за початок операції: чек може бути від попередньої оплати";

    const char* unproven = !evidence.sameTarget ? "Підключення змінено, і не доведено, що останній чек термінала від цієї операції"
        : partial ? (amount.is == AmountIs::Requested ? "Останній чек термінала - часткове схвалення, хоч названо повну суму"
                                                      : "Останній чек термінала - часткове схвалення, на іншу суму")
        : StringParam(intent.fields, kMerchantIndex).empty() || merchantCheck == "match" ? nullptr
        : merchantCheck == "mismatch" ? "Останній чек термінала належить іншому мерчанту"
                                      : "Не доведено, що останній чек термінала належить нашому мерчанту";
    if (unproven) {
        j.description = lost + unproven + NamedRecord(record) + time + kUnproven;
        return;
    }

    const ReceiptDoubts doubts = DoubtsOf(intent, facts, amount, when, before);
    const char* const kPrevious = "попередню операцію теж не з'ясовано, тож чек може бути її";
    if (doubts.mismatches.empty()) {
        FillResult(j, intent, facts, amount);
        j.description = lost + "Останній чек термінала схожий на цю операцію: " + record
            + (doubts.previousUnknown ? std::string("; ") + kPrevious : std::string{});
    } else {
        std::string list;
        for (const std::string& what : doubts.mismatches) list += (list.empty() ? "" : ", ") + what;
        if (doubts.previousUnknown) list += std::string(", ") + kPrevious;
        j.description = lost + "Останній чек термінала не схожий на цю операцію: " + list + NamedRecord(record);
    }
    j.description += time + kUnproven;
}

std::string RequestMethod(const std::vector<uint8_t>& payload) {
    std::string method, msgType;
    EcrJsonCodec::PeekMethod(payload, method, msgType);
    return method;
}
}

EcrPrivatJsonDriver::EcrPrivatJsonDriver(unsigned journalObject)
    : exchange_(journalObject, { EcrPrivatHiding::Frames(), &RequestMethod }), op_(*this) {}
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
    // Кадрів без запиту не слухаємо: deviceBusy без нашого запиту - лише пізній дубль на таймаутнутий запит (протокол
    // §6.1), інших самостійних нотифікацій протокол не документує. У журналі такий кадр є.
    s->SetExchangeHandler(exchange_.ForSession(p.kind == EcrConnParams::Kind::Tcp
        ? ExchangeFields::Address(Hiding::Device::Address(), p.host, p.tcpPort)
        : ExchangeFields::Address(Hiding::Device::ComPort(), p.comPort)));
    // Стан зв'язку слухає ЛИШЕ персистентна сесія - хук їй ставить Connect() (крок 3).
    // Короткоживучі hs/id його не мають: на момент їх створення session_ уже обнулено.
    s->SetConnectionStateHandler([](bool) {});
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
    if (!ParseConnString(connString, params_)) {
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Невірний рядок підключення: " + ServiceTools::WorkAddress(connString));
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
            if (sessionTarget_ != connString) {
                if (lastReceipt_.state == LastReceipt::State::Known) lastReceipt_ = { LastReceipt::State::Unknown, {}, {} };
            }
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
        // Busy приймаємо нарівні з Response - те саме рішення, що в EnsureReady:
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
        if (up) { EnsureRecoveryRunning(); return; }   // TCP є -> Ping до готовності
        SetLinkState(LinkState::Connecting);
    });
    // Ready ставимо ДО Start(): хендшейк-Ping пройшов секунду тому (крок 1), а хук up=true
    // після Start уже стоїть у черзі dispatcher-а. Якби Ready ставився після Start(), хук
    // побачив би Connecting і запустив би зайвий Ping рівно тоді, коли 1С після
    // Подключить одразу кличе Оплату -> CONCURRENT на першій оплаті зміни (ecrprivatjson.md §5.2).
    //
    // ⚠️ З ЯВНОЮ ЕПОХОЮ. Дефолтна 0 тут не годиться: Connect() починається з CloseSession(),
    // після якого linkEpoch_ >= 1, і SetLinkState(Ready) мовчки відкинувся б - Ready не
    // став би на КОЖНОМУ повторному Connect(). Між LinkEpoch() і записом хук нової сесії
    // спрацювати не може: Start() ще не викликано.
    SetLinkState(LinkState::Ready, LinkEpoch());
    if (!session_->Start()) {
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", "Постійний режим: не вдалося відкрити зв'язок");
        SetLinkState(LinkState::Disconnected);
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
    {
        std::lock_guard<std::mutex> lk(laneMutex_);
        inquirySince_ = std::chrono::steady_clock::now();
    }
    // Ручний реконект із 1С (Отключить/Подключить), коли долю не з'ясовано або відповіді не дочекались: інакше - no-op,
    // зайвого Ping не буде, бо linkState_ уже Ready.
    EnsureRecoveryRunning();
    return true;
}

void EcrPrivatJsonDriver::Disconnect() {
    closing_.store(true);      // ДО Close: хук, recoveryJob_ і чекання бачать і виходять
    op_.Close([this] { CloseSession(); });   // фінансову операцію НЕ рвемо, а чекаємо
    closing_.store(false);
    exchange_.Flush();   // не в CloseSession: нею йде й Connect, а повільний диск підключення не затримує
}

void EcrPrivatJsonDriver::CloseSession() {
    if (session_) session_->Stop();   // усі pending -> Stopped негайно; dispatcher join-нуто,
                                      // тож нових хуків (і нових стартів джоба) більше не буде
    recoveryJob_.Join();       // швидкий: його запити вже повернули Stopped
    if (session_) {
        session_.reset();
    } else {
        // Повторний Отключить без активної сесії — легальний no-op; пишемо в лог,
        // щоб «нічого не сталося на терміналі» не виглядало як збій (2026-08-29).
        NEUTRAL_REPORT_INFO("ECRPrivatJSON", "Disconnect: сесії немає (вже відключено) — no-op");
    }
    SetLinkState(LinkState::Disconnected);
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

void EcrPrivatJsonDriver::SetLinkState(LinkState target, std::uint64_t epoch) {
    std::lock_guard<std::mutex> lk(linkMutex_);
    // Ping приніс Ready з епохи, яка вже мертва (сокет упав одразу після відповіді) - ігноруємо:
    // інакше Ready лишився б на мертвому сокеті, і наступний up=true його не полагодив би.
    if (target == LinkState::Ready && epoch != linkEpoch_) return;
    // linkEpoch_ - ПОКОЛІННЯ З'ЄДНАННЯ (ecrprivatjson.md §5.2):
    // росте на КОЖНОМУ записі не-Ready, і тоді, коли стан не міняється. Інкремент лише на
    // виході з Ready не годиться: в гонці «Ping відповіли, сокет упав» стан уже Connecting
    // (джоб у EnsureReady), і Ready пройшов би guard.
    if (target != LinkState::Ready) ++linkEpoch_;
    linkState_ = target;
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
    const std::string rcText = rc.empty() ? std::string{} : " (код " + AcquiringPrintable(rc) + ")";

    ResultEnvelope env;
    env.payload = pr.params;
    env.description = Hiding::CleanDeviceText(pr.errorDescription);   // порожньо - нижче діє запасний текст з кодом

    // GetReceiptInfo: responseCode - код ТРАНЗАКЦІЇ, про яку питали (факт чека), а error належить самому методу.
    // Загальна таблиця тут не діє, rc лишається лише в payload.responseCode.
    if (method == "GetReceiptInfo") {
        env.ok = !pr.error;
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
        env.ok = true; env.code = "OK";
    } else if (pr.error == false && rcNumeric && rcNum == 10) {
        env.ok = true; env.code = "PARTIAL_APPROVED";
    } else if (rcNumeric && rcNum == 1001) {
        env.ok = false; env.code = "CANCELLED_ON_TERMINAL";
        if (env.description.empty()) env.description = "Операцію скасовано на терміналі" + rcText;
    } else if (rcNumeric && rcNum >= 1000) {
        env.ok = false; env.code = "TERMINAL_ERROR";
        if (env.description.empty()) env.description = "Помилка термінала" + rcText;
    } else if (rcNumeric && rcNum >= 1) {
        env.ok = false; env.code = "BANK_DECLINED";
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
        env.ok = false; env.code = "BAD_RESPONSE"; env.deviceCode.clear();
        if (env.description.empty()) env.description = "Невалідний код відповіді термінала: " + AcquiringPrintable(rc);
    } else {
        // error:true, rc порожній, нечисловий або 0
        env.ok = false; env.code = "TERMINAL_ERROR";
        if (env.description.empty()) env.description = "Помилка термінала" + rcText;
    }
    return env;
}

std::optional<AcquiringResolution> EcrPrivatJsonDriver::ResolutionOf(const ResultEnvelope& env, FactsOrigin origin) {
    const long long rcNum = ResponseCodeNumber(ResponseCodeText(env.payload));
    AcquiringResolution res;
    res.facts = env.payload;
    res.factsCode = env.code;

    if (origin == FactsOrigin::Receipt) {
        if (rcNum == 10) res.factsCode = "PARTIAL_APPROVED";   // GetReceiptInfo сам частковості не розрізняє
        return res;
    }

    const bool violation = env.payload.is_object() && env.payload.contains("protocolViolation");
    const bool refused = env.code == "CANCELLED_ON_TERMINAL" || env.code == "DEVICE_BUSY"
        || env.code == "UNSUPPORTED" || env.code == "CONCURRENT"
        || (env.code == "BANK_DECLINED" && !violation && rcNum != 10)
        || (env.code == "TERMINAL_ERROR" && rcNum >= 1000 && rcNum != 1008);   // 1008 - операцію вже проведено
    if (refused) return std::nullopt;
    return res;
}

AcquiringOutcome EcrPrivatJsonDriver::AnswerOutcome(ResultEnvelope env) {
    std::optional<AcquiringResolution> resolution = ResolutionOf(env, FactsOrigin::Answer);
    // Команда вже на дроті, а запізніла відмова на опитування статусу приходить так само (#122): грошей вона не
    // виключає. Розв'язки немає.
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
        j.description = (AnswerDoubt(evidence.intent).empty() ? std::string{} : AnswerDoubt(evidence.intent) + ". ")
            + "Результат операції ще з'ясовується";
    else if (j.verdict == AcquiringVerdict::Rejected)
        j.description = answer ? answer->description : std::string{};
    else if (answer)
        JudgeAnswer(j, evidence.intent, *answer);
    else
        JudgeReceipt(j, evidence, merchantCheck, before);
    return j;
}

void EcrPrivatJsonDriver::PollerLoop(std::atomic<bool>& stop) {
    bool failureLogged = false;
    const auto logFailure = [&failureLogged](const char* what) {
        if (std::exchange(failureLogged, true)) return;   // раз на операцію: опитування йде двічі на секунду
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", std::string("Збій опитування статусу термінала: ") + ServiceTools::Foreign(what));
    };
    while (!stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kPollIntervalMs));
        if (stop.load() || !session_) break;
        // Виняток, що вийшов із потоку, - це std::terminate: процес 1С упав би посеред оплати.
        try {
            int code = -1;
            PollStatusOnce(code);
        } catch (const std::exception& e) {
            logFailure(e.what());
        } catch (...) {
            logFailure("невідомий виняток");
        }
    }
}

AcquiringReply EcrPrivatJsonDriver::Execute(const std::string& method,
                                            const nlohmann::json& params, int timeoutMs) {
    if (IsFinancial(method)) return op_.Run(MakeIntent(method, params, timeoutMs));
    return op_.RunPlain([&](const AcquiringContext& ctx) { return RunPlainCommand(method, params, timeoutMs, ctx); });
}

AcquiringIntent EcrPrivatJsonDriver::MakeIntent(const std::string& method, const nlohmann::json& params, int timeoutMs) {
    AcquiringIntent intent;
    intent.method   = method;
    intent.amount   = StringParam(params, "amount");
    intent.fields   = { { kMerchantIndex, WireMerchantIndex(params) } };
    intent.portData = { { kParams, params }, { kTimeoutMs, timeoutMs } };
    return intent;
}

std::optional<ResultEnvelope> EcrPrivatJsonDriver::RefuseByLink() const {
    // Різні стани - різні коди, саме в цій послідовності (ecrprivatjson.md §6.5).
    // !IsReady() без IsConnected() перед ним перекрив би NOT_CONNECTED для всіх викликів
    // до Connect() і після Отключить - каса чекала б реконекту, якого нікому робити.
    if (!IsConnected()) return NotConnected();
    if (!IsReady()) return Reconnecting();
    return std::nullopt;
}

// ---- первинна доріжка: команда або recoveryJob_ (docs/architecture/ecrprivatjson.md §6.6) ----

/// Звільняє доріжку команди на будь-якому виході, зокрема після винятку.
class EcrPrivatJsonDriver::LaneLease {
public:
    explicit LaneLease(EcrPrivatJsonDriver& driver) : driver_(&driver) {}
    LaneLease(const LaneLease&) = delete;
    LaneLease& operator=(const LaneLease&) = delete;
    ~LaneLease() { if (driver_) driver_->LeaveLane(); }
    /// Доріжку звільнить OnPending: клас спершу запише «очікує», і джоб побачить цю операцію.
    void LeaveToOnPending() { driver_ = nullptr; }

private:
    EcrPrivatJsonDriver* driver_;
};

std::optional<ResultEnvelope> EcrPrivatJsonDriver::EnterLane(const AcquiringContext& ctx) {
    constexpr std::chrono::milliseconds kStep{ 50 };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(outcomeSyncWaitMs_.load());
    const auto free = [this] { return !jobOnLane_ && !BarrierNeeded(); };
    for (;;) {
        // Щоразу, а не лише на вході: джоб міг вийти, не пройшовши бар'єра, а Connecting без виконавця сам себе не
        // лікує (docs/architecture/ecrprivatjson.md §6.8).
        EnsureRecoveryRunning();
        // Без втраченої відповіді готовності не чекаємо: тиша термінала може не скінчитись (ADR-0006).
        const bool giveUp = std::chrono::steady_clock::now() >= deadline || closing_.load() || ctx.StopRequested()
            || !HasSession() || (!BarrierNeeded() && !IsReady());
        std::unique_lock<std::mutex> lk(laneMutex_);
        if (!giveUp) laneFree_.wait_for(lk, kStep, free);
        if (free()) { commandOnLane_ = true; break; }
        if (!giveUp) continue;
        lk.unlock();
        if (std::optional<ResultEnvelope> refused = RefuseByLink()) return refused;
        return ResultEnvelope::Fail("DEVICE_BUSY", "Термінал ще не відповів на попередню команду, нову не надіслано");
    }
    if (std::optional<ResultEnvelope> refused = RefuseByLink()) {
        LeaveLane();
        return refused;
    }
    return std::nullopt;
}

void EcrPrivatJsonDriver::LeaveLane() {
    {
        std::lock_guard<std::mutex> lk(laneMutex_);
        commandOnLane_ = false;
    }
    laneFree_.notify_all();
    EnsureRecoveryRunning();
}

EcrPrivatJsonDriver::Sent EcrPrivatJsonDriver::SendCommand(const std::string& method, const nlohmann::json& params,
                                                           int timeoutMs, const std::function<void()>& onWire) {
    // Скасування дає власний чек, тож останній чек термінала міняє й воно.
    const bool newReceipt = IsFinancial(method) || method == "Withdrawal";
    const LastReceipt before = CurrentReceipt();
    std::vector<AcquiringPending> earlier;
    if (newReceipt) earlier = op_.PendingOperations();
    const auto supersedeEarlier = [&] { for (const AcquiringPending& p : earlier) Supersede(p.generation); };

    Sent sent;
    bool reachedWire = false;
    try {
        sent.result = Exchange(method, params, timeoutMs, [&] {
            reachedWire = true;
            OweAnswer();   // до відправки: виняток посередині не лишить старої відповіді непоміченою
            if (newReceipt) ForgetReceipt();
            if (onWire) onWire();
        });
    } catch (...) {
        if (reachedWire) supersedeEarlier();   // чи пішов кадр, невідомо: чек нової команди не сміє лягти на стару
        throw;
    }
    sent.desync = session_ && session_->IsDesynchronized();

    if (!sent.result.sent) {
        ForgiveAnswer();
        if (newReceipt) SetReceipt(before);
        return sent;
    }
    // deviceBusy: команди термінал не взяв, останній чек досі попередньої операції.
    const bool busy = sent.result.status == RequestStatus::Busy && !sent.desync;
    if (newReceipt && !busy) {
        supersedeEarlier();
        // Чек тепер інший: і питати про нього знову варто, і RRN із бар'єра вже не останній.
        ChangeTerminal([](TerminalState& state) { state.noReceipt = false; state.barrierRrn.clear(); state.blindBarrier = false; });
    }
    if (busy || sent.result.status == RequestStatus::Response) ForgiveAnswer();
    // Після Timeout primary супервізор DeviceSession негайно робить connected_=false і Close->Open
    // (DeviceSession::ReconnectLoop), навіть якщо TCP був живий. Отже «зв'язок є» тут - гонка; чесний стан - Connecting,
    // а далі працює джоб після реконекту.
    if (sent.result.status == RequestStatus::Timeout || sent.desync) SetLinkState(LinkState::Connecting);
    return sent;
}

void EcrPrivatJsonDriver::Supersede(std::uint64_t generation) {
    AcquiringResolution superseded;
    superseded.factsCode = kSuperseded;
    op_.Complete(generation, std::move(superseded));
}

RequestResult EcrPrivatJsonDriver::Exchange(const std::string& method, const nlohmann::json& params, int timeoutMs,
                                            const std::function<void()>& onWire) {
    auto req = EcrJsonCodec::BuildRequest(method, 0, params.is_null() ? nlohmann::json(nullptr) : params);

    RequestResult r;
    {
        // RAII-джойнер (fix D): poller зупиняється й join-иться ДО desync-recovery і навіть
        // при винятку з RequestPrimary — service-доріжка вільна, std::terminate не станеться.
        std::atomic<bool> pollerStop{ false };
        std::thread poller([this, &pollerStop] { PollerLoop(pollerStop); });
        struct PollerJoin {
            std::atomic<bool>& stop; std::thread& th;
            ~PollerJoin() { stop.store(true); if (th.joinable()) th.join(); }
        } pj{ pollerStop, poller };

        GateSend();
        onWire();
        r = session_->RequestPrimary(req, timeoutMs);
    }   // poller зупинено+join тут
    return r;
}

ResultEnvelope EcrPrivatJsonDriver::RunPlainCommand(const std::string& method, const nlohmann::json& params,
                                                    int timeoutMs, const AcquiringContext& ctx) {
    if (std::optional<ResultEnvelope> refused = EnterLane(ctx)) return std::move(*refused);
    LaneLease lease(*this);
    const LastReceipt before = CurrentReceipt();
    const Sent sent = SendCommand(method, params, timeoutMs);
    const RequestResult& r = sent.result;
    if (!r.sent) return NotSent(r.status);
    if (method != "Withdrawal") return MapResult(r, method);

    // ⚠️ Гроші: desync без відповіді на Withdrawal - доля скасування НЕВІДОМА, навіть якщо статус
    // однозначний на вигляд. methodNotImplemented при обох pending (poller getLastStatMsgCode іде
    // під час будь-якої операції) класифікатор віддає як RejectBoth: primary отримує Unsupported,
    // хоча кадр міг відхиляти лише poller, а Withdrawal уже був на дроті. UNSUPPORTED тут фасад
    // прочитав би як «скасування однозначно не пройшло» (23, «X списано»), а чесне - 24
    // (docs/architecture/bpo-contract.md §4.3). Однозначний RejectPrimary desync не ставить і
    // лишається UNSUPPORTED (поза карантином service: у ньому відмову проковтнуто, device-core.md §5.6 п. 5).
    ResultEnvelope env = sent.desync && r.status != RequestStatus::Response
        ? ResultEnvelope::Fail("DESYNC", "Потрібне відновлення зв'язку; доля скасування невідома")
        : MapResult(r, method);
    RememberAnswer(env, before);
    return env;
}

// ---- порт класу операції ----

std::string EcrPrivatJsonDriver::TargetKey() {
    std::lock_guard<std::mutex> lk(merchantMutex_);
    return targetKey_;
}

AcquiringOutcome EcrPrivatJsonDriver::Perform(AcquiringIntent& intent, AcquiringContext& ctx) {
    {
        std::lock_guard<std::mutex> lk(receiptMutex_);
        intent.portData[kSessionTarget] = sessionTarget_;
        intent.portData[kReceiptBefore] = ReceiptToJson(lastReceipt_);
    }
    if (intent.portData.contains(kPendingForTest))
        return AcquiringOutcome::Unknown(intent.portData[kPendingForTest].get<std::string>());
    if (std::optional<ResultEnvelope> refused = RefuseAmount(intent.amount)) return AcquiringOutcome::Known(std::move(*refused));
    if (std::optional<ResultEnvelope> refused = EnterLane(ctx)) return AcquiringOutcome::Known(std::move(*refused));

    LaneLease lease(*this);
    // Після чекання: бар'єр міг принести чек попередньої операції.
    const LastReceipt before = CurrentReceipt();
    intent.portData[kReceiptBefore] = ReceiptToJson(before);
    const TerminalState barrier = CurrentTerminal();
    const Sent sent = SendCommand(intent.method, intent.portData[kParams], intent.portData[kTimeoutMs].get<int>(),
                                  [&] { ctx.OnWire(); });
    const RequestResult& r = sent.result;
    // Раніше за тригер: Disconnected тут - це «не надіслано». Refused, бо OnWire уже покликано.
    if (!r.sent) return AcquiringOutcome::Refused(NotSent(r.status));

    // Тригер «доля невідома» (ecrprivatjson.md §6.7): чотири статуси АБО desync. Порядок перевірки
    // саме такий - статус має пріоритет над desync. Busy/Unsupported без desync - відповідь, а не обрив, і тригером не є
    // (чи доводить вона, що гроші не рухались, - AnswerOutcome).
    const char* reason = nullptr;
    switch (r.status) {
        case RequestStatus::Timeout:      reason = "TIMEOUT";      break;
        case RequestStatus::Disconnected: reason = "DISCONNECTED"; break;
        case RequestStatus::SendFailed:   reason = "SEND_FAILED";  break;
        case RequestStatus::Stopped:      reason = "STOPPED";      break;
        default:                          reason = sent.desync ? "DESYNC" : nullptr; break;
    }
    if (reason) {
        intent.portData[kDesync] = sent.desync;
        lease.LeaveToOnPending();
        return AcquiringOutcome::Unknown(reason);
    }

    ResultEnvelope env = MapResult(r, intent.method);
    LogAmount(intent.method, intent.amount, env.payload);
    // ⚠️ Гроші: нова оплата RRN попереднього чека мати не може, тож це запізніла відповідь на попередню. Після вердикту
    // було б пізно: інша сума запустила б автоскасування чужої оплати. Лише Purchase: повернення на N950 має RRN
    // своєї оплати. Без бар'єра не порівнюємо: термінал зі сталим RRN дав би невідому долю кожної оплати.
    const auto notOurs = [&](const char* why, std::string doubt) {
        OweAnswer();   // відповіді на саму оплату могло ще не бути
        intent.portData[kAnswerDoubt] = std::move(doubt);
        lease.LeaveToOnPending();
        return AcquiringOutcome::Unknown(why);
    };
    if (intent.method == "Purchase" && !barrier.barrierRrn.empty() && FactText(env.payload, "rrn") == barrier.barrierRrn) {
        NEUTRAL_REPORT_WARN("ECRPrivatJSON", "Відповідь на оплату має RRN попереднього чека " + ServiceTools::WorkAddress(barrier.barrierRrn)
                            + ": це запізніла відповідь, доля нової оплати невідома");
        return notOurs(kStaleReason, "Термінал надіслав відповідь на попередню операцію");
    }
    // ⚠️ Гроші: чека втраченої оплати бар'єр не дав, тож запізнілого схвалення за RRN не впізнати. За іншої суми фасад
    // скасував би оплату наосліп, і вона могла б бути чужою. За рівної суми відрізнити нічим: ризик прийнято (ADR-0028).
    if (intent.method == "Purchase" && barrier.blindBarrier && env.ok) {
        const TerminalAmount amount = ReadAmount(env.payload, ParseKopecks(intent.amount));
        const bool partial = env.code == "PARTIAL_APPROVED";
        if (partial || amount.is != AmountIs::Requested) {
            NEUTRAL_REPORT_WARN("ECRPrivatJSON", "Успіх не на запитану суму після команди без відповіді, а чека втраченої оплати "
                                "немає: чия це відповідь, не доведено, доля нової оплати невідома");
            return notOurs(kUnprovenReason, OtherAmountText(amount, partial, intent.amount)
                + NamedRecord(RecordText(env.payload, amount)) + "; що це відповідь на цю операцію, не доведено");
        }
    }
    RememberAnswer(env, before);
    // Відповідність мерчанта (docs/architecture/ecrprivatjson.md §6.9): лише успішна
    // Purchase. Refund джерелом не є: повернення йде за rrn, і на чужий rrn
    // протокол не каже, чий номер прийде.
    if (intent.method == "Purchase" && env.ok) {
        const std::string idx  = StringParam(intent.fields, kMerchantIndex);
        const std::string name = StringParam(env.payload, "merchant");
        // Ключ - з наміру (захоплений на старті операції), не поточний targetKey_: операція належить своїй цілі.
        if (!idx.empty() && !name.empty()) LearnMerchant(intent.targetKey, idx, name);
    }
    return AnswerOutcome(std::move(env));
}

std::optional<AcquiringResolution> EcrPrivatJsonDriver::TryResolve(const AcquiringQuery&, const AcquiringContext&) {
    return std::nullopt;
}

void EcrPrivatJsonDriver::OnPending(std::uint64_t generation, const AcquiringIntent& intent) {
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(laneMutex_);
        inquirySince_ = now;
    }
    // Шов: доріжки не займав, джоба не будить - його кличуть і з потоку recoveryJob_.
    if (intent.portData.contains(kPendingForTest)) return;
    LeaveLane();
    // Чекаємо, лише коли зв'язок справді є: сокет живий І одразу після відправки сесія не була в desync. Після Timeout
    // супервізор негайно рве й перевідкриває сесію (DeviceSession::ReconnectLoop), тож сам IsConnected() у цю мить - гонка.
    // Ознака - зі SendCommand, а не зі сесії: EnsureReady знімає desync перед кожним Ping.
    if (IsConnected() && !intent.portData.value(kDesync, false))
        WaitFate(generation, now + std::chrono::milliseconds(outcomeSyncWaitMs_.load()));
}

AcquiringJudgement EcrPrivatJsonDriver::Judge(const AcquiringEvidence& evidence) {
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
}

void EcrPrivatJsonDriver::ForgetReceipt() { SetReceipt({ LastReceipt::State::Unknown, {}, {} }); }

EcrPrivatJsonDriver::TerminalState EcrPrivatJsonDriver::CurrentTerminal() const {
    std::lock_guard<std::mutex> lk(receiptMutex_);
    const auto it = terminals_.find(sessionTarget_);
    return it == terminals_.end() ? TerminalState{} : it->second;
}

void EcrPrivatJsonDriver::ChangeTerminal(const std::function<void(TerminalState&)>& change) {
    std::lock_guard<std::mutex> lk(receiptMutex_);
    change(terminals_[sessionTarget_]);
}

bool EcrPrivatJsonDriver::BarrierNeeded() const {
    std::lock_guard<std::mutex> lk(receiptMutex_);
    const auto it = terminals_.find(sessionTarget_);
    return lastDebt_ > (it == terminals_.end() ? 0 : it->second.passedDebt);
}

void EcrPrivatJsonDriver::OweAnswer() {
    std::lock_guard<std::mutex> lk(receiptMutex_);
    ++lastDebt_;
}

void EcrPrivatJsonDriver::ForgiveAnswer() {
    std::lock_guard<std::mutex> lk(receiptMutex_);
    --lastDebt_;
}

void EcrPrivatJsonDriver::RememberAnswer(const ResultEnvelope& env, const LastReceipt& before) {
    if (env.code == "OK" || env.code == "PARTIAL_APPROVED") SetReceipt(ReceiptOf(env.payload));
    else if (AnswerOutcome(env).refused) SetReceipt(before);   // нового чека не було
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

// Текст - для КАСИРА: штатний код 1С показує саме description (ecrprivatjson.md §6.7). Імен методів компоненти тут не буває.
std::string EcrPrivatJsonDriver::UnknownOutcomeText(const AcquiringIntent& intent, const std::string&,
                                                    const AcquiringResolution*) {
    // Після обриву текст той самий і тоді, коли факти вже є: це останній чек термінала, можливо чужий.
    const std::string doubt = AnswerDoubt(intent);
    return doubt.empty() ? "Зв'язок із терміналом обірвався під час операції; доля невідома"
                         : doubt + "; доля цієї операції невідома";
}

void EcrPrivatJsonDriver::SleepInterruptible(int ms) {
    constexpr int kStepMs = 100;
    for (int left = ms; left > 0 && !closing_.load(); left -= kStepMs)
        std::this_thread::sleep_for(std::chrono::milliseconds(left < kStepMs ? left : kStepMs));
}

bool EcrPrivatJsonDriver::HasWork() const {
    return BarrierNeeded() || (!CurrentTerminal().noReceipt && !op_.PendingOperations().empty());
}

void EcrPrivatJsonDriver::EnsureRecoveryRunning() {
    if (closing_.load() || !IsConnected()) return;   // без сокета ні Ping, ні з'ясування
    std::lock_guard<std::mutex> lk(laneMutex_);
    if (commandOnLane_ || jobOnLane_ || (IsReady() && !HasWork())) return;
    // Попередній джоб доріжку вже звільнив, але потік ще міг не вийти, і Start відмовив би. laneMutex_ йому більше не
    // потрібен, тож чекання тут коротке й без взаємного блокування.
    recoveryJob_.Join();
    jobOnLane_ = true;
    bool started = false;
    try {
        started = recoveryJob_.Start([this] { RecoveryJob(); });
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR("ECRPrivatJSON", std::string("Відновлення зв'язку не запущено: ") + ServiceTools::Foreign(e.what()));
    }
    // Доріжку звільняє сам джоб; без нього вона лишилась би зайнятою назавжди, і кожна команда діставала б відмову.
    if (!started) jobOnLane_ = false;
}

void EcrPrivatJsonDriver::RecoveryJob() {
    struct Leave {
        EcrPrivatJsonDriver& driver;
        ~Leave() {
            { std::lock_guard<std::mutex> lk(driver.laneMutex_); driver.jobOnLane_ = false; }
            driver.laneFree_.notify_all();
        }
    } leave{ *this };
    // Спершу термінал має підтвердити, що чує нас: полінг статусу в тишу монополії лише дав би тайм-аути.
    // Чи є робота, питаємо ПІСЛЯ готовності: операцію могли записати, доки джоб чекав Ping (ecrprivatjson.md §6.6).
    while (EnsureReady() && HasWork() && PassBarrier()) {}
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
            // теж, а Timeout самого Ping ставить desync знову. Нової команди до відповіді на Ping не пустить
            // RefuseByLink: стан ще не Ready.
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
            SetLinkState(LinkState::Ready, epoch);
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
    return !closing_.load() && IsConnected() && IsReady();
}

bool EcrPrivatJsonDriver::PassBarrier() {
    const std::uint64_t epoch = LinkEpoch();
    NEUTRAL_REPORT_WARN("ECRPrivatJSON", "Чекаємо, доки термінал звільниться після команди без відповіді");
    const auto gone = [](RequestStatus s) { return s == RequestStatus::Disconnected || s == RequestStatus::Stopped; };
    // Тайм-аут і desync рвуть сесію: далі все заново, з готовності.
    const auto restart = [this](const RequestResult& r) {
        if (r.status != RequestStatus::Timeout && !session_->IsDesynchronized()) return false;
        SetLinkState(LinkState::Connecting);
        return true;
    };
    const auto ask = [this](const char* method, const nlohmann::json& params, int timeoutMs) {
        const auto req = EcrJsonCodec::BuildRequest(method, 0, params);
        GateSend();
        return session_->RequestPrimary(req, timeoutMs);
    };

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(outcomeIdleWaitMs_.load());
    for (; std::chrono::steady_clock::now() < deadline && !closing_.load(); SleepInterruptible(kPollIntervalMs)) {
        int code = -1;
        const RequestStatus polled = PollStatusOnce(code);
        // Обрив: наступний up=true приведе сюди знову - через готовність.
        if (gone(polled)) return false;
        // Стану термінал не вміє - ідемо далі: зайнятий відповість deviceBusy на сам запит.
        if (polled != RequestStatus::Unsupported && (polled != RequestStatus::Response || code != 0)) continue;

        // До запиту: чек, що прийде у відповідь, може бути лише операцій, відомих тепер.
        const std::vector<AcquiringPending> pending = op_.PendingOperations();
        std::optional<ResultEnvelope> receipt;
        bool answered = false;
        if (!CurrentTerminal().noReceipt) {
            const RequestResult r = ask("GetReceiptInfo", { { "invoiceNumber", "" } }, receiptTimeoutMs_.load());
            if (gone(r.status)) return false;
            // «Чека не дає»: промовчав або не вміє. Без ознаки кожна наступна команда проходила б бар'єр знову.
            // Unsupported разом із desync міг стосуватись службового запиту поруч: чека просто питаємо ще раз.
            if (r.status == RequestStatus::Timeout
                || (r.status == RequestStatus::Unsupported && !session_->IsDesynchronized()))
                ChangeTerminal([](TerminalState& state) { state.noReceipt = true; });
            if (restart(r)) return true;
            if (r.status == RequestStatus::Response) {
                answered = true;
                receipt = MapResult(r, "GetReceiptInfo");
                if (receipt->code == "BAD_RESPONSE") receipt.reset();
            } else if (r.status != RequestStatus::Unsupported) {
                continue;   // deviceBusy: термінал зайнятий
            }
        }
        if (!answered) {
            const RequestResult r = ask("PingDevice", nullptr, pingTimeoutMs_.load());
            if (gone(r.status)) return false;
            if (restart(r)) return true;
            if (r.status != RequestStatus::Response) continue;
        }
        if (LinkEpoch() != epoch) return true;

        bool lostFound = false;
        if (receipt) {
            lostFound = SettleByReceipt(pending, *receipt);
            // Лише після вердикту: чек, показаний касі, стає попереднім для НАСТУПНОЇ операції.
            if (receipt->ok) SetReceipt(ReceiptOf(receipt->payload));
        }
        // Помилка лишила операцію іншого термінала «очікує»: удруге цей термінал про чек не питати.
        const bool refusedReceipt = receipt && !receipt->ok && !op_.PendingOperations().empty();
        // Лише на терміналі цієї сесії: про інший його відповідь нічого не каже. lastDebt_ під час бар'єра не росте -
        // первинну доріжку веде джоб.
        ChangeTerminal([&, rrn = receipt ? FactText(receipt->payload, "rrn") : std::string{}](TerminalState& state) {
            state.barrierRrn = rrn;
            state.blindBarrier = rrn.empty() || !lostFound;
            if (refusedReceipt) state.noReceipt = true;
            state.passedDebt = lastDebt_;
        });
        return false;
    }
    return false;
}

bool EcrPrivatJsonDriver::SettleByReceipt(const std::vector<AcquiringPending>& pending, const ResultEnvelope& receipt) {
    bool lostFound = false;
    std::string target;
    {
        std::lock_guard<std::mutex> lk(receiptMutex_);
        target = sessionTarget_;
    }
    for (const AcquiringPending& p : pending) {
        const std::string started = StringParam(p.intent.portData, kSessionTarget);
        // Помилка іншого термінала про операцію не каже нічого, а чек її власного ще можна прочитати.
        if (!receipt.ok && started != target) continue;
        // Останній чек термінала може бути лише останньої операції.
        if (&p != &pending.back()) { Supersede(p.generation); continue; }
        AcquiringResolution resolution = *ResolutionOf(receipt, FactsOrigin::Receipt);
        const std::string factsCode = resolution.factsCode;
        const bool sameTarget = !started.empty() && started == target;
        // Чек упізнано, коли за ним заповнюють поля підсумку й немає сумніву, що це чек попередньої.
        const AcquiringJudgement judged = Judge({ AcquiringEvidence::Source::Resolved, p.intent, nullptr, &resolution, {}, sameTarget });
        const bool ours = judged.amount.has_value()
            && !DoubtsOf(p.intent, receipt.payload, ReadAmount(receipt.payload, judged.requested), std::string{},
                         ReceiptFromJson(p.intent.portData)).previousUnknown;
        if (!op_.Complete(p.generation, std::move(resolution), sameTarget)) continue;
        lostFound = ours;
        // Єдиний слід фактів, якщо каса про операцію так і не спитала. БЕЗ pan і без тексту чека. Обидва часи -
        // startedAt і capturedAt - на прохання боку 1С: спільний якір із їхнім реєстром при розборі.
        LogAmount(p.intent.method, p.intent.amount, receipt.payload);
        const auto fact = [&](const char* key) { return ServiceTools::WorkAddress(FactText(receipt.payload, key)); };
        NEUTRAL_REPORT_WARN("ECRPrivatJSON",
            "Доля операції з'ясована: generation=" + std::to_string(p.generation)
            + " reason=" + p.reason + " requestId=" + ServiceTools::WorkAddress(p.intent.requestId)
            + " intent=" + p.intent.method + "/" + p.intent.amount
            + " startedAt=" + IsoUtc(p.intent.startedAt)
            + " capturedAt=" + IsoUtc(std::chrono::system_clock::now())
            + " factsCode=" + factsCode
            + " responseCode=" + fact("responseCode") + " rrn=" + fact("rrn")
            + " invoiceNumber=" + fact("invoiceNumber") + " amount=" + fact("amount")
            + " date=" + fact("date") + " time=" + fact("time"));
    }
    return lostFound;
}

void EcrPrivatJsonDriver::WaitFate(std::uint64_t generation, std::chrono::steady_clock::time_point deadline) {
    constexpr std::chrono::milliseconds kStep{ 50 };
    const auto pending = [&] {
        const std::vector<AcquiringPending> all = op_.PendingOperations();
        return std::any_of(all.begin(), all.end(), [&](const AcquiringPending& p) { return p.generation == generation; });
    };
    while (std::chrono::steady_clock::now() < deadline && !closing_.load() && HasSession() && !CurrentTerminal().noReceipt
           && pending()) {
        const bool linkUp = IsConnected() && IsReady();
        if (!linkUp) EnsureRecoveryRunning();
        std::unique_lock<std::mutex> lk(laneMutex_);
        // На живому зв'язку без джоба з'ясовувати нікому. Без зв'язку чекаємо: його перевідкриє супервізор, а джоб - хук.
        if (commandOnLane_ || (linkUp && !jobOnLane_)) return;
        laneFree_.wait_for(lk, kStep);
    }
}

// ⚠️ WHITELIST фінансових методів - на нього спираються і наскрізний requestId, і сам тригер
// «доля невідома». Метод драйвера, що рухає гроші й не доданий сюди, ТИХО випаде з обох:
// жодної помилки збірки, а дефект - про гроші. Це НЕ гіпотетично: протокол ПриватБанку вже
// описує фінансові методи, яких драйвер поки не реалізує - Cashback (§5.16),
// Preauthorization (§5.26), SaleCompletion (§5.27), WithdrawalPartly, ServiceRefund,
// ServicePbP/ServiceRefPbP (docs/ECR_Privat_JSON_Protokol.md). Реалізуєш будь-який - додай сюди
// й у тести тригера.
//
// СВІДОМИЙ ВІДСТУП: Withdrawal (скасування за чеком, docs/architecture/ecrprivatjson.md §6.8) реалізовано, але
// сюди НЕ додано. Механізм з'ясування долі розрахований на операцію, яку замовила 1С: intent
// будується з params.amount (у Withdrawal його немає), requestId уже спожив Purchase, а
// з'ясування питає ОСТАННІЙ чек (PassBarrier), а не чек invoiceNumber. З Withdrawal тут 1С
// звіряла б факти часткової оплати зі своїм наміром, бачила б 0010 != 0000 і закривала намір як
// невиконаний, хоча гроші списано. Обрив Withdrawal повертає звичайний TIMEOUT/DISCONNECTED/
// SEND_FAILED/DESYNC.
//
// Скасування (Void) протокол не має: AcquiringFacadeBase::RunVoid відкочується
// на Refund, тому збіг переліку з командами БПО
// {Sales, Refund, Void} сьогодні тримається на цьому відкаті.
bool EcrPrivatJsonDriver::IsFinancial(const std::string& method) {
    return method == "Purchase" || method == "Refund";
}

void EcrPrivatJsonDriver::SetRequestId(std::string id) { op_.SetRequestId(std::move(id)); }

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
            // Не перезаписуємо: компонента невідповідності не довіряє в жоден бік. Наступні вердикти
            // дають unknown, доки наступна Purchase не дасть номер знову.
            previous = it->second;
            merchantNames_.erase(it);
            mismatch = true;
        }
    }
    if (mismatch)
        NEUTRAL_REPORT_WARN("ECRPrivatJSON", "Номер мерчанта для індексу " + merchantIndex + " змінився ("
                            + ServiceTools::WorkAddress(previous) + " -> " + ServiceTools::WorkAddress(merchantName) + "); відповідність скинуто");
}

void EcrPrivatJsonDriver::SetTransportFactoryForTest(TransportFactory f) { transportFactory_ = std::move(f); }

void EcrPrivatJsonDriver::SetOutcomeTimingForTest(int idleWaitMs, int syncWaitMs, int pingTimeoutMs, int inquireWaitMs,
                                                  int receiptTimeoutMs) {
    const auto set = [](std::atomic<int>& where, int value) { if (value >= 0) where.store(value); };
    set(outcomeIdleWaitMs_, idleWaitMs);
    set(outcomeSyncWaitMs_, syncWaitMs);
    set(pingTimeoutMs_, pingTimeoutMs);
    set(inquireWaitMs_, inquireWaitMs);
    set(receiptTimeoutMs_, receiptTimeoutMs);
}

AcquiringReply EcrPrivatJsonDriver::MarkPendingForTest(const std::string& method, const std::string& amount,
                                                       const std::string& reason, const std::string& merchantIndex) {
    AcquiringIntent intent = MakeIntent(method, { { "amount", amount }, { "merchantId", merchantIndex } }, 0);
    intent.portData[kPendingForTest] = reason;
    return op_.Run(std::move(intent));
}

void EcrPrivatJsonDriver::SetBeforeReadyHookForTest(std::function<void()> hook) {
    beforeReadyHookForTest_ = std::move(hook);
}

void EcrPrivatJsonDriver::StopSessionForTest() { if (session_) session_->Stop(); }

void EcrPrivatJsonDriver::MarkConnectingForTest() { SetLinkState(LinkState::Connecting); }

JobState EcrPrivatJsonDriver::RecoveryJobStateForTest() const { return recoveryJob_.State(); }

std::optional<AcquiringReply> EcrPrivatJsonDriver::InquireOutcomeOf(std::uint64_t generation) {
    EnsureRecoveryRunning();   // вікно «Pending без виконавця» і «Connecting без виконавця» закривається тут
    std::chrono::steady_clock::time_point since;
    {
        std::lock_guard<std::mutex> lk(laneMutex_);
        since = inquirySince_;
    }
    WaitFate(generation, since + std::chrono::milliseconds(inquireWaitMs_.load()));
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
    return Execute("Purchase", p, kOperationTimeoutMs);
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
    AcquiringReply reply = Execute("Verify", {{"merchantId", merchantId}}, kOperationTimeoutMs);
    if (reply.payload.is_object() && reply.payload.contains("receipt"))
        reply.payload["receipt"] = SlipText(FactText(reply.payload, "receipt"));
    return reply;
}

ResultEnvelope EcrPrivatJsonDriver::GetMaskList() {
    // Службова доріжка, а не Execute: відповідь приходить як ServiceMessage, і класифікатор
    // корелює її з активним service-запитом за msgType. Під фінансовою операцією відмовляє слот класу; доріжку може
    // тримати ще й з'ясування долі - тоді DeviceSession сам віддасть Concurrent, а не змішає кадри.
    return op_.RunPlain([this](const AcquiringContext&) {
        if (std::optional<ResultEnvelope> refused = RefuseByLink()) return std::move(*refused);
        auto req = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType", "getMaskList"}});
        GateSend();
        return MapResult(session_->RequestService(req, kServiceTimeoutMs));
    });
}
