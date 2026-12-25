#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

/// Найглибше вкладення JSON від термінала: відповідь, чек. Глибшого в протоколі немає.
constexpr std::size_t kSsiMaxJsonDepth = 32;

/// Розібрана відповідь термінала SSI. Числа й рядки в params лишаються такими, як прийшли.
struct SsiResponse {
    bool valid = false;   ///< false - JSON непридатний; решті полів не вірити
    std::string method;
    bool error = false;
    std::string errorCode;
    std::string errorDescription;
    std::string status;
    nlohmann::ordered_json params = nlohmann::ordered_json::object();
    std::string raw;      ///< дані кадру як прийшли (заповнюється і за valid=false)
};

/// Кодек прикладного рівня SSI ECR JSON. Заголовком і LRC не оперує (це SsiFramer).
class SsiCodec {
public:
    /// {method[, params]} - UTF-8 без пробілів, ключі params у порядку додавання.
    /// Порожні params (null чи {}) - без ключа params.
    static std::vector<uint8_t> Request(const std::string& method,
                                        const nlohmann::ordered_json& params = nullptr);

    /// method запиту; не розібрано - порожньо. Не Parse: той вимагає поля error, якого запит не має.
    static std::string RequestMethod(const std::vector<uint8_t>& payload);

    /// Не кидає. valid=false: не JSON-об'єкт, вкладення понад 32 рівні, немає рядка method чи булевого error,
    /// або присутнє поле errorCode/errorDescription/status/params чужого типу.
    static SsiResponse Parse(const std::vector<uint8_t>& frame);
};
