#include "../../core/pch.h"
#include "SsiCodec.h"
#include "../../platform/JsonDepth.h"

/**
 * @file SsiCodec.cpp
 * @brief Реалізація кодека SSI ECR JSON (спека SSI §5.2.2).
 */

namespace {
// Відсутнє поле - порожній рядок; присутнє не рядком - відмова.
bool TakeString(const nlohmann::ordered_json& j, const char* key, std::string& out) {
    const auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_string()) return false;
    out = it->get<std::string>();
    return true;
}
} // namespace

std::vector<uint8_t> SsiCodec::Request(const std::string& method,
                                       const nlohmann::ordered_json& params) {
    nlohmann::ordered_json j;
    j["method"] = method;
    if (!params.is_null() && !params.empty()) j["params"] = params;
    // replace: dump() за замовчуванням кидає на невалідному UTF-8.
    const std::string s = j.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
    return { s.begin(), s.end() };
}

std::string SsiCodec::RequestMethod(const std::vector<uint8_t>& payload) {
    const auto j = nlohmann::ordered_json::parse(payload.begin(), payload.end(), nullptr, /*allow_exceptions=*/false);
    std::string method;
    if (j.is_object()) TakeString(j, "method", method);
    return method;
}

SsiResponse SsiCodec::Parse(const std::vector<uint8_t>& frame) {
    SsiResponse bad;
    bad.raw.assign(frame.begin(), frame.end());

    if (!JsonDepthWithin(bad.raw, kSsiMaxJsonDepth)) return bad;   // до побудови дерева
    const auto j = nlohmann::ordered_json::parse(frame.begin(), frame.end(), nullptr,
                                                 /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) return bad;

    const auto method = j.find("method");
    const auto error = j.find("error");
    if (method == j.end() || !method->is_string()) return bad;
    if (error == j.end() || !error->is_boolean()) return bad;

    SsiResponse r = bad;
    r.method = method->get<std::string>();
    r.error = error->get<bool>();
    if (!TakeString(j, "errorCode", r.errorCode) ||
        !TakeString(j, "errorDescription", r.errorDescription) ||
        !TakeString(j, "status", r.status))
        return bad;

    const auto params = j.find("params");
    if (params != j.end()) {
        if (!params->is_object()) return bad;
        r.params = *params;
    }
    r.valid = true;
    return r;
}
