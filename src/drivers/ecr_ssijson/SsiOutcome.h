#pragma once
// Вердикт за відповідями термінала SSI: чий це запис, яка категорія результату, які факти й текст
// дістане каса. Лише чисті функції: без мережі, годинника й журналу; жодна не кидає на чужих типах
// полів. Правила - docs/specs/2026-12-18-ssi-json-acquiring-design.md §5.3.4, §5.3.6, §5.3.7, §5.4.5, §6.1.
#include <optional>
#include <string>
#include <nlohmann/json.hpp>
#include "SsiCodec.h"
#include "../AcquiringOperation.h"

// «Немає відповіді» (тайм-аут, обрив, нерозібраний кадр) скрізь нижче - це SsiResponse з valid=false,
// тобто й SsiResponse{} за замовчуванням.

/// Що термінал відповів на саму фінансову команду.
enum class SsiAck {
    Unknown,     ///< відповіді немає: команда могла дійти, долю треба з'ясовувати
    Accepted,
    Rejected,    ///< не прийнято, гроші не рухались
    Duplicate    ///< E22: операція з цим номером уже є, результат треба прочитати
};
struct SsiAckVerdict {
    SsiAck         ack = SsiAck::Unknown;
    ResultEnvelope envelope;   ///< лише для Rejected
};
SsiAckVerdict SsiClassifyAck(const SsiResponse& response);

/// Що каже відповідь на пошук (GetResultByUid, GetLastResult).
enum class SsiLookup {
    NoAnswer,    ///< зокрема E06: термінал зайнятий, запису не показав
    Own,         ///< збіглися номер операції й метод
    UidTaken,    ///< номер наш, метод інший
    None,        ///< нашого запису немає
    OtherCode    ///< інша помилка без запису: ні «є», ні «немає»
};
struct SsiLookupVerdict {
    SsiLookup   kind = SsiLookup::NoAnswer;
    std::string code;   ///< лише для OtherCode
};
SsiLookupVerdict SsiClassifyLookup(const AcquiringIntent& intent, const SsiResponse& response);

/// Спільний вердикт обох запитів пошуку.
struct SsiSearchVerdict {
    SsiLookup                  kind = SsiLookup::NoAnswer;   ///< UidTaken - лише після E22, інакше None
    /// Свій запис. При NoAnswer - успішний запис за номером: він стає результатом, коли ліміт вичерпано.
    std::optional<SsiResponse> record;
    bool                       receiptIsOwn = false;   ///< GetLastReceipt належить нашій операції
    /// Код «іншої помилки», якщо її дав хоч один запит; при NoAnswer теж - для відліку сталості коду.
    std::string                code;
};
SsiSearchVerdict SsiJudgeSearch(const AcquiringIntent& intent, const SsiResponse& byUid,
                                const SsiResponse& last, bool afterDuplicate);

/// Правило успіху SSI (спека §5.0.5). Такий свій запис дозрілості не чекає, будь-який інший - чекає.
bool SsiIsSuccess(const SsiResponse& record);

/// Свій запис -> результат команди: відомий або «доля невідома» з фактами. record мусить бути Own.
/// receiptText - порожній, якщо чек не наш.
AcquiringOutcome SsiOutcomeOf(const AcquiringIntent& intent, const SsiResponse& record,
                              bool afterDuplicate, const std::string& receiptText);
/// Свій запис -> розв'язка для знімка; factsCode - та сама категорія, що дав би SsiOutcomeOf.
AcquiringResolution SsiResolutionOf(const AcquiringIntent& intent, const SsiResponse& record,
                                    bool afterDuplicate);
/// Розв'язка без фактів: NOT_FOUND, а на іншій цілі - TARGET_CHANGED.
AcquiringResolution SsiNotFoundResolution(bool sameTarget);
/// Розв'язка без фактів: термінал стало відповідає на пошук цим кодом.
AcquiringResolution SsiCodeResolution(const std::string& code);
/// SsiLookup::UidTaken після E22: команду не прийнято, номер належить іншій операції.
AcquiringOutcome SsiUidTakenOutcome();

/// Текст гейта про ПОПЕРЕДНЮ операцію; resolution == nullptr - ще невідомо.
std::string SsiGateText(const AcquiringIntent& intent, const AcquiringResolution* resolution);

/// Чи можна слати Interrupt у цьому стані термінала (S02, S03, S08).
bool SsiCanInterrupt(const std::string& status);

/// JSON повідомлення -> рядок для журналу без даних картки. Чек і не-JSON - лише довжина.
std::string SsiMaskForLog(const std::string& message);

/// Підсумки params відповіді GetLastReport; порожньо, якщо жодного не розпізнано.
std::string SsiReportTotalsText(const nlohmann::ordered_json& params);
