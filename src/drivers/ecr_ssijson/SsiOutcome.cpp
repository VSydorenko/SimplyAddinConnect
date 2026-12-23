#include "../../core/pch.h"
#include "SsiOutcome.h"
#include "SsiMoney.h"

#include <algorithm>
#include <utility>

/**
 * @file SsiOutcome.cpp
 * @brief Вердикт за відповідями термінала SSI (спека SSI §5.3.4, §5.3.6, §5.3.7, §5.4.5, §6.1).
 */

namespace {
constexpr const char* kVoid = "Void";

/// Рядкове поле об'єкта; немає або чужий тип - порожньо.
template <class J>
std::string Str(const J& j, const char* key) {
    if (!j.is_object()) return {};
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->template get<std::string>() : std::string{};
}

/// responseCode: ціле число - те саме, що рядок; решта чужих типів - порожньо, тобто не успіх.
std::string ResponseCode(const SsiResponse& r) {
    const auto it = r.params.find("responseCode");
    if (it != r.params.end() && it->is_number_integer()) return it->dump();
    return Str(r.params, "responseCode");
}

bool IsZeroCode(const std::string& rc) {
    return !rc.empty() && rc.find_first_not_of('0') == std::string::npos;
}

/// transactionResult: дефіс і підкреслення рівнозначні.
std::string TransactionResult(const SsiResponse& r) {
    std::string s = Str(r.params, "transactionResult");
    std::replace(s.begin(), s.end(), '-', '_');
    return s;
}

/// "1.00" -> копійки. false - не сума або вона поза межами протоколу.
bool TryKopecks(const std::string& money, long long& out) {
    double value = 0.0;
    std::string wire;
    if (!TryMoneyFromString(money, value) || !TrySsiAmountToWire(value, wire)) return false;
    out = std::stoll(wire);
    return true;
}

/// Сума запису у вигляді "1.00"; порожньо - не розібрано.
std::string RecordAmount(const SsiResponse& r) {
    std::string out;
    return TrySsiAmountFromWire(Str(r.params, "transAmount"), out) ? out : std::string{};
}

enum class Match { Equal, Less, Other };

/// Сума запису проти запитаної, для скасування - RRN проти вихідного.
Match MatchIntent(const AcquiringIntent& intent, const SsiResponse& r) {
    if (intent.method == kVoid) {
        const std::string rrn = Str(intent.fields, "rrn");
        return rrn.empty() || rrn == Str(r.params, "rrn") ? Match::Equal : Match::Other;
    }
    long long approved = 0, requested = 0;
    if (!TryKopecks(RecordAmount(r), approved) || !TryKopecks(intent.amount, requested)) return Match::Other;
    return approved == requested ? Match::Equal : approved < requested ? Match::Less : Match::Other;
}

struct Verdict {
    const char* code = "UNKNOWN_OUTCOME";
    const char* source = "component";
    std::string deviceCode;
    bool success = false;             ///< правило успіху виконано
    bool matched = false;             ///< сума чи RRN збіглися; лише за success
    bool protocolViolation = false;   ///< відмова з error:false
};

/// Рядки «результат» таблиці §5.3.7 згори вниз.
Verdict Judge(const AcquiringIntent& intent, const SsiResponse& r, bool afterDuplicate) {
    const std::string rc = ResponseCode(r);
    const std::string result = TransactionResult(r);
    Verdict v;
    v.success = SsiIsSuccess(r);
    v.deviceCode = r.errorCode.empty() ? rc : r.errorCode;

    if (v.success) {
        v.deviceCode = rc;
        const Match match = MatchIntent(intent, r);
        v.matched = match == Match::Equal;
        if (v.matched) {
            v.code = "OK";
            v.source = "bank";
        } else if (match == Match::Less && !afterDuplicate) {
            // Вмикає автоскасування у фасаді: лише коли доведено, що схвалено менше.
            v.code = "PARTIAL_APPROVED";
            v.source = "bank";
        }
    } else if (result.rfind("APPROVED", 0) == 0) {
        // Схвалення, якому щось суперечить: ні успіх, ні відмова.
    } else if (result == "CANCELLED" || result == "CANCELLED_BEFORE_START") {
        v.code = "CANCELLED_ON_TERMINAL";
        v.source = "terminal";
    } else if (!rc.empty() && !IsZeroCode(rc)) {
        v.code = "BANK_DECLINED";
        v.source = "bank";
        v.deviceCode = rc;
        v.protocolViolation = !r.error;
    } else if (r.error) {
        v.code = "TERMINAL_ERROR";
        v.source = "terminal";
    }
    return v;
}

/// Поля, спільні для facts і payload. Реквізити - лише успішного запису: у неуспішному
/// invoiceNum - номер ПОПЕРЕДНЬОГО чека, за ним скасували б чужу оплату.
nlohmann::json RecordFields(const SsiResponse& r, const Verdict& v) {
    const auto ifSuccess = [&](const char* key) { return v.success ? Str(r.params, key) : std::string{}; };
    return nlohmann::json{
        { "amount",         RecordAmount(r) },
        { "rrn",            ifSuccess("rrn") },
        { "approvalCode",   ifSuccess("authCode") },
        { "invoiceNumber",  ifSuccess("invoiceNum") },
        { "responseCode",   ResponseCode(r) },
        { "operation",      Str(r.params, "originalTrnName") },
        { "transactionUid", Str(r.params, "transactionUid") },
        { "pan",            Str(r.params, "pan") } };
}

AcquiringResolution MakeResolution(const SsiResponse& r, const Verdict& v) {
    AcquiringResolution res;
    res.facts = RecordFields(r, v);
    res.facts["date"]              = Str(r.params, "date");
    res.facts["time"]              = Str(r.params, "time");
    res.facts["transactionResult"] = Str(r.params, "transactionResult");
    res.facts["merchant"]          = Str(r.params, "merchantId");
    res.facts["approved"]          = v.success && v.matched;
    res.facts["partial"]           = v.success && !v.matched;
    res.factsOk = true;
    res.factsCode = v.code;
    res.terminalIdle = true;   // запис шукають лише в S00
    return res;
}

AcquiringResolution NoFacts(std::string code) {
    AcquiringResolution res;
    res.factsCode = std::move(code);
    res.terminalIdle = true;
    return res;
}

/// Слова термінала: подробиця точніша за загальний опис коду.
std::string TerminalText(const SsiResponse& r, const char* fallback) {
    const std::string details = Str(r.params, "errorDetails");
    if (!details.empty()) return details;
    return r.errorDescription.empty() ? std::string(fallback) : r.errorDescription;
}

const char* FallbackText(const std::string& code) {
    if (code == "CANCELLED_ON_TERMINAL") return "Операцію скасовано на терміналі";
    if (code == "BANK_DECLINED") return "Банк відхилив операцію";
    return "Помилка термінала";
}

/// Назви операції для тексту касиру.
struct MethodWords {
    const char* approved;   ///< «<...> СХВАЛЕНО»
    const char* genitive;   ///< «доля <...>»
    const char* failed;     ///< чим скінчилась неуспішна; nullptr - стверджувати не можна
};

MethodWords WordsOf(const std::string& method) {
    if (method == "Purchase")
        return { "Попередню оплату", "попередньої оплати",
                 "Попередня оплата не пройшла, гроші не списано. Повторіть команду" };
    if (method == "Refund")
        return { "Попереднє повернення", "попереднього повернення",
                 "Попереднє повернення не пройшло, гроші не повернуто. Повторіть команду" };
    if (method == kVoid)
        return { "Попереднє скасування", "попереднього скасування",
                 "Попереднє скасування не пройшло, оплату не скасовано, вона чинна. Повторіть команду" };
    return { "Попередню операцію", "попередньої операції", nullptr };
}

/// Текст команди, чий свій запис не дав однозначного результату.
std::string UnclearText(const AcquiringIntent& intent, const SsiResponse& r, const Verdict& v) {
    if (v.success && intent.method == kVoid)
        return "Скасовано операцію з іншим RRN - звірте з терміналом";
    if (v.success) {
        const std::string amount = RecordAmount(r);
        return "Термінал схвалив операцію на іншу суму: "
            + (amount.empty() ? std::string("не розпізнано") : amount) + " замість " + intent.amount
            + ". Перевірте операцію на терміналі, перш ніж повторювати";
    }
    return "Термінал дав суперечливий результат"
        + (v.deviceCode.empty() ? std::string{} : " (код " + v.deviceCode + ")")
        + ". Перевірте операцію на терміналі, перш ніж повторювати";
}

// ---- маскування ----

constexpr int kMaxLogDepth = 32;   ///< глибшого в протоколі немає

enum class Mask { None, Pan, Track, Name };

Mask MaskOf(const std::string& key) {
    if (key == "pan") return Mask::Pan;
    if (key == "track2") return Mask::Track;
    if (key == "cardHolderName" || key == "firstName" || key == "familyName") return Mask::Name;
    return Mask::None;
}

std::string MaskText(const std::string& s, Mask mask) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        const bool digit = c >= '0' && c <= '9';
        const bool latin = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (mask == Mask::Pan) {
            const bool edge = s.size() > 10 && (i < 6 || i + 4 >= s.size());
            out += edge ? s[i] : '0';
        } else if (mask == Mask::Track) {
            out += digit ? '0' : s[i];
        } else if (c < 0x80) {
            out += latin ? 'A' : s[i];
        } else if (c >= 0xC0) {
            out += 'A';   // літера UTF-8 з кількох байтів - за першим із них, решту пропускаємо
        }
    }
    return out;
}

