#include "../../core/pch.h"
#include "SsiOutcome.h"
#include "SsiLink.h"
#include "SsiMoney.h"
#include "../AcquiringFields.h"
#include "../../platform/JsonDepth.h"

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

/// Форма коду помилки протоколу: E і дві цифри.
bool IsTerminalCode(const std::string& code) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    return code.size() == 3 && code[0] == 'E' && digit(code[1]) && digit(code[2]);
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

/// Сума запису у вигляді "1.00"; порожньо - не розібрано. Невід'ємне ціле число JSON - ті самі копійки, що рядок цифр.
std::string RecordAmount(const SsiResponse& r) {
    const auto it = r.params.find("transAmount");
    const bool whole = it != r.params.end() && it->is_number_integer();   // знак відхиляє TrySsiAmountFromWire
    std::string out;
    return TrySsiAmountFromWire(whole ? it->dump() : Str(r.params, "transAmount"), out) ? out : std::string{};
}

/// Сума словами термінала, коли її не розібрано (зокрема нуль і поле чужого типу); порожньо - розібрано або не названо.
std::string UnparsedAmount(const SsiResponse& r) {
    const auto it = r.params.find("transAmount");
    long long kopecks = 0;
    if (it == r.params.end() || it->is_null() || TryKopecks(RecordAmount(r), kopecks)) return {};
    if (it->is_string()) return AcquiringTrim(it->get<std::string>()).empty() ? std::string{} : it->get<std::string>();
    return it->dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
}

/// Чи назвав термінал суму. Нерозібрана - теж названа.
bool NamesAmount(const SsiResponse& r) { return !RecordAmount(r).empty() || !UnparsedAmount(r).empty(); }

/// Скасовано не ту оплату: RRN запису не дорівнює вихідному. Без вихідного RRN буває лише автоскасування.
bool VoidedOther(const AcquiringIntent& intent, const std::string& recordRrn) {
    const std::string rrn = Str(intent.fields, "rrn");
    return intent.method == kVoid && !rrn.empty() && rrn != recordRrn;
}

