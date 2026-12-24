#include "../core/pch.h"
#include "ResultEnvelope.h"
#include "../helpers/ServiceTools.h"

nlohmann::json ResultEnvelope::ToJson() const {
    nlohmann::json j;
    j["ok"] = ok;
    j["code"] = code;
    j["description"] = description;
    j["payload"] = payload;
    j["deviceCode"] = deviceCode;
    j["source"] = source;
    return j;
}

ResultEnvelope ResultEnvelope::Fail(std::string code, const std::string& description) {
    ServiceTools::ForeignSplit text = ServiceTools::SplitForeign(description);
    return { false, std::move(code), std::move(text.clean), nlohmann::json::object(), "", "component", text.foreign };
}
