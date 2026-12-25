#include "../core/pch.h"
#include "ResultEnvelope.h"
#include "../helpers/ServiceTools.h"

ResultEnvelope ResultEnvelope::Fail(std::string code, const std::string& description) {
    ServiceTools::ForeignSplit text = ServiceTools::SplitForeign(description);
    return { false, std::move(code), std::move(text.clean), nlohmann::json::object(), "", text.foreign };
}