/// Сума запису рівна запитаній, для скасування ще й RRN вихідному. Не названа й не розібрана сума - незбіг: у записі живого
/// термінала порожня transAmount є лише в Echo.
bool MatchesIntent(const AcquiringIntent& intent, const SsiResponse& r) {
    if (VoidedOther(intent, Str(r.params, "rrn"))) return false;
    if (intent.method == kVoid && intent.amount.empty()) return true;   // автоскасування суми не називає (CancelByReceipt)
    long long approved = 0, requested = 0;
    return TryKopecks(RecordAmount(r), approved) && TryKopecks(intent.amount, requested) && approved == requested;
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
Verdict Judge(const AcquiringIntent& intent, const SsiResponse& r, SsiAck ack) {
    const std::string rc = ResponseCode(r);
    const std::string result = TransactionResult(r);
    Verdict v;
    v.success = SsiIsSuccess(r);
    v.deviceCode = r.errorCode.empty() ? rc : r.errorCode;

    if (v.success) {
        v.deviceCode = rc;
        v.matched = MatchesIntent(intent, r);
        if (v.matched) {
            v.code = "OK";
            v.source = "bank";
        } else if (!VoidedOther(intent, Str(r.params, "rrn")) && ack == SsiAck::Accepted) {
            // Вмикає у фасаді автоскасування оплати, для решти - число 23. Без підтвердження команди E22 не виключено, а тоді
            // номер належить уже проведеній операції, і скасували б її.
            v.code = "PARTIAL_APPROVED";
            v.source = "bank";
        }
    } else if (result.rfind("APPROVED", 0) == 0 || IsZeroCode(rc)) {
        // Схвалення, якому щось суперечить (у виміряних неуспіхах код порожній): ні успіх, ні відмова.
    } else if (result == "CANCELLED" || result == "CANCELLED_BEFORE_START") {
        v.code = "CANCELLED_ON_TERMINAL";
        v.source = "terminal";
    } else if (!rc.empty()) {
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

AcquiringResolution MakeResolution(const SsiResponse& r, const Verdict& v) {
    AcquiringResolution res;
    res.facts = RecordFields(r, v);
    res.facts["date"]              = Str(r.params, "date");
    res.facts["time"]              = Str(r.params, "time");
    res.facts["transactionResult"] = Str(r.params, "transactionResult");
    res.facts["merchant"]          = Str(r.params, "merchantId");
    res.facts["approved"]          = v.success && v.matched;
    res.facts["partial"]           = v.success && !v.matched;
    if (v.protocolViolation) res.facts["protocolViolation"] = true;
    res.factsOk = true;
    res.factsCode = v.code;
    res.terminalIdle = true;   // запис шукають у S00; після E22 - без GetStatus, S00 бачили перед відправкою
    // Те, чого facts не несуть, а вердикт потребує: форма facts - контракт із 1С.
    res.portData = { { "terminalId", Str(r.params, "terminalId") }, { "amountText", UnparsedAmount(r) },
                     { "deviceCode", v.deviceCode },
                     { "refusal", v.success ? std::string{} : TerminalText(r, FallbackText(v.code)) } };
    return res;
}

AcquiringResolution NoFacts(std::string code) {
    AcquiringResolution res;
    res.factsCode = std::move(code);
    res.terminalIdle = true;
    return res;
}

/// Назви операції для тексту касиру.
struct MethodWords {
    const char* approved;   ///< «<...> СХВАЛЕНО»
    const char* genitive;   ///< «доля <...>»
    const char* failed;     ///< чим скінчилась неуспішна, без заклику повторити; nullptr - стверджувати не можна
};

MethodWords WordsOf(const std::string& method) {
    if (method == "Purchase")
        return { "Попередню оплату", "попередньої оплати", "Попередня оплата не пройшла, гроші не списано" };
    if (method == "Refund")
        return { "Попереднє повернення", "попереднього повернення",
                 "Попереднє повернення не пройшло, гроші не повернуто" };
    if (method == kVoid)
        return { "Попереднє скасування", "попереднього скасування",
                 "Попереднє скасування не пройшло, оплату не скасовано, вона чинна" };
    return { "Попередню операцію", "попередньої операції", nullptr };
}

/// Текст команди, чий свій запис не дав однозначного результату.
std::string UnclearText(const AcquiringIntent& intent, const SsiResponse& r, const Verdict& v) {
    if (v.success && VoidedOther(intent, Str(r.params, "rrn")))
        return "Скасовано операцію з іншим RRN - звірте з терміналом";
    if (v.success && !NamesAmount(r))
        return "Операцію з цим номером схвалено, але суму термінал не назвав; запитано " + intent.amount
            + ". Перевірте операцію на терміналі, перш ніж повторювати";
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

enum class Mask { None, Pan, Track, Name, Expiry };

std::string Lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

/// lowKey - ключ малими літерами. Невиміряні варіанти назв маскуємо теж: зайва маска безпечна.
Mask MaskOf(const std::string& lowKey) {
    const auto has = [&](const char* part) { return lowKey.find(part) != std::string::npos; };
    if (lowKey.size() >= 3 && lowKey.compare(lowKey.size() - 3, 3, "pan") == 0) return Mask::Pan;
    if (has("track")) return Mask::Track;
    if (has("cardholder") || lowKey == "firstname" || lowKey == "familyname") return Mask::Name;
    if (has("expiry")) return Mask::Expiry;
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
        } else if (mask == Mask::Expiry) {
            out += digit ? '0' : s[i];
        } else if (c < 0x80) {   // Track: цифри й літери, бо track1 несе ім'я власника картки
            out += latin ? 'A' : digit && mask == Mask::Track ? '0' : s[i];
        } else if (c >= 0xC0) {
            out += 'A';   // літера UTF-8 з кількох байтів - за першим із них, решту пропускаємо
        }
    }
    return out;
}

/// Сила запису пошуку: чужий чи відсутній < чиста відмова < суперечливий < схвалений.
enum class Strength { NotOwn, Refused, Unclear, Approved };

Strength StrengthOf(const AcquiringIntent& intent, const SsiLookupVerdict& lookup, const SsiAskResult& reply,
                    SsiAck ack) {
    if (lookup.kind != SsiLookup::Own) return Strength::NotOwn;
    if (SsiIsSuccess(reply.response)) return Strength::Approved;
    return std::string("UNKNOWN_OUTCOME") == Judge(intent, reply.response, ack).code ? Strength::Unclear
                                                                                    : Strength::Refused;
}

std::string LengthOnly(std::size_t bytes) { return "<" + std::to_string(bytes) + " байтів>"; }

std::string Dump(const nlohmann::ordered_json& j) {
    return j.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
}

/// mask успадковують усі вкладені значення: чутливе поле буває й не рядком.
void MaskNode(nlohmann::ordered_json& node, Mask mask) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it) {
            const std::string key = Lower(it.key());
            if (key == "receipt") {
                it.value() = it.value().is_string()
                    ? LengthOnly(it.value().get_ref<const std::string&>().size()) : std::string("<не рядок>");
                continue;
            }
            const Mask own = MaskOf(key);
            MaskNode(it.value(), own == Mask::None ? mask : own);
        }
    } else if (node.is_array()) {
        for (auto& item : node) MaskNode(item, mask);
    } else if (mask != Mask::None && (node.is_string() || node.is_number())) {
        node = MaskText(node.is_string() ? node.get<std::string>() : node.dump(), mask);
    }
}

