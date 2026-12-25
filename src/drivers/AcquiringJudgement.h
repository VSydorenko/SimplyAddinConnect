#pragma once
// Вердикт фінансової операції (ADR-0021, docs/specs/2026-12-23-acquiring-standard-design.md §5.1): чи проведено
// саме її. Виносить драйвер, несе AcquiringReply. У JSON конверта вердикт не виходить.
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <nlohmann/json.hpp>
#include "../platform/ResultEnvelope.h"

enum class AcquiringVerdict {
    Review,     ///< компонента сама не дізнається; вирішує людина
    Approved,   ///< проведено саме цю операцію
    Rejected,   ///< доведено: ця операція грошей не рухала
    Pending     ///< ще з'ясовується
};

/// Автоскасування оплати, проведеної на іншу суму (§5.2.4). Веде його лише фасад, драйвер про нього не знає.
enum class AcquiringReversal {
    None,
    Pending    ///< долю скасування ще з'ясовують: покоління запису належить скасуванню, а не оплаті
};

/// Стан за замовчуванням - review, вирішує оператор: забути заповнити безпечно.
struct AcquiringJudgement {
    AcquiringVerdict verdict = AcquiringVerdict::Review;

    std::string              operation;   ///< sale | refund | void; порожнє клас заповнює за intent.method
    std::optional<long long> requested;   ///< запитана сума, копійки
    std::optional<long long> amount;      ///< фактична сума, копійки; порожньо - не названо, не розібрано або не наша

    // Поля результату (§5.1.5): лише коли операція доведено наша або чек схожий.
    std::string rrn;
    std::string invoiceNumber;
    std::string approvalCode;
    std::string pan;            ///< лише маска
    std::string dateTime;       ///< yyyy-MM-ddTHH:mm:ss, годинник термінала
    std::string terminalId;
    std::string merchantId;
    std::string receiptText;

    std::string    description;                             ///< готовий текст касиру: лише факти, без вказівок, що робити
    nlohmann::json diagnostic = nlohmann::json::object();   ///< для журналу 1С; рішень за ним не ухвалюють

    /// Термінал підтвердив саме цю команду, але не суму, рівну запитаній: назвав іншу, нерозбірливу або жодної. Лише у
    /// відповіді самої команди: після обриву автоскасування немає.
    bool otherAmountConfirmed = false;
    std::string amountText;              ///< сума словами термінала, коли її не розібрано; порожньо - розібрано або не названо
    AcquiringReversal reversal = AcquiringReversal::None;
    /// Лише за reversal == Pending, на мить обриву: текст оплати й що драйвер сказав про її скасування.
    std::string reversalPaymentText;
    std::string reversalDriverText;

    /// Реквізити посилання на оплату; усі порожні - посилання не видавати.
    struct Reference {
        std::string rrn;
        std::string approvalCode;
        std::string invoiceNumber;
        std::string terminalId;
        std::optional<long long> amount;   ///< фактична сума оплати, копійки; порожньо - невідома
    } reference;
};

/// Факти про КОМАНДУ, яких конверт не несе. Ставить лише AcquiringOperation.
struct AcquiringMarks {
    bool moneyUntouched = false;   ///< доведено: команда грошей не рухала
};

/// Конверт разом із вердиктом.
/// Копія через ResultEnvelope губить вердикт мовчки: змінну, повернення й гілки ?: на шляху від класу операції
/// до фасаду оголошувати саме цим типом.
struct AcquiringReply : ResultEnvelope {
    AcquiringReply() = default;
    /// Навмисно неявний: конверт без вердикту - це review.
    AcquiringReply(ResultEnvelope envelope) : ResultEnvelope(std::move(envelope)) {}

    AcquiringMarks     marks;
    /// Покоління операції, доля якої була невідома: за ним питають про неї далі. 0 - результат відомий одразу.
    std::uint64_t      generation = 0;
    std::string        reason;           ///< чому доля невідома; порожньо - одразу з'ясовано або результат відомий
    AcquiringJudgement judgement;
};

/// Чому вердикт review, коли решта тексту цього не каже: сам лише факт «чека немає» читається як «не проведено».
inline constexpr const char* kAcquiringUnproven = "чи проведено операцію, не доведено";

/// «X замість Y» для тексту касиру. Рядок «не названу терміналом суму» сталий: за ним у журналі шукають операції,
/// де термінал суми не назвав (спека §5.2.4). Суми рівні - пояснення про часткове схвалення.
std::string AcquiringAmountsText(const AcquiringJudgement& judgement);
/// Номер чека для тексту 22-24 або факт, що термінал його не назвав.
std::string AcquiringReceiptText(const std::string& invoiceNumber);

/// Термінал підтвердив саме цю команду, але не суму, рівну запитаній.
bool AcquiringChargedOtherAmount(const AcquiringReply& reply);
