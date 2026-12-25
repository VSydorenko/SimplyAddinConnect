#pragma once
// Адаптер драйвера SSI JSON до IAcquiringDriver (спека SSI §5.4). Хід і вердикт операції веде EcrSsiJsonDriver.
// Тут - параметри пристрою, вибір мерчанта, обрізання рядків 1С і чим скасовувати оплату (Void).
#include "../IAcquiringDriver.h"
#include "EcrSsiJsonDriver.h"

class EcrSsiJsonAcquiring : public IAcquiringDriver {
public:
    /// journalObject - номер об'єкта компоненти в журналі.
    explicit EcrSsiJsonAcquiring(unsigned journalObject = 0) : drv_({}, journalObject) {}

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
    /// Термінал скасовує лише всю оплату й лише свою. Власне скасування - коли посилання це доводить; решта - UNSUPPORTED
    /// (повернення за кодом авторизації) або BAD_INPUT, обидва до дроту.
    AcquiringReply Void(double amount, const OriginalRef& orig) override;
    AcquiringReply CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn) override;
    AcquiringReply DayTotals() override;
    ResultEnvelope Audit() override;
    std::string ReferenceProtocol() const override;

    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation) override;
    void SetRequestId(const std::string& id) override;

private:
    EcrSsiJsonDriver drv_;
    std::string terminalId_;       ///< terminalId мерчанта, обраного на Open
    std::string deviceIdentity_;   ///< за адресою й мерчантом останнього вдалого Open
};