// ---- вердикт ----

/// Однозначна відмова: операція не вдалась, і відповідь термінала собі не суперечить.
bool IsCleanRefusal(const AcquiringResolution& resolution) {
    const std::string& code = resolution.factsCode;
    return (code == "CANCELLED_ON_TERMINAL" || code == "BANK_DECLINED" || code == "TERMINAL_ERROR")
        && !(resolution.facts.is_object() && resolution.facts.contains("protocolViolation"));
}

/// Поля результату й реквізити посилання зі свого успішного запису.
void FillResult(AcquiringJudgement& j, const AcquiringEvidence& evidence) {
    const nlohmann::json& facts = evidence.resolution->facts;
    const nlohmann::json& port = evidence.resolution->portData;
    long long kopecks = 0;
    if (TryKopecks(Str(facts, "amount"), kopecks)) j.amount = kopecks;
    else j.amountText = AcquiringPrintable(Str(port, "amountText"));
    j.rrn = AcquiringRrn(Str(facts, "rrn"));
    j.invoiceNumber = AcquiringInvoiceNumber(Str(facts, "invoiceNumber"));
    j.approvalCode = Str(facts, "approvalCode");
    j.pan = AcquiringMaskPan(Str(facts, "pan"));
    j.dateTime = AcquiringDateTime(Str(facts, "date"), Str(facts, "time"));
    j.terminalId = Str(port, "terminalId");
    j.merchantId = Str(facts, "merchant");
    // Після обриву чека не дочитуємо: вердикт мережею не ходить.
    if (evidence.envelope) j.receiptText = Str(evidence.envelope->payload, "receiptText");
    if (evidence.intent.method == "Purchase" && !AcquiringTrim(j.approvalCode).empty()
        && !AcquiringTrim(j.invoiceNumber).empty() && !AcquiringTrim(j.terminalId).empty())
        j.reference = { j.rrn, j.approvalCode, j.invoiceNumber, j.terminalId };
}

/// Що сталось, коли вирішує оператор; далі йде порада.
std::string ReviewText(const AcquiringEvidence& evidence, const std::string& code, const std::string& deviceCode) {
    const nlohmann::json none;
    const nlohmann::json& facts = evidence.resolution ? evidence.resolution->facts : none;
    if (facts.is_object() && facts.value("partial", false)) {   // правило успіху виконано, та операція не та
        if (VoidedOther(evidence.intent, Str(facts, "rrn"))) return "Термінал скасував операцію з іншим RRN";
        const std::string unparsed = AcquiringPrintable(Str(evidence.resolution->portData, "amountText"));
        if (!unparsed.empty())
            return "Термінал схвалив операцію, але її суму не розпізнано («" + unparsed + "»); запитано " + evidence.intent.amount + " грн";
        if (Str(facts, "amount").empty())
            return "Операцію з цим номером схвалено, але суму термінал не назвав; запитано " + evidence.intent.amount + " грн";
        return "Операцію з цим номером термінал провів на " + Str(facts, "amount") + " грн замість "
            + evidence.intent.amount + " грн";
    }
    if (code == "NOT_FOUND") return "Термінал не знає операції з цим номером";
    if (code == "TARGET_CHANGED") return "Касу перемкнено на інший термінал, і результату операції вже не з'ясувати";
    if (evidence.resolution && !facts.is_object()) return "Термінал не віддав результату операції (код " + code + ")";
    return "Термінал дав суперечливий результат операції"
        + (deviceCode.empty() ? std::string{} : " (код " + deviceCode + ")");
}

