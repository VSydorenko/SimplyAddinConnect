#include "../core/pch.h"
#include "EcrSsiBpo3004.h"
#include "../drivers/ecr_ssijson/EcrSsiJsonAcquiring.h"
#include "../helpers/ServiceTools.h"
#include "FacadeHidingRules.h"

REGISTER_COMPONENT(u"ECRSSIBPO3004", EcrSsiBpo3004)

EcrSsiBpo3004::EcrSsiBpo3004() {
    REPORT_INFO("Ініціалізація БПО-фасаду еквайрингу SSI JSON, ревізія 3004");
}

std::unique_ptr<IAcquiringDriver> EcrSsiBpo3004::MakeDriver() const {
    return std::make_unique<EcrSsiJsonAcquiring>(JournalId());
}

const Hiding::Table& EcrSsiBpo3004::JournalRules() const { return FacadeHiding::AcquiringSsi(); }
