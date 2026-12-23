#pragma once
#include "BpoFacadeBase.h"
#include "../drivers/IAcquiringDriver.h"
#include <functional>
#include <memory>
#include <string>

/// Семантика еквайрингу поверх контракту БПО. Протоколу НЕ знає: працює виключно
/// через IAcquiringDriver&. Ревізії теж не знає — розкладку параметрів платіжних
/// методів додає ревізійний шар (AcquiringBpo3004 / AcquiringBpo4000).
///
/// Тут: методи можливостей (ПараметрыТерминала для ru, ПечатьКвитанцийНаТерминале
/// для ua), ИтогиДняПоКартам, АварийнаяОтменаОперации, асинхронне розширення
/// і логіка VoidAsRefund.
class AcquiringFacadeBase : public BpoFacadeBase {
public:
    ~AcquiringFacadeBase() override;

protected:
    AcquiringFacadeBase();

    /// Фабрика драйвера протоколу — ЄДИНЕ, що перевизначає конкретний фасад.
    virtual std::unique_ptr<IAcquiringDriver> MakeDriver() const = 0;

    /// Драйвер створюється ЛІНИВО: віртуальний виклик у конструкторі базового класу
    /// пішов би не в нащадка. Перший доступ — уже з методу, покликаного 1С.
    IAcquiringDriver& Driver() const;
    AcquiringCapabilities Capabilities() const { return Driver().Capabilities(); }

    /// Реєструє еквайрингову половину. Ревізійний шар кличе її ПІСЛЯ
    /// RegisterSystemMethods() і ПЕРЕД своїми платіжними методами.
    void RegisterAcquiringMethods();

    // ---- операції для платіжних методів ревізійного шару ----
    ResultEnvelope RunPurchase(double amount);
    ResultEnvelope RunRefund(double amount, const OriginalRef& orig);
    /// Скасування. Якщо протокол має ВЛАСНУ операцію void — вона й правильна.
    /// Немає — за параметром `VoidAsRefund` (дефолт увімкнено) скасування виконується
    /// ПОВЕРНЕННЯМ з тим самим OriginalRef; вимкнений параметр → чесна відмова (§2.3.1 контракту).
    /// ⚠️ void і refund мають різну банківську семантику: void скасовує до звірки й
    /// сліду не лишає, refund створює зворотну транзакцію. Тому це видиме
    /// налаштування, а не зашите рішення.
    ResultEnvelope RunVoid(double amount, const OriginalRef& orig);

    /// ИдентификаторЗапроса живе одну команду (ADR-0007): його гасить КОЖЕН вихід фінансового методу, і тоді,
    /// коли команда до драйвера не дійшла, - інакше він прилип би до чужої. Ставити другим рядком, після
    /// TakeOriginalRef. Асинхронний метод після успішного старту кличе Release: драйвер забрав
    /// ідентифікатор на вході, у потоці викликача.
    class RequestIdGuard {
    public:
        explicit RequestIdGuard(IAcquiringDriver& driver) : driver_(&driver) {}
        ~RequestIdGuard() { if (driver_) driver_->SetRequestId(std::string(), false); }
        RequestIdGuard(const RequestIdGuard&) = delete;
        RequestIdGuard& operator=(const RequestIdGuard&) = delete;
        void Release() { driver_ = nullptr; }

    private:
        IAcquiringDriver* driver_;
    };

    // ---- вихідні реквізити (ADR-0017) ----
    /// Забрати значення сеттера УстановитьРеквизитыИсходнойОперации. Кличе КОЖЕН фінансовий метод
    /// ПЕРШИМ рядком, до CheckDeviceId: відбита команда теж спалює значення. Інакше воно дожило б до
    /// чужої команди й скасувало б не ту операцію.
    OriginalRef TakeOriginalRef();
    /// Звести сеттер із вхідними параметрами команди: порожнє поле береться з іншого джерела. Обидва
    /// непорожні й різні - false і BAD_INPUT у lastError: каса не знає, на яку операцію посилається.
    bool ResolveOriginalRef(const OriginalRef& fromSetter, OriginalRef fromCommand, OriginalRef& out);
    ResultEnvelope RunEmergencyVoid();
    ResultEnvelope RunDayTotals();
    /// Відмова «операція не підтримується обладнанням» у формі, якої вимагає ІТС §1.3.
    ResultEnvelope Unsupported(const std::string& method);

    // ---- гачки BpoFacadeBase ----
    DriverInfo BuildDriverInfo() const override;
    std::string BuildSettingsXml() const override;
    std::string BuildActionsXml() const override;
    bool AcceptEquipmentType(const std::string& value) const override;
    bool OpenDevice(std::string& deviceIdOut) override;
    void CloseDevice() override;
    bool ProbeDevice(std::string& resultOut, bool& demoOut) override;
    bool RunAction(const std::string& name) override;

private:
    void RegisterAsyncExtensions();
    /// Короткий нефінансовий запит до ЦІЛІ з поточних параметрів форми, без Подключить і без
    /// шкоди живому каналу: та сама ціль, що в активного з'єднання, - запит іде по ньому; інша
    /// (або з'єднання немає) - окремим тимчасовим драйвером, який тут же закривається.
    /// Спільний шлях ТестУстройства і ПолучитьСерийныйНомерТерминала.
    /// openFailed = true - тимчасовий драйвер не відкрився, повернуто конверт Open.
    ResultEnvelope RunOnTarget(const std::function<ResultEnvelope(IAcquiringDriver&)>& op,
                               bool& openFailed);
    /// Автоскасування часткового схвалення синхронної оплати (docs/architecture/bpo-contract.md §4.3):
    /// одна спроба CancelByReceipt, результат - конверт 22/23/24 з машинними полями.
    ResultEnvelope CancelPartialApproval(const ResultEnvelope& partial, double amount);
    bool VoidAsRefundEnabled() const { return ParamBool("VoidAsRefund", true); }

    mutable std::unique_ptr<IAcquiringDriver> driver_;   ///< лінива ініціалізація, див. Driver()
    /// Ключ ЦІЛІ активного з'єднання (IAcquiringDriver::TargetKey на момент вдалого
    /// OpenDevice). Аналог activeProfile_ сусіднього фасаду AddinLabelPrinter: за ним
    /// RunOnTarget розрізняє «перевіряю живий канал» і «параметри вже вказують на інше
    /// обладнання». Порожній = підключення не було.
    std::string activeTarget_;
    OriginalRef pendingOriginalRef_;   ///< від сеттера до входу наступного фінансового методу
};