std::string LengthOnly(std::size_t bytes) { return "<" + std::to_string(bytes) + " байтів>"; }

std::string Dump(const nlohmann::ordered_json& j) {
    return j.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
}

/// mask успадковують усі вкладені значення: чутливе поле буває й не рядком.
void MaskNode(nlohmann::ordered_json& node, Mask mask) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it) {
            if (it.key() == "receipt") {
                it.value() = it.value().is_string()
                    ? LengthOnly(it.value().get_ref<const std::string&>().size()) : std::string("<не рядок>");
                continue;
            }
            const Mask own = MaskOf(it.key());
            MaskNode(it.value(), own == Mask::None ? mask : own);
        }
    } else if (node.is_array()) {
        for (auto& item : node) MaskNode(item, mask);
    } else if (mask != Mask::None && (node.is_string() || node.is_number())) {
        node = MaskText(node.is_string() ? node.get<std::string>() : node.dump(), mask);
    }
}
} // namespace

SsiAckVerdict SsiClassifyAck(const SsiResponse& response) {
    SsiAckVerdict v;
    if (!response.valid) return v;
    if (!response.error) {
        v.ack = SsiAck::Accepted;
        return v;
    }
    if (response.errorCode == "E22") {
        v.ack = SsiAck::Duplicate;
        return v;
    }
    v.ack = SsiAck::Rejected;
    if (response.errorCode == "E06")
        v.envelope = ResultEnvelope::Fail("DEVICE_BUSY", "Термінал зайнятий іншою операцією");
    else
        v.envelope = ResultEnvelope::Fail(
            response.errorCode == "E07" || response.errorCode == "E19" ? "BAD_INPUT" : "TERMINAL_ERROR",
            TerminalText(response, "Термінал не прийняв команду"));
    v.envelope.source = "terminal";
    v.envelope.deviceCode = response.errorCode;
    return v;
}

