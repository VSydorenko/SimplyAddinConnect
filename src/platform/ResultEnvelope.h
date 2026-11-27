#pragma once
// ResultEnvelope — уніфікований конверт результату операції драйвера (спека §3.1/§7).
#include <string>
#include <nlohmann/json.hpp>

struct ResultEnvelope {
    bool ok = false;
    std::string code;          ///< ЛИШЕ категорія компоненти ("OK", "TIMEOUT", "BANK_DECLINED", ...), не код пристрою
    std::string description;   ///< людиночитний опис
    nlohmann::json payload = nlohmann::json::object();  ///< корисне навантаження операції
    std::string deviceCode;    ///< сирий код пристрою як прийшов ("0005", "1001"); порожній, коли результат дала компонента
    std::string source;        ///< звідки результат: "bank" / "terminal" / "component"; Ok()/Fail() ставлять "component"

    /// Серіалізація для 1С (ПолучитьРезультатJSON): {ok, code, description, payload, deviceCode, source}.
    nlohmann::json ToJson() const;

    static ResultEnvelope Ok(nlohmann::json payload = nlohmann::json::object()) {
        return ResultEnvelope{ true, "OK", "", std::move(payload), "", "component" };
    }
    static ResultEnvelope Fail(std::string code, std::string description) {
        return ResultEnvelope{ false, std::move(code), std::move(description), nlohmann::json::object(), "", "component" };
    }
};