std::string AdviceFor(const std::string& method, const char* where = "терміналі") {
    return std::string("перевірте операцію на ") + where + ", не повторюйте "
        + (method == "Refund" ? "повернення" : method == kVoid ? "скасування" : "оплату");
}
} // namespace

SsiAckVerdict SsiClassifyAck(const SsiAskResult& reply) {
    const SsiResponse& response = reply.response;
    SsiAckVerdict v;
    if (reply.status == SsiAskStatus::TooLarge) {   // єдиний стан, де команда точно не пішла
        v.ack = SsiAck::Rejected;
        v.envelope = ResultEnvelope::Fail("BAD_INPUT", "Запит не вміщується в кадр протоколу");
        return v;
    }
    if (reply.status != SsiAskStatus::Answer || !response.valid) return v;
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

SsiLookupVerdict SsiClassifyLookup(const AcquiringIntent& intent, const SsiAskResult& reply) {
    if (reply.status == SsiAskStatus::NoAnswer || reply.status == SsiAskStatus::TooLarge) return {};
    const SsiResponse& response = reply.response;
    if (reply.status != SsiAskStatus::Answer || !response.valid) return { SsiLookup::Unusable, "BAD_RESPONSE" };

    const std::string ownUid = Str(intent.fields, "transactionUid");
    const std::string uid = Str(response.params, "transactionUid");
    const std::string operation = Str(response.params, "originalTrnName");
    // Номер і метод - раніше за код: власний тайм-аут картки приходить з E21, як і «не знайдено».
    // Порожній номер не збігається ні з чим: його не має запис Echo.
    const bool uidIsOurs = !ownUid.empty() && uid == ownUid;
    if (uidIsOurs && !operation.empty())
        return { operation == intent.method ? SsiLookup::Own : SsiLookup::UidTaken, {} };
    if (response.errorCode == "E06") return {};

    // Наш номер без методу або номер, якого не прочитати: запис може бути нашим, «немає» тут не доведено.
    const auto rawUid = response.params.find("transactionUid");
    const bool uidUnreadable = rawUid != response.params.end() && !rawUid->is_string();
    if (!uidIsOurs && !uidUnreadable) {
        if (!uid.empty() || !operation.empty()) return { SsiLookup::None, {} };   // чужий запис
        if (response.error && (response.errorCode == "E20" || response.errorCode == "E21"))
            return { SsiLookup::None, {} };
    }
    // Код чужої форми («OK», «BANK_DECLINED») у factsCode став би нашою категорією і змінив би текст гейта.
    return { SsiLookup::Unusable, IsTerminalCode(response.errorCode) ? response.errorCode : std::string("BAD_RESPONSE") };
}

SsiSearchVerdict SsiJudgeSearch(const AcquiringIntent& intent, const SsiAskResult& byUid,
                                const SsiAskResult& last, SsiAck ack) {
    const SsiLookupVerdict u = SsiClassifyLookup(intent, byUid);
    const SsiLookupVerdict l = SsiClassifyLookup(intent, last);
    const auto any = [&](SsiLookup kind) { return u.kind == kind || l.kind == kind; };
    const Strength byUidIs = StrengthOf(intent, u, byUid, ack);
    const Strength lastIs = StrengthOf(intent, l, last, ack);
    const bool approved = byUidIs == Strength::Approved || lastIs == Strength::Approved;

    SsiSearchVerdict v;
    v.code = l.code.empty() ? u.code : l.code;
    v.conflicting = approved && byUidIs != Strength::NotOwn && lastIs != Strength::NotOwn && byUidIs != lastIs;
    // Діє сильніший запис, де б він не був: інакше списані гроші стали б відмовою.
    if (lastIs != Strength::NotOwn && lastIs >= byUidIs) {
        v.record = last.response;
        v.receiptIsOwn = true;
    } else if (byUidIs != Strength::NotOwn) {
        v.record = byUid.response;
    }

    if (lastIs == Strength::Approved || (approved && l.kind != SsiLookup::NoAnswer)) {
        v.kind = SsiLookup::Own;
    } else if (any(SsiLookup::NoAnswer)) {
        // Несхваленому запису не віримо, доки другий запит мовчить: там міг бути схвалений.
        if (!approved) {
            v.record.reset();
            v.receiptIsOwn = false;
        }
    } else if (any(SsiLookup::Unusable)) {
        v.kind = SsiLookup::Unusable;
    } else if (v.record) {
        v.kind = SsiLookup::Own;
    } else {
        v.kind = ack == SsiAck::Duplicate && any(SsiLookup::UidTaken) ? SsiLookup::UidTaken : SsiLookup::None;
    }
    return v;
}

bool SsiIsSuccess(const SsiResponse& record) {
    if (!record.valid || record.error || !IsZeroCode(ResponseCode(record))) return false;
    const std::string result = TransactionResult(record);
    return result == "APPROVED_ONLINE" || result == "APPROVED_OFFLINE" || result == "APPROVED";
}

AcquiringOutcome SsiOutcomeOf(const AcquiringIntent& intent, const SsiResponse& record,
                              SsiAck ack, const std::string& receiptText) {
    const Verdict v = Judge(intent, record, ack);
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
        const std::string unparsed = UnparsedAmount(record);
        env.payload["approvedAmount"] = unparsed.empty() ? env.payload["amount"] : nlohmann::json(unparsed);
        env.payload["requestedAmount"] = intent.amount;
    }
    // Однозначна відмова грошей не рухала: непрочитана, вона нової команди не зупиняє.
    if (!v.success && !v.protocolViolation) return AcquiringOutcome::Refused(std::move(env));
    return AcquiringOutcome::Known(std::move(env), MakeResolution(record, v));
}

