#pragma once
// Пам'ять БПО-фасаду про фінансові операції (docs/specs/2026-12-23-acquiring-standard-design.md §5.2).
// Протоколу й 1С не знає. Лише потік 1С: фонове з'ясування сюди не пише, факти приносять відповіді драйвера.
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "../drivers/AcquiringJudgement.h"

/// Операція, яку просила 1С. Типовий стан - review: обірваний винятком запис піде на розбір.
struct AcquiringRecord {
    std::string              requestId;
    std::string              operation;    ///< sale | refund | void - що просила 1С, а не що пішло на дріт
    std::optional<long long> requested;    ///< запитана сума, копійки; порожньо - 1С передала не число
    AcquiringJudgement       judgement;
    /// Операція драйвера з невідомою долею: за ним питають далі. 0 - немає. За judgement.reversal == Pending - скасування,
    /// а не самої оплати.
    std::uint64_t            generation = 0;

    int         number = 0;     ///< число БПО, яке дістала 1С
    std::string category;       ///< його категорія
    std::string reason;         ///< чому доля була невідома

    /// Каса повторила ідентифікатор, і клас операції відмовив: текст відмови. Підсумок далі - error.
    std::optional<std::string> repeatRefusal;

    /// Чи відбити нову команду з цим ідентифікатором.
    bool ForbidsRepeat() const {
        return judgement.verdict != AcquiringVerdict::Rejected || judgement.reversal == AcquiringReversal::Done;
    }
    /// Свіжа відповідь драйвера про долю: змінює лише pending і лише свого покоління. Доля досі невідома - оновлює текст:
    /// драйвер називає факт на мить питання.
    void Observe(const AcquiringReply& reply);
};

/// Операції за ідентифікатором каси. Скільки їх і яку забути - правило AcquiringOperation::kRemembered, одне на клас і
/// фасад: найстаршу з відомою долею, а коли таких немає - найстаршу.
class AcquiringMemory {
public:
    using Ptr = std::shared_ptr<AcquiringRecord>;

    /// Порожній ідентифікатор не знаходить нічого.
    Ptr Find(const std::string& requestId) const;
    /// Новий запис. Попередній із тим самим ідентифікатором забувається: він сховав би новий. Запису без ідентифікатора
    /// пам'ять не тримає: спитати про нього нічим, а місце він забрав би.
    Ptr Open(std::string requestId, std::string operation, std::optional<long long> requested);

private:
    std::vector<Ptr> records_;   ///< за порядком команд; ідентифікатори різні
};

/// Вердикт оплати, проведеної на іншу суму, за вердиктом її автоскасування (§5.2.4). driverText - що драйвер каже про
/// скасування тепер. Незавершене скасування лишає текст оплати й додає до нього новий факт драйвера, завершене пише
/// власний.
void AcquiringSettleReversal(AcquiringJudgement& payment, AcquiringVerdict reversal, const std::string& driverText);
