#pragma once
#include "AcquiringBpo3004.h"
#include <memory>
#include <string>
#include <vector>

/// БПО-фасад еквайрингу за протоколом SSI ECR JSON, ревізія інтерфейсу 3004.
/// Клас у 1С: "AddIn.<символьне ім'я>.ECRSSIBPO3004"; ім'я - за протоколом, не за банком.
class EcrSsiBpo3004 : public AcquiringBpo3004 {
public:
    static std::vector<std::u16string> names;
    EcrSsiBpo3004();

protected:
    std::unique_ptr<IAcquiringDriver> MakeDriver() const override;
    const Hiding::Table& JournalRules() const override;
};
