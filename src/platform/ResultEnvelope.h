#pragma once
// ResultEnvelope — єдиний конверт результату операції драйвера (docs/architecture/device-core.md §7.1).
#include <string>
#include <nlohmann/json.hpp>

struct ResultEnvelope {
    bool ok = false;
    std::string code;          ///< ЛИШЕ категорія компоненти ("OK", "TIMEOUT", "BANK_DECLINED", ...), не код пристрою
    std::string description;   ///< людиночитний опис
    nlohmann::json payload = nlohmann::json::object();  ///< корисне навантаження операції
    std::string deviceCode;    ///< сирий код пристрою як прийшов ("0005", "1001"); порожній, коли результат дала компонента
    /// У description є чужий текст (ServiceTools::Foreign): журнал пише замість усього description позначку.
    bool foreign = false;

    static ResultEnvelope Ok(nlohmann::json payload = nlohmann::json::object()) {
        return ResultEnvelope{ true, "OK", "", std::move(payload), "" };
    }
    /// description може мати фрагменти ServiceTools::Foreign: у конверт іде чистий текст і ознака foreign.
    static ResultEnvelope Fail(std::string code, const std::string& description);
};
