#include "../core/pch.h"
#include "EcrSsiBpo4000.h"
#include "../drivers/ecr_ssijson/EcrSsiJsonAcquiring.h"
#include "../helpers/ServiceTools.h"
#include "FacadeHidingRules.h"

REGISTER_COMPONENT(u"ECRSSIBPO4000", EcrSsiBpo4000)

EcrSsiBpo4000::EcrSsiBpo4000() {
    REPORT_INFO("Ініціалізація БПО-фасаду еквайрингу SSI JSON, ревізія 4000");
}

std::unique_ptr<IAcquiringDriver> EcrSsiBpo4000::MakeDriver() const {
    return std::make_unique<EcrSsiJsonAcquiring>(JournalId());
}

const Hiding::Table& EcrSsiBpo4000::JournalRules() const { return FacadeHiding::AcquiringSsi(); }
