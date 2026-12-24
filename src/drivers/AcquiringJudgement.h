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
    Pending,   ///< долю скасування ще з'ясовують: покоління запису належить скасуванню, а не оплаті
    Done       ///< проведено й скасовано: вердикт rejected, а повторювати ідентифікатор однаково не можна
};

/// Стан за замовчуванням - review, вирішує оператор: забути заповнити безпечно.
struct AcquiringJudgement {
    AcquiringVerdict verdict = AcquiringVerdict::Review;
    bool             cashierMayConfirm = false;   ///< лише разом із Review: вирішує касир, а не оператор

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

    std::string    description;                             ///< готовий текст касиру
    nlohmann::json diagnostic = nlohmann::json::object();   ///< для журналу 1С; рішень за ним не ухвалюють

    /// Термінал підтвердив саме цю команду, але не суму, рівну запитаній: назвав іншу, нерозбірливу або жодної. Лише у
    /// відповіді самої команди: після обриву автоскасування немає.
    bool otherAmountConfirmed = false;
    std::string amountText;              ///< сума словами термінала, коли її не розібрано; порожньо - розібрано або не названо
    AcquiringReversal reversal = AcquiringReversal::None;

    /// Реквізити посилання на оплату; усі порожні - посилання не видавати.
    struct Reference {
        std::string rrn;
        std::string approvalCode;
        std::string invoiceNumber;
        std::string terminalId;
    } reference;
};

/// Факти про КОМАНДУ, яких конверт не несе. Ставить лише AcquiringOperation.
struct AcquiringMarks {
    bool heldByGate = false;       ///< зупинив гейт попередньої операції
    bool moneyUntouched = false;   ///< доведено: команда грошей не рухала
    bool repeatRefused = false;    ///< каса повторила ідентифікатор, команда на дріт не пішла
    bool Any() const { return heldByGate || moneyUntouched || repeatRefused; }
};

/// Конверт разом із вердиктом. ToJson успадковано без змін.
/// Копія через ResultEnvelope губить вердикт мовчки: змінну, повернення й гілки ?: на шляху від класу операції
/// до фасаду оголошувати саме цим типом.
struct AcquiringReply : ResultEnvelope {
    AcquiringReply() = default;
    /// Навмисно неявний: конверт без вердикту - це review.
    AcquiringReply(ResultEnvelope envelope) : ResultEnvelope(std::move(envelope)) {}

    AcquiringMarks     marks;
    /// Покоління знімка, про операцію якого judgement; 0 - вердикт про саму команду. Команда, яку зупинив гейт,
    /// несе покоління й вердикт ПОПЕРЕДНЬОЇ операції.
    std::uint64_t      generation = 0;
    AcquiringJudgement judgement;
};

/// «X замість Y» для тексту касиру. Рядок «не названу терміналом суму» сталий: за ним у журналі шукають операції,
/// де термінал суми не назвав (спека §5.2.4). Суми рівні - пояснення про часткове схвалення.
std::string AcquiringAmountsText(const AcquiringJudgement& judgement);

/// Термінал підтвердив саме цю команду, але не суму, рівну запитаній. Відповідь гейта несе вердикт ПОПЕРЕДНЬОЇ операції:
/// за ним скасували б чужу оплату або приписали б новій команді чужі гроші.
bool AcquiringChargedOtherAmount(const AcquiringReply& reply);

/// Конверт для JSON-методів 1С: гроші рухались, але не на запитану суму - ok:false, PARTIAL_APPROVED (спека §5.2.4).
/// Лише на самому виході до 1С: на ok:true драйвера стоять автоскасування й запобіжники фасаду.
ResultEnvelope AcquiringOutwardEnvelope(const AcquiringReply& reply);