AcquiringResolution SsiResolutionOf(const AcquiringIntent& intent, const SsiResponse& record,
                                    SsiAck ack) {
    return MakeResolution(record, Judge(intent, record, ack));
}

AcquiringJudgement SsiJudgementOf(const AcquiringEvidence& evidence) {
    const AcquiringIntent& intent = evidence.intent;
    const ResultEnvelope* answer = evidence.envelope;
    const AcquiringResolution* resolution = evidence.resolution;
    const std::string code = answer ? answer->code : resolution ? resolution->factsCode : std::string{};
    const std::string deviceCode = answer ? answer->deviceCode
        : resolution ? Str(resolution->portData, "deviceCode") : std::string{};

    AcquiringJudgement j = AcquiringCommonJudgement(evidence);
    long long kopecks = 0;
    if (TryKopecks(intent.amount, kopecks)) j.requested = kopecks;
    if (answer) j.diagnostic["code"] = code;
    if (!deviceCode.empty()) j.diagnostic["deviceCode"] = deviceCode;
    if (resolution) j.diagnostic["factsCode"] = resolution->factsCode;

    if (j.verdict == AcquiringVerdict::Pending) {
        j.description = "Результат операції ще з'ясовується; " + AdviceFor(intent.method);
        return j;
    }
    if (j.verdict == AcquiringVerdict::Rejected) {   // ознака класу; термінал міг і не відповідати
        if (answer) j.description = answer->description;
        if (intent.method == kVoid && code == "TERMINAL_ERROR")
            j.description += " (можливо, цей чек скасували раніше)";
        return j;
    }

    const bool hasRecord = resolution && resolution->facts.is_object();
    if (hasRecord && code == "OK" && resolution->facts.value("approved", false)) {
        j.verdict = AcquiringVerdict::Approved;
        j.description = intent.method == "Refund" ? "Повернення проведено"
                      : intent.method == kVoid    ? "Оплату скасовано" : "Оплату схвалено";
        FillResult(j, evidence);
        return j;
    }
    if (hasRecord && !answer && IsCleanRefusal(*resolution)) {
        j.verdict = AcquiringVerdict::Rejected;
        j.description = Str(resolution->portData, "refusal");
        return j;
    }
    // PARTIAL_APPROVED - лише за підтвердженої команди (Judge): гроші списано саме за нею. Без підтвердження номер
    // міг належати вже проведеній операції, тож чужі реквізити у вердикт не потрапляють.
    if (hasRecord && code == "PARTIAL_APPROVED") {
        FillResult(j, evidence);
        j.otherAmountConfirmed = answer != nullptr;
    }
    // Операція - на попередньому терміналі; на підключеному зараз її не знайдуть і повторять.
    j.description = ReviewText(evidence, code, deviceCode) + "; "
        + (code == "TARGET_CHANGED" ? AdviceFor(intent.method, "ПОПЕРЕДНЬОМУ терміналі") : AdviceFor(intent.method));
    return j;
}

