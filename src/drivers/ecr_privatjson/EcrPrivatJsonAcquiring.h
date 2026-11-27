#pragma once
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

    std::string Vendor() const override;
    std::string Model() const override;
    std::string DriverName() const override;
    std::string DriverDescription() const override;
    std::string SettingsXml() const override;
    AcquiringCapabilities Capabilities() const override;
    std::string TargetKey(const std::map<std::string, std::string>& params) const override;
    ResultEnvelope Probe() override;

    ResultEnvelope Purchase(double amount) override;
    ResultEnvelope Refund(double amount, const std::string& rrn) override;
    ResultEnvelope CancelByReceipt(const std::string& invoiceNumber) override;   ///< -> Withdrawal драйвера
    ResultEnvelope DayTotals() override;
    ResultEnvelope Audit() override;
    // Void/EmergencyVoid НЕ перевизначені: власних операцій протокол не має,
    // працює дефолтна чесна відмова (скасування фасад робить поверненням за RRN).

    bool StartPurchase(double amount) override;
    bool StartRefund(double amount, const std::string& rrn) override;
    int  OperationState() const override;
    bool TryGetOperationResult(ResultEnvelope& out) const override;
    int  LastStatus() const override;
    void CancelOperation() override;

    ResultEnvelope InquireLastOutcome() override;
    void SetRequestId(const std::string& id) override;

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
