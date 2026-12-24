#pragma once
// Вердикт за відповідями термінала SSI: чий це запис, яка категорія результату, які факти й текст
// дістане каса. Лише чисті функції: без мережі й годинника; жодна не кидає на чужих типах полів. У журнал - лише
// WARN про задовгий реквізит (AcquiringFields). Правила - docs/specs/2026-12-18-ssi-json-acquiring-design.md §5.3.4,
// §5.3.6, §5.3.7, §5.4.5, §6.1; вердикт - docs/specs/2026-12-23-acquiring-standard-design.md §5.1.
#include <optional>
#include <string>
#include <nlohmann/json.hpp>
#include "SsiCodec.h"
#include "../AcquiringOperation.h"

struct SsiAskResult;   // SsiLink.h: «не прийшло» і «прийшло непридатне» - різні стани

/// Що термінал відповів на саму фінансову команду. Стан потрібен і під час з'ясування: зберігає його драйвер.
enum class SsiAck {
    Unknown,     ///< відповіді немає або вона непридатна: команда могла дійти, долю треба з'ясовувати
    Accepted,
    Rejected,    ///< не прийнято, гроші не рухались
    Duplicate    ///< E22: операція з цим номером уже є, результат треба прочитати
};
struct SsiAckVerdict {
    SsiAck         ack = SsiAck::Unknown;
    ResultEnvelope envelope;   ///< лише для Rejected
};
SsiAckVerdict SsiClassifyAck(const SsiAskResult& reply);

/// Що каже відповідь на пошук (GetResultByUid, GetLastResult).
enum class SsiLookup {
    NoAnswer,    ///< не прийшла або E06: термінал зайнятий, запису не показав
    Own,         ///< збіглися номер операції й метод
    UidTaken,    ///< номер наш, метод інший
    None,        ///< нашого запису немає
    Unusable     ///< прийшла, але не каже ні «є», ні «немає»
};
struct SsiLookupVerdict {
    SsiLookup   kind = SsiLookup::NoAnswer;
    std::string code;   ///< лише для Unusable: код термінала (E і дві цифри) або BAD_RESPONSE
};
SsiLookupVerdict SsiClassifyLookup(const AcquiringIntent& intent, const SsiAskResult& reply);

/// Спільний вердикт обох запитів пошуку: byUid - GetResultByUid, last - GetLastResult.
struct SsiSearchVerdict {
    SsiLookup                  kind = SsiLookup::NoAnswer;   ///< UidTaken - лише після E22, інакше None
    /// Свій запис. При NoAnswer - успішний запис за номером: він стає результатом, коли ліміт вичерпано.
    /// При Unusable - свій несхвалений запис з іншого запиту: коли непридатні стали сталими, діє він, а не код.
    std::optional<SsiResponse> record;
    bool                       receiptIsOwn = false;   ///< GetLastReceipt належить нашій операції
    bool                       conflicting = false;    ///< свої записи суперечать: один схвалений, другий ні; діє схвалений
    /// Код останньої непридатної відповіді, якщо вона була; при NoAnswer теж - для відліку сталості.
    std::string                code;
};
SsiSearchVerdict SsiJudgeSearch(const AcquiringIntent& intent, const SsiAskResult& byUid,
                                const SsiAskResult& last, SsiAck ack);

/// Правило успіху SSI (спека §5.0.5). Такий свій запис дозрілості не чекає, будь-який інший - чекає.
bool SsiIsSuccess(const SsiResponse& record);

/// Свій запис -> результат команди: відомий або «доля невідома» з фактами. record мусить бути Own.
/// Відомий успіх і відмова з protocolViolation теж несуть розв'язку: гроші рухались або могли рухатись.
/// receiptText - порожній, якщо чек не наш. ack - відповідь на команду: без Accepted часткове схвалення не доведено.
AcquiringOutcome SsiOutcomeOf(const AcquiringIntent& intent, const SsiResponse& record,
                              SsiAck ack, const std::string& receiptText);
/// Свій запис -> розв'язка для знімка; factsCode - та сама категорія, що дав би SsiOutcomeOf.
AcquiringResolution SsiResolutionOf(const AcquiringIntent& intent, const SsiResponse& record,
                                    SsiAck ack);
/// Вердикт операції. Відповідь на команду й запис після обриву судяться за тими самими фактами запису:
/// свій запис доводить номер операції.
AcquiringJudgement SsiJudgementOf(const AcquiringEvidence& evidence);
/// Розв'язка без фактів: NOT_FOUND, а коли ціль уже інша - TARGET_CHANGED.
AcquiringResolution SsiNotFoundResolution(bool sameTarget);
/// Розв'язка без фактів: відповіді на пошук стало непридатні, code - код останньої.
AcquiringResolution SsiCodeResolution(const std::string& code);
/// SsiLookup::UidTaken після E22: команду не прийнято, номер належить іншій операції.
AcquiringOutcome SsiUidTakenOutcome();

/// Текст гейта про ПОПЕРЕДНЮ операцію; resolution == nullptr - ще невідомо.
std::string SsiGateText(const AcquiringIntent& intent, const AcquiringResolution* resolution);
constexpr int kSsiNeedsZReport = 6;   ///< S06
/// Текст гейта звірки: ті самі факти, але повторити просить звірку. terminalStatus - останній відомий стан
/// термінала (S06 -> 6, -1 - невідомий): у S06 невідома доля сама не з'ясується (спека §5.3.9, §5.4.5).
std::string SsiReportGateText(const AcquiringIntent& intent, const AcquiringResolution* resolution,
                              int terminalStatus);

/// Чи можна слати Interrupt у цьому стані термінала (S02, S03, S08).
bool SsiCanInterrupt(const std::string& status);

/// JSON повідомлення -> рядок для журналу без даних картки. Чек і не-JSON - лише довжина.
std::string SsiMaskForLog(const std::string& message);

/// Підсумки params відповіді GetLastReport; порожньо, якщо жодного не розпізнано.
std::string SsiReportTotalsText(const nlohmann::ordered_json& params);
