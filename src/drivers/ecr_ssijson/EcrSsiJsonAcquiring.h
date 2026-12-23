#pragma once
// Адаптер драйвера SSI JSON до IAcquiringDriver (спека SSI §5.4). Правил про гроші тут немає: їх веде
// EcrSsiJsonDriver. Тут - параметри пристрою, вибір мерчанта й обрізання рядків 1С.
#include "../IAcquiringDriver.h"
#include "EcrSsiJsonDriver.h"

class EcrSsiJsonAcquiring : public IAcquiringDriver {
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
    ResultEnvelope TerminalIdentity() override;

    ResultEnvelope Purchase(double amount) override;
    ResultEnvelope Refund(double amount, const OriginalRef& orig) override;
    ResultEnvelope Void(double amount, const OriginalRef& orig) override;
    ResultEnvelope CancelByReceipt(const std::string& invoiceNumber) override;
    ResultEnvelope DayTotals() override;
    ResultEnvelope Audit() override;

    bool StartPurchase(double amount) override;
    bool StartRefund(double amount, const OriginalRef& orig) override;
    int  OperationState() const override;
    bool TryGetOperationResult(ResultEnvelope& out) const override;
    int  LastStatus() const override;
    void CancelOperation() override;

    ResultEnvelope InquireLastOutcome() override;
    void SetRequestId(const std::string& id) override;

private:
    EcrSsiJsonDriver drv_;
    std::string terminalId_;   ///< terminalId мерчанта, обраного на Open
};
