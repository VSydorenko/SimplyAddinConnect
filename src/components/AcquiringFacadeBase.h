#pragma once
#include "AcquiringMemory.h"
#include "BpoFacadeBase.h"
#include "../drivers/IAcquiringDriver.h"
#include <functional>
#include <memory>
#include <optional>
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
    /// пішов би не в нащадка. Перший доступ — після конструктора (JournalProtocol з CreateObject).
    IAcquiringDriver& Driver() const;
    AcquiringCapabilities Capabilities() const { return Driver().Capabilities(); }

    /// Реєструє еквайрингову половину. Ревізійний шар кличе її ПІСЛЯ
    /// RegisterSystemMethods() і ПЕРЕД своїми платіжними методами.
    void RegisterAcquiringMethods();

    // ---- платіжна команда ревізійного шару ----
    /// Що просить 1С. Ревізія лише розкладає сюди параметри своєї сигнатури.
    struct PaymentCommand {
        enum class Kind { Sale, SaleWithCash, Refund, Void };
        Kind        kind = Kind::Sale;
        std::string deviceId;
        std::optional<double> amount;      ///< порожньо - 1С передала не число: відмова до драйвера
        OriginalRef original{};             ///< повернення й скасування: вхідні СсылочныйНомер, КодАвторизации, НомерЧека
        /// Скасування 4000: СуммаОригинальнойОперации. 0 - не задано, > 0 - часткове, порожньо - передано не число.
        std::optional<double> originalAmount = 0.0;
    };
    /// Заповнення OUT-параметрів; кличеться лише за Истина. Суму брати з judgement.amount, а не з payload:
    /// термінал пише ту саму суму по-різному, "100,50" чи "1 000.50" (спека стандарту §5.2.4).
    using FillOut = std::function<void(const AcquiringReply&)>;
    /// ЄДИНИЙ вхід платіжних методів 1С обох ревізій: пам'ять операцій (спека стандарту §5.2), відмови до драйвера,
    /// команда, lastError. Повертає Истина лише за вердикту approved.
    bool RunPayment(const PaymentCommand& command, const FillOut& fillOut);
    /// Підсумок операції рядком JSON (§5.2.2). lastError НЕ чіпає, винятків не кидає.
    std::string OperationSummary(const std::string& requestId);

    AcquiringReply RunPurchase(double amount);
    AcquiringReply RunRefund(double amount, const OriginalRef& orig);
    /// Скасування. Якщо протокол має ВЛАСНУ операцію void — вона й правильна.
    /// Немає — за параметром `VoidAsRefund` (дефолт увімкнено) скасування виконується
    /// ПОВЕРНЕННЯМ з тим самим OriginalRef; вимкнений параметр → чесна відмова (§2.3.1 контракту).
    /// ⚠️ void і refund мають різну банківську семантику: void скасовує до звірки й
    /// сліду не лишає, refund створює зворотну транзакцію. Тому це видиме
    /// налаштування, а не зашите рішення.
    AcquiringReply RunVoid(double amount, const OriginalRef& orig);

    /// ИдентификаторЗапроса живе одну команду (ADR-0007). До драйвера він потрапляє безпосередньо перед нею, а
    /// гасить його КОЖЕН вихід, і тоді, коли драйвер його не забрав, - інакше він прилип би до чужої команди.
    /// Асинхронний метод після успішного старту кличе Release: драйвер забрав ідентифікатор на вході,
    /// у потоці викликача.
    class RequestIdGuard {
    public:
        RequestIdGuard(IAcquiringDriver& driver, const std::string& id, bool repeated) : driver_(&driver) {
            driver.SetRequestId(id, repeated);
        }
        ~RequestIdGuard() { if (driver_) driver_->SetRequestId(std::string(), false); }
        RequestIdGuard(const RequestIdGuard&) = delete;
        RequestIdGuard& operator=(const RequestIdGuard&) = delete;
        void Release() { driver_ = nullptr; }

    private:
        IAcquiringDriver* driver_;
    };

    // ---- значення сеттерів для однієї команди (ADR-0007, ADR-0017) ----
    /// Що каса передала УстановитьРеквизитыИсходнойОперации.
    struct SetterRef {
        OriginalRef fields;      ///< окремі ключі - для оплат, проведених до стандарту
        std::string reference;   ///< непрозоре посилання (ADR-0022), як прийшло; придатність судить команда
        bool unreadable = false; ///< сеттер відповів Ложь на непорожній рядок: команда без реквізитів не йде
    };
    /// Забрати реквізити УстановитьРеквизитыИсходнойОперации й ИдентификаторЗапроса. Кличе КОЖЕН фінансовий
    /// метод ПЕРШИМИ рядками, до CheckDeviceId: відбита команда теж спалює значення. Інакше вони дожили б до
    /// чужої команди й скасували б не ту операцію.
    SetterRef TakeOriginalRef();
    std::string TakeRequestId();
    /// ЄДИНА точка, де повернення й скасування, синхронні й асинхронні, дізнаються вихідну операцію. Зводить посилання,
    /// ключі сеттера й параметри команди: порожнє поле береться з іншого джерела, рядок із самих пробілів - порожній.
    /// false і BAD_INPUT у lastError: непорожні різні (каса не знає, на яку операцію посилається) або посилання
    /// непридатне (спека стандарту §5.3.3).
    bool ResolveOriginalRef(PaymentCommand::Kind kind, const SetterRef& fromSetter, OriginalRef fromCommand, OriginalRef& out);
    ResultEnvelope RunEmergencyVoid();
    AcquiringReply RunDayTotals();
    /// Відмова «операція не підтримується обладнанням» у формі, якої вимагає ІТС §1.3.
    ResultEnvelope Unsupported(const std::string& method);

    std::string JournalProtocol() const override { return Driver().ReferenceProtocol(); }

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
    /// Відмови до драйвера й сама команда. Запису в пам'яті не чіпає.
    AcquiringReply ConductPayment(const PaymentCommand& command, const SetterRef& fromSetter,
                                  const std::string& requestId, bool repeated);
    /// Сума без частки копійки; інакше false і BAD_INPUT у lastError. ЄДИНА перевірка для синхронних і асинхронних команд.
    bool AcceptAmount(const std::optional<double>& amount);
    /// Реквізити з посилання; порожнє посилання - порожні. Непорожній рядок - текст відмови касиру, без вмісту посилання.
    std::string ReadReference(PaymentCommand::Kind kind, const SetterRef& fromSetter, OriginalRef& out) const;
    /// lastError і запис за відповіддю команди; record == nullptr - повтор ідентифікатора, запис належить першій
    /// операції. ЄДИНЕ місце, де відповідь стає Истина чи Ложь.
    bool ConcludePayment(const PaymentCommand& command, const AcquiringReply& reply,
                         const AcquiringMemory::Ptr& record);
    /// Гейт тримає автоскасування, про яке каса не знає: текст драйвера про «попереднє скасування» замінити текстом про
    /// оплату, якій воно належить. Кличеться після Observe. notDone, retry - що не виконано і що повторити.
    void ExplainHeldReversal(AcquiringReply& reply, const char* notDone, const char* retry) const;
    /// lastError уже поставлено, до драйвера не дійшло: те саме відповіддю з вердиктом rejected.
    AcquiringReply RefusedByLastError() const;
    /// Одна спроба з'ясувати долю операції, що досі pending; для решти вердиктів драйвера не питає.
    void RefreshPending(AcquiringRecord& record);
    /// Короткий нефінансовий запит до ЦІЛІ з поточних параметрів форми, без Подключить і без
    /// шкоди живому каналу: та сама ціль, що в активного з'єднання, - запит іде по ньому; інша
    /// (або з'єднання немає) - окремим тимчасовим драйвером, який тут же закривається.
    /// Спільний шлях ТестУстройства і ПолучитьСерийныйНомерТерминала.
    /// openFailed = true - тимчасовий драйвер не відкрився, повернуто конверт Open.
    ResultEnvelope RunOnTarget(const std::function<ResultEnvelope(IAcquiringDriver&)>& op,
                               bool& openFailed);
    /// Автоскасування синхронної оплати, проведеної на іншу суму (docs/architecture/bpo-contract.md §4.3):
    /// одна спроба CancelByReceipt, результат - конверт 22/23/24 з машинними полями й вердикт ОПЛАТИ. generation
    /// відповіді, коли він є, - знімка скасування.
    AcquiringReply CancelPartialApproval(const AcquiringReply& payment, double amount);
    /// Повернення чи власне скасування, проведене на іншу суму: 23 без зворотної команди (docs/architecture/bpo-contract.md §4.3).
    AcquiringReply NotReversible(const AcquiringReply& answer, double amount);
    static ResultEnvelope PartialEnvelope(const char* category, const std::string& text, const AcquiringReply& answer,
                                          double amount, const std::string& cancelCode);
    static std::string ActualAmount(const AcquiringReply& answer);
    bool VoidAsRefundEnabled() const { return ParamBool("VoidAsRefund", true); }

    mutable std::unique_ptr<IAcquiringDriver> driver_;   ///< лінива ініціалізація, див. Driver()
    /// Ключ ЦІЛІ активного з'єднання (IAcquiringDriver::TargetKey на момент вдалого
    /// OpenDevice). Аналог activeProfile_ сусіднього фасаду AddinLabelPrinter: за ним
    /// RunOnTarget розрізняє «перевіряю живий канал» і «параметри вже вказують на інше
    /// обладнання». Порожній = підключення не було.
    std::string activeTarget_;
    SetterRef pendingOriginalRef_;     ///< від сеттера до входу наступного фінансового методу
    std::string pendingRequestId_;     ///< так само ИдентификаторЗапроса
    AcquiringMemory memory_;           ///< переживає Отключить, Подключить і зміну налаштувань
};
