#pragma once
#include "AcquiringBpo4000.h"
#include <memory>
#include <string>
#include <vector>

/// БПО-фасад еквайрингу за протоколом SSI ECR JSON, ревізія інтерфейсу 4000.
/// Клас у 1С: "AddIn.<символьне ім'я>.ECRSSIBPO4000"; ім'я - за протоколом, не за банком.
class EcrSsiBpo4000 : public AcquiringBpo4000 {
public:
    static std::vector<std::u16string> names;
    EcrSsiBpo4000();

protected:
    std::unique_ptr<IAcquiringDriver> MakeDriver() const override;
    const Hiding::Table& JournalRules() const override;
};