AcquiringResolution SsiNotFoundResolution(bool sameTarget) {
    return NoFacts(sameTarget ? "NOT_FOUND" : "TARGET_CHANGED");
}

AcquiringResolution SsiCodeResolution(const std::string& code) { return NoFacts(code); }

AcquiringOutcome SsiUidTakenOutcome() {
    ResultEnvelope env = ResultEnvelope::Fail("BAD_INPUT", "Номер операції вже використано іншою операцією");
    env.source = "terminal";
    env.deviceCode = "E22";
    return AcquiringOutcome::Refused(std::move(env));
}

namespace {
/// Чим закінчити текст гейта: факти про попередню операцію ті самі, дія касира - різна.
struct GateEndings {
    const char* held;     ///< що не виконано
    const char* retry;    ///< після неуспішної попередньої
    const char* check;    ///< після «перевірте операцію на терміналі,»
};
constexpr GateEndings kCommandGate{ "Нову команду не виконано", "Повторіть команду", "перш ніж повторювати" };
constexpr GateEndings kReportGate{ "Звірку не виконано, повторіть звірку", "Повторіть звірку",
                                   "потім повторіть звірку" };

std::string GateTextWith(const AcquiringIntent& intent, const AcquiringResolution* resolution,
                         const GateEndings& endings) {
    const MethodWords words = WordsOf(intent.method);
    if (!resolution)
        return std::string("Доля ") + words.genitive + " ще з'ясовується. " + endings.held;

    const std::string& code = resolution->factsCode;
    if (code == "OK") {
        const std::string amount = Str(resolution->facts, "amount");
        const std::string invoice = Str(resolution->facts, "invoiceNumber");
        return std::string(words.approved) + " СХВАЛЕНО"
            + (amount.empty() ? std::string{} : ", сума " + amount + " грн")
            + (invoice.empty() ? std::string{} : ", чек " + invoice)
            + ". " + endings.held;
    }
    if (IsCleanRefusal(*resolution) && words.failed) return std::string(words.failed) + ". " + endings.retry;
    // Решта кодів, зокрема незнайомі: чи рухались гроші, не доведено.
    return std::string("Результат ") + words.genitive
        + " не підтверджено. Перевірте операцію на терміналі, " + endings.check;
}
} // namespace

std::string SsiGateText(const AcquiringIntent& intent, const AcquiringResolution* resolution) {
    return GateTextWith(intent, resolution, kCommandGate);
}

std::string SsiReportGateText(const AcquiringIntent& intent, const AcquiringResolution* resolution,
                              int terminalStatus) {
    if (!resolution && terminalStatus == kSsiNeedsZReport)
        return "Доля попередньої операції невідома. Перевірте її на терміналі, "
               "потім зробіть Z-звіт на терміналі й повторіть звірку";
    return GateTextWith(intent, resolution, kReportGate);
}

bool SsiCanInterrupt(const std::string& status) {
    return status == "S02" || status == "S03" || status == "S08";
}

std::string SsiMaskForLog(const std::string& message) {
    auto j = JsonDepthWithin(message, kSsiMaxJsonDepth)   // до побудови дерева: рекурсія переповнила б стек
        ? nlohmann::ordered_json::parse(message, nullptr, /*allow_exceptions=*/false)
        : nlohmann::ordered_json(nlohmann::ordered_json::value_t::discarded);
    if (j.is_discarded() || !j.is_structured()) return "не розібрано " + LengthOnly(message.size());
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