SsiLookupVerdict SsiClassifyLookup(const AcquiringIntent& intent, const SsiResponse& response) {
    if (!response.valid) return {};
    const std::string ownUid = Str(intent.fields, "transactionUid");
    const std::string uid = Str(response.params, "transactionUid");
    const std::string operation = Str(response.params, "originalTrnName");
    // Номер і метод - раніше за код: власний тайм-аут картки приходить з E21, як і «не знайдено».
    // Порожній номер не збігається ні з чим: його не має запис Echo.
    if (!ownUid.empty() && uid == ownUid && !operation.empty())
        return { operation == intent.method ? SsiLookup::Own : SsiLookup::UidTaken, {} };
    if (response.errorCode == "E06") return {};
    if (!uid.empty() || !operation.empty()) return { SsiLookup::None, {} };   // чужий запис
    if (!response.error || response.errorCode.empty()) return {};   // ні запису, ні коду - не розібрано
    if (response.errorCode == "E20" || response.errorCode == "E21") return { SsiLookup::None, {} };
    return { SsiLookup::OtherCode, response.errorCode };
}

SsiSearchVerdict SsiJudgeSearch(const AcquiringIntent& intent, const SsiResponse& byUid,
                                const SsiResponse& last, bool afterDuplicate) {
    const SsiLookupVerdict u = SsiClassifyLookup(intent, byUid);
    const SsiLookupVerdict l = SsiClassifyLookup(intent, last);
    const auto any = [&](SsiLookup kind) { return u.kind == kind || l.kind == kind; };
    const bool approvedByUid = u.kind == SsiLookup::Own && SsiIsSuccess(byUid);

    SsiSearchVerdict v;
    v.code = u.code.empty() ? l.code : u.code;
    // Схвалений запис за номером сильніший за неуспішний останній: інакше списані гроші стали б відмовою.
    if (l.kind == SsiLookup::Own && (!approvedByUid || SsiIsSuccess(last))) {
        v.kind = SsiLookup::Own;
        v.record = last;
        v.receiptIsOwn = true;
    } else if (l.kind == SsiLookup::NoAnswer) {
        if (approvedByUid) v.record = byUid;
    } else if (u.kind == SsiLookup::Own) {
        v.kind = SsiLookup::Own;
        v.record = byUid;
    } else if (u.kind == SsiLookup::NoAnswer) {
        // Лишається «без відповіді».
    } else if (any(SsiLookup::OtherCode)) {
        v.kind = SsiLookup::OtherCode;
    } else {
        v.kind = afterDuplicate && any(SsiLookup::UidTaken) ? SsiLookup::UidTaken : SsiLookup::None;
    }
    return v;
}

bool SsiIsSuccess(const SsiResponse& record) {
    if (!record.valid || record.error || !IsZeroCode(ResponseCode(record))) return false;
    const std::string result = TransactionResult(record);
    return result == "APPROVED_ONLINE" || result == "APPROVED_OFFLINE" || result == "APPROVED";
}

