#pragma once
#include <vector>
#include "../IAcquiringDriver.h"
#include "EcrPrivatJsonDriver.h"

/// Адаптер: протокол ПриватБанк JSON у контракті IAcquiringDriver.
/// Уся Privat-специфіка (рядок підключення, форма налаштувань, можливості
/// термінала) — тут; фасад про неї не знає.
class EcrPrivatJsonAcquiring : public IAcquiringDriver {
public:
    ResultEnvelope Open(const std::map<std::string, std::string>& params) override;
    void Close() override;
    bool IsConnected() const override;
    bool HasSomethingToClose() const override;

    std::string Vendor() const override;
    std::string Model() const override;
    std::string DriverName() const override;
    std::string DriverDescription() const override;
    std::string SettingsXml() const override;
    AcquiringCapabilities Capabilities() const override;
    std::string TargetKey(const std::map<std::string, std::string>& params) const override;
    ResultEnvelope Probe() override;
    /// GetTerminalInfo (§5.8) + getMaskList (§6.5) + ExtractSerialNumber.
    ResultEnvelope TerminalIdentity() override;

    /// Серійний номер з GetTerminalInfo.params.version (docs/architecture/ecrprivatjson.md §7.2).
    /// Протокол: «версія ПЗ термінала і мерчант + с/н термінала», межі мерчанта й номера не описано.
    /// Розбір: рівно два токени через пробіл; другий починається з РІВНО ОДНІЄЇ з масок `masks`
    /// (getMaskList) і довший за неї - тоді хвіст після маски. Будь-що інше - "" (не розібрано):
    /// ширину маски не вгадуємо, неоднозначність не розв'язуємо. Чиста функція; публічна для тесту.
    static std::string ExtractSerialNumber(const std::string& version, const std::vector<std::string>& masks);
    /// Маски з payload відповіді getMaskList: рядкові значення під числовими ключами, без порожніх.
    static std::vector<std::string> MasksFromPayload(const nlohmann::json& payload);

    AcquiringReply Purchase(double amount) override;
    /// На дріт іде лише orig.rrn. Порожній теж: протокол §5.2 його обов'язковим не називає.
    AcquiringReply Refund(double amount, const OriginalRef& orig) override;
    AcquiringReply CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn) override;   ///< -> Withdrawal драйвера
    AcquiringReply DayTotals() override;
    ResultEnvelope Audit() override;
    std::string ReferenceProtocol() const override;
    // Void/EmergencyVoid НЕ перевизначені: власних операцій протокол не має,
    // працює дефолтна чесна відмова (скасування фасад робить поверненням за RRN).

    bool StartPurchase(double amount) override;
    bool StartRefund(double amount, const OriginalRef& orig) override;
    int  OperationState() const override;
    bool TryGetOperationResult(AcquiringReply& out) const override;
    int  LastStatus() const override;
    void CancelOperation() override;

    AcquiringReply InquireLastOutcome() override;
    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation) override;
    void SetRequestId(const std::string& id, bool repeated) override;

private:
    static std::string BuildConnectionString(const std::map<std::string, std::string>& params);
    /// Валідація параметра MerchantIndex (docs/architecture/ecrprivatjson.md §6.9): порожній або ціле >= 1.
    /// true - значення прийнято, `normalized` - канонічний запис ("" для порожнього).
    static bool ParseMerchantIndex(const std::map<std::string, std::string>& params, std::string& normalized);
    /// extra для платіжних запитів драйвера: {"merchantId": знімок}; порожній знімок - порожній об'єкт
    /// (драйвер підставить "0", як і раніше).
    nlohmann::json MerchantExtra() const;
    /// Знімок MerchantIndex, зроблений в Open. Порожній = "0" на дроті. У TargetKey НЕ входить.
    std::string merchantIndex_;
    EcrPrivatJsonDriver drv_;
};
