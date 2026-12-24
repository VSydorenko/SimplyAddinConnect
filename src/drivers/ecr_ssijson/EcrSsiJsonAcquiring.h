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
    std::string DeviceIdentity() const override;
    ResultEnvelope Probe() override;
    ResultEnvelope TerminalIdentity() override;

    AcquiringReply Purchase(double amount) override;
    AcquiringReply Refund(double amount, const OriginalRef& orig) override;
    AcquiringReply Void(double amount, const OriginalRef& orig) override;
    AcquiringReply CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn) override;
    AcquiringReply DayTotals() override;
    ResultEnvelope Audit() override;
    std::string ReferenceProtocol() const override;

    bool StartPurchase(double amount) override;
    bool StartRefund(double amount, const OriginalRef& orig) override;
    int  OperationState() const override;
    bool TryGetOperationResult(AcquiringReply& out) const override;
    int  LastStatus() const override;
    void CancelOperation() override;

    std::string StuckOutcomeAdvice() const override;
    AcquiringReply InquireLastOutcome() override;
    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation) override;
    void SetRequestId(const std::string& id, bool repeated) override;

private:
    EcrSsiJsonDriver drv_;
    std::string terminalId_;       ///< terminalId мерчанта, обраного на Open
    std::string deviceIdentity_;   ///< за адресою й мерчантом останнього вдалого Open
};
