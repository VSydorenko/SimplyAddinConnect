#pragma once
// Пам'ять БПО-фасаду про фінансові операції (docs/specs/2026-12-23-acquiring-standard-design.md §5.2).
// Протоколу й 1С не знає. Лише потік 1С: фонове з'ясування сюди не пише, факти приносять відповіді драйвера.
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include "../drivers/AcquiringJudgement.h"

/// Операція, яку просила 1С. Типовий стан - review: забутий чи обірваний винятком запис піде на розбір.
struct AcquiringRecord {
    std::string              requestId;    ///< порожній - каса його не задала: такої операції за номером не знайти
    std::string              operation;    ///< sale | refund | void - що просила 1С, а не що пішло на дріт
    std::optional<long long> requested;    ///< запитана сума, копійки
    AcquiringJudgement       judgement;
    std::uint64_t            generation = 0;   ///< знімок драйвера про цю операцію; 0 - знімка немає

    int         number = 0;     ///< число БПО, яке дістала 1С
    std::string category;       ///< його категорія; порожня - команди в 1С не було (асинхронна операція)
    std::string reason;         ///< чому доля була невідома

    /// Оплата, чиє автоскасування ще з'ясовували: «X замість Y» і чек. Текстові гейта вони потрібні й тоді, коли скасування
    /// підтверджено, а полів у вердикті вже немає. Порожньо - generation належить самій операції.
    std::string reversalAmounts;
    std::string reversalInvoice;

    /// Каса повторила ідентифікатор, і клас операції відмовив: текст відмови. Підсумок далі - error.
    std::optional<std::string> repeatRefusal;

    /// Операція, що зупинила цю команду на гейті.
    std::shared_ptr<AcquiringRecord> previous;

    /// Чи відбити нову команду з цим ідентифікатором.
    bool ForbidsRepeat() const {
        return judgement.verdict != AcquiringVerdict::Rejected || judgement.reversal == AcquiringReversal::Done;
    }
};

/// Дві операції: остання і остання, яка при завершенні дістала pending чи review.
class AcquiringMemory {
public:
    using Ptr = std::shared_ptr<AcquiringRecord>;

    /// Порожній ідентифікатор не знаходить нічого.
    Ptr Find(const std::string& requestId) const;
    /// Новий запис стає останнім. Попередній запис із тим самим ідентифікатором забувається: він сховав би новий.
    Ptr Open(std::string requestId, std::string operation, long long requested);
    /// Команда завершилась, вердикт у записі остаточний для неї.
    void Close(const Ptr& record);
    /// Факти зі знімка драйвера: змінюють лише запис цього покоління, що досі pending. Знімок автоскасування вердикту
    /// оплаті не передає: підтверджене скасування - це rejected оплати.
    void Observe(const AcquiringReply& reply);
    /// Операція, про яку каже відповідь гейта. Асинхронної в пам'яті немає - її запис складається зі знімка.
    Ptr HolderOf(const AcquiringReply& held) const;

private:
    Ptr FindGeneration(std::uint64_t generation) const;

    Ptr last_;
    Ptr unresolved_;
};

/// «X замість Y» для тексту касиру. named - сума словами термінала, коли числа немає.
std::string AcquiringAmountsText(const AcquiringJudgement& judgement, const std::string& named = {});
/// Вердикт оплати, проведеної на іншу суму, за вердиктом її автоскасування (§5.2.4). Незавершене скасування тексту
/// не міняє, завершене пише власний.
void AcquiringSettleReversal(AcquiringJudgement& payment, AcquiringVerdict reversal);

/// Чому доля невідома - зі знімка у відповіді; порожньо - знімка немає.
std::string AcquiringOutcomeReason(const AcquiringReply& reply);