AcquiringOutcome SsiOutcomeOf(const AcquiringIntent& intent, const SsiResponse& record,
                              bool afterDuplicate, const std::string& receiptText) {
    const Verdict v = Judge(intent, record, afterDuplicate);
    const std::string code = v.code;
    if (code == "UNKNOWN_OUTCOME")
        return AcquiringOutcome::Unknown({}, MakeResolution(record, v), UnclearText(intent, record, v));

    ResultEnvelope env;
    env.ok = v.success;
    env.code = code;
    env.source = v.source;
    env.deviceCode = v.deviceCode;
    env.payload = RecordFields(record, v);
    env.payload["receiptText"] = receiptText;
    if (!v.success) env.description = TerminalText(record, FallbackText(code));
    if (v.protocolViolation) env.payload["protocolViolation"] = true;
    if (code == "PARTIAL_APPROVED") {
        env.payload["partial"] = true;
        env.payload["approvedAmount"] = env.payload["amount"];
        env.payload["requestedAmount"] = intent.amount;
    }
    return AcquiringOutcome::Known(std::move(env));
}

AcquiringResolution SsiResolutionOf(const AcquiringIntent& intent, const SsiResponse& record,
                                    bool afterDuplicate) {
    return MakeResolution(record, Judge(intent, record, afterDuplicate));
}

AcquiringResolution SsiNotFoundResolution(bool sameTarget) {
    return NoFacts(sameTarget ? "NOT_FOUND" : "TARGET_CHANGED");
}

AcquiringResolution SsiCodeResolution(const std::string& code) { return NoFacts(code); }

AcquiringOutcome SsiUidTakenOutcome() {
    ResultEnvelope env = ResultEnvelope::Fail("BAD_INPUT", "Номер операції вже використано іншою операцією");
    env.source = "terminal";
    env.deviceCode = "E22";
    return AcquiringOutcome::Known(std::move(env));
}

std::string SsiGateText(const AcquiringIntent& intent, const AcquiringResolution* resolution) {
    const MethodWords words = WordsOf(intent.method);
    if (!resolution)
        return std::string("Доля ") + words.genitive + " ще з'ясовується. Нову команду не виконано";

    const std::string& code = resolution->factsCode;
    if (code == "OK") {
        const std::string amount = Str(resolution->facts, "amount");
        const std::string invoice = Str(resolution->facts, "invoiceNumber");
        return std::string(words.approved) + " СХВАЛЕНО"
            + (amount.empty() ? std::string{} : ", сума " + amount + " грн")
            + (invoice.empty() ? std::string{} : ", чек " + invoice)
            + ". Нову команду не виконано";
    }
    const bool failed = code == "CANCELLED_ON_TERMINAL" || code == "BANK_DECLINED" || code == "TERMINAL_ERROR";
    if (failed && words.failed) return words.failed;
    // Решта кодів, зокрема незнайомі: чи рухались гроші, не доведено.
    return std::string("Результат ") + words.genitive
        + " не підтверджено. Перевірте операцію на терміналі, перш ніж повторювати";
}

bool SsiCanInterrupt(const std::string& status) {
    return status == "S02" || status == "S03" || status == "S08";
}

std::string SsiMaskForLog(const std::string& message) {
    // Глибоке вкладення відкидаємо ще під час розбору: рекурсія бібліотеки переповнила б стек.
    const auto shallow = [](int depth, nlohmann::ordered_json::parse_event_t, nlohmann::ordered_json&) {
        return depth <= kMaxLogDepth;
    };
    auto j = nlohmann::ordered_json::parse(message, shallow, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_structured()) return "не JSON " + LengthOnly(message.size());
    MaskNode(j, Mask::None);
    return Dump(j);
}

std::string SsiReportTotalsText(const nlohmann::ordered_json& params) {
    static constexpr struct { const char* key; const char* title; } kTotals[] = {
        { "totalSale",    "Оплати" },          { "totalRefund",  "Повернення" },
        { "totalVoid",    "Скасування" },      { "totalCash",    "Видача готівки" },
        { "totalPayment", "Платежі" },         { "totalFinAuth", "Завершення авторизації" },
    };
    std::string text;
    for (const auto& total : kTotals) {
        const std::string key = total.key;
        const std::string count = Str(params, (key + "Count").c_str());
        std::string amount;
        const bool hasAmount = TrySsiAmountFromWire(Str(params, (key + "Amount").c_str()), amount);
        if (count.empty() && !hasAmount) continue;
        if (!text.empty()) text += '\n';
        text += std::string(total.title) + ":";
        if (!count.empty()) text += " " + count;
        if (hasAmount) text += (count.empty() ? " " : ", ") + amount + " грн";
    }
    return text;
}
