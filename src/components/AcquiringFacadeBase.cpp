#include "../core/pch.h"
#include "AcquiringFacadeBase.h"
#include "../helpers/ServiceTools.h"
#include "../platform/MoneyFormat.h"
#include <utility>

AcquiringFacadeBase::AcquiringFacadeBase() = default;

AcquiringFacadeBase::~AcquiringFacadeBase() {
    if (driver_) driver_->Close();
}

IAcquiringDriver& AcquiringFacadeBase::Driver() const {
    if (!driver_) driver_ = MakeDriver();
    return *driver_;
}

ResultEnvelope AcquiringFacadeBase::Unsupported(const std::string& method) {
    return AcquiringUnsupported(method);
}

// ---------------------------- операції ----------------------------

// Конверт 22/23/24 (docs/architecture/bpo-contract.md §4.3): source bank, deviceCode - код часткового
// схвалення, з якого все почалося; результат скасування - у тексті й у машинному полі cancelCode.
// Машинні поля кладуться в payload, звідки їх бере BpoFacadeBase::SetErrorFromEnv.
static ResultEnvelope PartialEnvelope(const char* category, const std::string& text,
                                      const ResultEnvelope& partial, const std::string& invoice,
                                      const std::string& rrn, const std::string& approved, const std::string& requested,
                                      const std::string& cancelCode) {
    ResultEnvelope env = ResultEnvelope::Fail(category, text);
    env.source = "bank";
    env.deviceCode = partial.deviceCode;
    env.payload = nlohmann::json{
        {"invoiceNumber",   invoice},
        {"rrn",             rrn},
        {"approvedAmount",  approved},
        {"requestedAmount", requested},
        {"cancelCode",      cancelCode}};
    return env;
}

ResultEnvelope AcquiringFacadeBase::CancelPartialApproval(const ResultEnvelope& partial, double amount) {
    const std::string invoice = PayloadStr(partial, "invoiceNumber");
    const std::string approved = PayloadStr(partial, "approvedAmount");
    std::string requested = PayloadStr(partial, "requestedAmount");
    if (requested.empty()) requested = MoneyToString(amount);

    // Одна спроба скасування за команду: повторного CancelByReceipt тут немає за побудовою.
    // Порожній номер чека - скасувати нема за чим, на дріт не йдемо (рядок 23 таксономії).
    ResultEnvelope cancel;
    if (invoice.empty()) {
        cancel = ResultEnvelope::Fail("BAD_INPUT", "Термінал не повернув номер чека часткового схвалення");
    } else {
        try { cancel = Driver().CancelByReceipt(invoice); }
        catch (const std::exception& e) {
            // Виняток міг вилетіти вже після дроту - доля скасування невідома (рядок 24).
            cancel = ResultEnvelope::Fail("EXCEPTION", e.what());
        }
    }

    if (cancel.ok && cancel.code == "OK")
        return PartialEnvelope("PARTIAL_REVERSED",
            "Банк схвалив лише " + approved + " з " + requested
                + ", операцію скасовано. Оберіть інший спосіб оплати",
            partial, invoice, PayloadStr(partial, "rrn"), approved, requested, cancel.code);

    // Рядок 23: термінал ОДНОЗНАЧНО відмовив у скасуванні або скасування неможливе до дроту.
    // BANK_DECLINED з protocolViolation (відмова при error:false) однозначним не є - рядок 24.
    const bool declinedClean = cancel.code == "BANK_DECLINED"
        && !(cancel.payload.is_object() && cancel.payload.value("protocolViolation", false));
    const bool notReversed = declinedClean || cancel.code == "CANCELLED_ON_TERMINAL"
        || cancel.code == "BAD_INPUT" || cancel.code == "UNSUPPORTED";
    if (notReversed) {
        const std::string why = cancel.deviceCode.empty() ? cancel.code : cancel.deviceCode;
        const std::string text = "Банк списав " + approved + " з " + requested
            + ", скасувати не вдалося (чек " + invoice + ", код " + why
            + "). Розберіть операцію вручну, НЕ повторюйте оплату карткою";
        REPORT_ERROR(text);
        return PartialEnvelope("PARTIAL_NOT_REVERSED", text, partial, invoice, PayloadStr(partial, "rrn"), approved, requested, cancel.code);
    }

    // Рядок 24: відповіді немає або вона не виключає, що скасування пройшло.
    const std::string text = "Банк схвалив " + approved + " з " + requested
        + ", результат скасування невідомий (чек " + invoice
        + "). Перевірте останній чек на терміналі, НЕ повторюйте оплату карткою";
    REPORT_ERROR(text + " (результат скасування: " + cancel.code + ")");
    return PartialEnvelope("PARTIAL_REVERSAL_UNKNOWN", text, partial, invoice, PayloadStr(partial, "rrn"), approved, requested, cancel.code);
}

ResultEnvelope AcquiringFacadeBase::RunPurchase(double amount) {
    try {
        ResultEnvelope env = Driver().Purchase(amount);
        // Адаптер ловить власні винятки в EXCEPTION-конверт (щоб не впасти повз
        // ResultEnvelope), але сам не реєструє помилку для 1С — це робимо тут,
        // так само, як робив REPORT_ERROR до рефакторингу на IAcquiringDriver.
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        // ⚠️ Часткове схвалення БПО-фасад успіхом НЕ віддає: штатний БПО фактичну суму до
        // чека не доносить, і «успіх + фактична сума» дав би чек на Y при списаних X (docs/architecture/bpo-contract.md §4.3).
        // Тому - автоскасування й 22/23/24. JSON-API (НачатьОплату) цього не робить: він віддає PARTIAL_APPROVED як є (docs/architecture/ecrprivatjson.md §6.8).
        if (env.code == "PARTIAL_APPROVED") return CancelPartialApproval(env, amount);
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка ОплатитьПлатежнойКартой: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

ResultEnvelope AcquiringFacadeBase::RunRefund(double amount, const OriginalRef& orig) {
    try {
        ResultEnvelope env = Driver().Refund(amount, orig);
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        // Часткове повернення протоколом не описане; скасовувати повернення не можна - 23
        // (docs/architecture/bpo-contract.md §4.3). Сюди ж приходить відкат «Отмена» -> Refund (RunVoid), тож обидва
        // шляхи покриті однією гілкою, а лямбди ревізійних фасадів не чіпаються.
        if (env.code == "PARTIAL_APPROVED") {
            const std::string invoice = PayloadStr(env, "invoiceNumber");
            const std::string approved = PayloadStr(env, "approvedAmount");
            std::string requested = PayloadStr(env, "requestedAmount");
            if (requested.empty()) requested = MoneyToString(amount);
            const std::string text = "Повернено " + approved + " з " + requested
                + " (чек " + invoice + "), розберіть вручну";
            REPORT_ERROR(text);
            return PartialEnvelope("PARTIAL_NOT_REVERSED", text, env, invoice, PayloadStr(env, "rrn"), approved, requested, std::string());
        }
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка ВернутьПлатежПоПлатежнойКарте: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

ResultEnvelope AcquiringFacadeBase::RunVoid(double amount, const OriginalRef& orig) {
    // Є власна операція скасування — вона й правильна.
    ResultEnvelope env = Driver().Void(amount, orig);
    // ⚠️⚠️ ВІДКАТ НА ПОВЕРНЕННЯ — ТІЛЬКИ при UNSUPPORTED. Це про гроші.
    // TIMEOUT/DISCONNECTED/DESYNC/SEND_FAILED означають «НЕВІДОМО, чи виконалось»:
    // термінал МІГ скасувати операцію, а ми просто не отримали відповіді. Відкат на
    // Refund після такого зрушив би гроші ДВІЧІ. UNSUPPORTED — єдина відповідь, що
    // гарантує: команда термінала не досягла й нічого не сталося.
    // Під тестом: TestVoidFallbackOnlyOnUnsupported у ecr_privatjson_selftest.
    if (env.code != "UNSUPPORTED") return env;

    if (!VoidAsRefundEnabled())
        return Unsupported("ОтменитьПлатежПоПлатежнойКарте");
    // Скасування посилається на конкретну оплату: без RRN повернення пішло б «ні за чим».
    if (orig.rrn.empty())
        return ResultEnvelope::Fail("BAD_INPUT",
            "Скасування виконується поверненням за RRN, але СсылочныйНомер порожній");
    REPORT_INFO("Скасування виконується поверненням (VoidAsRefund), RRN " + orig.rrn);
    return RunRefund(amount, orig);
}

// ---------------------------- вихідні реквізити ----------------------------

OriginalRef AcquiringFacadeBase::TakeOriginalRef() {
    return std::exchange(pendingOriginalRef_, OriginalRef{});
}

bool AcquiringFacadeBase::ResolveOriginalRef(const OriginalRef& fromSetter, OriginalRef fromCommand, OriginalRef& out) {
    // Порівняння без крайніх пробілів: доповнений пробілами рядок 1С - не суперечність.
    auto trim = [](const std::string& s) {
        const auto b = s.find_first_not_of(" \t\r\n");
        return b == std::string::npos ? std::string() : s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
    };
    std::string conflict;
    auto merge = [&](const std::string& setter, std::string& command, const char* name) {
        const std::string s = trim(setter), c = trim(command);
        if (s.empty()) return;
        if (c.empty()) { command = s; return; }
        if (s != c && conflict.empty()) conflict = name;
    };
    merge(fromSetter.rrn, fromCommand.rrn, "СсылочныйНомер");
    merge(fromSetter.approvalCode, fromCommand.approvalCode, "КодАвторизации");
    merge(fromSetter.invoiceNumber, fromCommand.invoiceNumber, "НомерЧека");
    if (!conflict.empty()) {
        SetErrorFromEnv(ResultEnvelope::Fail("BAD_INPUT",
            "Реквізити вихідної операції суперечать: " + conflict + " команди не збігається з переданим касою"));
        return false;
    }
    out = std::move(fromCommand);
    return true;
}

ResultEnvelope AcquiringFacadeBase::RunEmergencyVoid() {
    try {
        ResultEnvelope env = Driver().EmergencyVoid();
        // Дефолт IAcquiringDriver::EmergencyVoid() не знає імен методів 1С —
        // підміняємо опис на те ім'я, яке справді викликав користувач, щоб
        // повідомлення лишилось таким самим інформативним, як до рефакторингу.
        if (env.code == "UNSUPPORTED") return Unsupported("АварийнаяОтменаОперации");
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка АварийнаяОтменаОперации: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

ResultEnvelope AcquiringFacadeBase::RunDayTotals() {
    try {
        ResultEnvelope env = Driver().DayTotals();
        if (env.code == "EXCEPTION") REPORT_ERROR(env.description);
        return env;
    }
    catch (const std::exception& e) {
        REPORT_ERROR(std::string("Помилка ИтогиДняПоКартам: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

// ---------------------------- гачки бази ----------------------------

BpoFacadeBase::DriverInfo AcquiringFacadeBase::BuildDriverInfo() const {
    // Name/Description бере драйвер: «…ПриватБанк» і «…BPOS1» — різні рядки.
    // Лог для POSTerminal вмикається за замовчуванням — вимога ІТС для цього типу.
    return DriverInfo{ Driver().DriverName(), Driver().DriverDescription(),
                       "POSTerminal", /*logEnabled*/ true };
}

std::string AcquiringFacadeBase::BuildSettingsXml() const { return Driver().SettingsXml(); }

std::string AcquiringFacadeBase::BuildActionsXml() const {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
           "<Actions>"
           "<Action Name=\"XReport\" Caption=\"X-звіт (без вилучення)\"/>"
           "</Actions>";
}

bool AcquiringFacadeBase::AcceptEquipmentType(const std::string& value) const {
    // ⚠️ 1С передає ІМ'Я ЗНАЧЕННЯ ПЕРЕЛІКУ (ЭквайринговыйТерминал), а не англійський
    // рядок ІТС. Приймаємо обидва написання — страховка від наступної редакції (bpo-contract.md §4.1).
    return value == "ЭквайринговыйТерминал" || ToUpperAscii(value) == "POSTERMINAL";
}

bool AcquiringFacadeBase::OpenDevice(std::string& deviceIdOut) {
    const ResultEnvelope env = Driver().Open(Params());
    if (!env.ok) {
        // Відмова могла закрити й попередній канал: тоді ТестУстройства не має питати закритий драйвер.
        if (!Driver().HasSomethingToClose()) activeTarget_.clear();
        SetErrorFromEnv(env);
        return false;
    }
    activeTarget_ = Driver().TargetKey(Params());   // ціль живого каналу — її ж перевіряє ТестУстройства
    deviceIdOut = "ECR-1";   // поняття власного id протокол не має — синтезуємо стабільний
    return true;
}

void AcquiringFacadeBase::CloseDevice() {
    if (driver_ && driver_->HasSomethingToClose()) driver_->Close();
}

ResultEnvelope AcquiringFacadeBase::RunOnTarget(
        const std::function<ResultEnvelope(IAcquiringDriver&)>& op, bool& openFailed) {
    openFailed = false;

    // ⚠️ Уже підключений термінал перевіряємо НА ЖИВОМУ З'ЄДНАННІ. Безумовний
    // Open() ПЕРЕПІДКЛЮЧИВ би драйвер, а фінальний Close() лишив би його
    // роз'єднаним — при заповненому ИДУстройства на фасаді. Наступна
    // ОплатитьПлатежнойКартой пройшла б CheckDeviceId, дійшла до драйвера й
    // упала з NOT_CONNECTED, доки обладнання не перепідключать вручну. Каса при
    // цьому вважає термінал підключеним, бо тест щойно сказав «на зв'язку».
    // Окрема короткоживуча сесія лишається шляхом для випадку, коли підключення
    // ще немає (форма налаштувань кличе ТестУстройства одразу після
    // УстановитьПараметр) — тоді закривати за собою правильно.
    //
    // ⚠️ Але ЛИШЕ поки параметри форми ведуть на ТУ САМУ ціль. ТестУстройства читає
    // параметри заново, і типовий сценарій діагностики — «термінал не відповідає,
    // міняю адресу й тисну тест» — перепідключення НЕ робить. Перевіряти при цьому
    // старий канал означає сказати «на зв'язку» про адресу, якої ніхто не чіпав.
    // Ціль знає лише драйвер (у нього ж і форма налаштувань), тому фасад питає її
    // ключем: сам він про tcp/COM не знає й знати не повинен.
    // Умова та сама, що на сусідньому фасаді AddinLabelPrinter::ProbeDevice
    // (там ключем цілі служить SameTarget(profile, activeProfile_)).
    const std::string target = Driver().TargetKey(Params());
    const bool reuseActive = !DeviceId().empty() && !activeTarget_.empty() && target == activeTarget_;

    // Ціль інша (або підключення ще немає) — перевіряємо ОКРЕМИМ короткоживучим
    // драйвером, активного не чіпаємо взагалі.
    //
    // ⚠️ Тимчасовий драйвер тут ОБОВ'ЯЗКОВИЙ, а не косметика: сесія протоколу
    // еквайрингу ОДНА на драйвер, і Open() на активному драйвері спершу зробив би
    // Disconnect. Живий канал загинув би через саму лише спробу перевірити іншу
    // адресу, а фінальний Close() лишив би драйвер роз'єднаним при заповненому
    // ИДУстройства — рівно та регресія, яку тестує CHECK «ТестУстройства не рве активне
    // з'єднання» в ecr_native_host. Сусідній фасад тієї
    // самої пастки не має задарма: його драйвер мультипристроєвий, і тимчасова
    // перевірка йде ОКРЕМИМ пристроєм. Тут ту саму ізоляцію дає окремий екземпляр.
    // Двох сесій до ОДНОГО термінала це не створює: гілка працює лише коли ціль інша.
    std::unique_ptr<IAcquiringDriver> temporary;
    if (!reuseActive) temporary = MakeDriver();
    IAcquiringDriver& probeDriver = reuseActive ? Driver() : *temporary;

    if (!reuseActive) {
        const ResultEnvelope opened = probeDriver.Open(Params());
        if (!opened.ok) {
            openFailed = true;
            return opened;
        }
    }

    ResultEnvelope env;
    try {
        env = op(probeDriver);
    } catch (...) {
        if (!reuseActive) probeDriver.Close();
        throw;
    }
    if (!reuseActive) probeDriver.Close();   // закриваємо ЛИШЕ власну тимчасову сесію
    return env;
}

bool AcquiringFacadeBase::ProbeDevice(std::string& resultOut, bool& demoOut) {
    demoOut = false;                       // демо-режиму драйвер не має

    std::string vendor, model;
    bool openFailed = false;
    const ResultEnvelope env = RunOnTarget([&](IAcquiringDriver& d) {
        ResultEnvelope r = d.Probe();
        vendor = d.Vendor();               // ідентичність - до Close тимчасового драйвера
        model = d.Model();
        return r;
    }, openFailed);
    if (openFailed) {
        SetErrorFromEnv(env);
        resultOut = env.description;
        return false;
    }

    // Адреса, за якою перевірявся термінал, — головне, що адміністратор бачить у
    // результаті ТестУстройства, і тепер вона відома в ОБОХ гілках: ключ цілі
    // складається з параметрів, а не з відповіді Open. Порожній лишається хіба що
    // при незаповнених параметрах — тоді порожніх дужок не малюємо.
    const std::string target = Driver().TargetKey(Params());
    const std::string where = target.empty() ? std::string() : (" (" + target + ")");
    if (!env.ok) {
        SetErrorFromEnv(env);
        resultOut = "Підключення є, але термінал відповів помилкою: " + env.code + where;
        return false;
    }
    resultOut = "Термінал на зв'язку: " + vendor + " " + model + where;
    ClearError();
    return true;
}

bool AcquiringFacadeBase::RunAction(const std::string& name) {
    if (name != "XReport") return BpoFacadeBase::RunAction(name);
    return MapEnvToBool(Driver().Audit());
}

// ======================= еквайрингові методи =======================

void AcquiringFacadeBase::RegisterAcquiringMethods() {

    // ---- Методи можливостей: різні в ru і ua, потрібні ОБИДВА ----

    // ru (ревізія >= 3004): XML із прапорцями. Прапорці невміючих операцій НЕ
    // виставляємо — конфігурація тоді відсіє їх ДО виклику драйвера (§2.3.1).
    AddFunction(u"TerminalParameters", u"ПараметрыТерминала",
        Ret([this](VH deviceId, VH out) -> bool {
            try {
                if (!CheckDeviceId(VariantToString(deviceId))) return false;
                const AcquiringCapabilities c = Capabilities();
                auto b = [](bool v) { return v ? "true" : "false"; };
                out = std::string(
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                    "<TerminalParameters "
                    "TerminalID=\"" + XmlEscape(c.terminalId) + "\" "
                    "PrintSlipOnTerminal=\"" + b(c.printSlipOnTerminal) + "\" "
                    "ShortSlip=\"" + b(c.shortSlip) + "\" "
                    "CashWithdrawal=\"" + b(c.cashWithdrawal) + "\" "
                    "ElectronicCertificates=\"" + b(c.electronicCertificates) + "\" "
                    "PartialCancellation=\"" + b(c.partialCancellation) + "\" "
                    "ConsumerPresentedQR=\"" + b(c.consumerPresentedQR) + "\" "
                    "ListCardTransactions=\"" + b(c.listCardTransactions) + "\"/>");
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства", false, {} },
                                ParamSpec{ u"Parameters", u"ПараметрыТерминала", false, {} } });

    // ua: на місці ПараметрыТерминала — безпараметровий прапорець «термінал друкує
    // квитанції сам». Береться з тих самих можливостей, а не константою.
    AddFunction(u"PrintSlipOnTerminal", u"ПечатьКвитанцийНаТерминале",
        Ret([this]() -> bool { ClearError(); return Capabilities().printSlipOnTerminal; }));

    // ---- Серійний номер термінала для налаштування пристрою (не БПО; кличе розширення 1С) ----
    //
    // Ідентифікатор платіжного пристрою для чека ПРРО: розширення 1С пише його в параметри
    // пристрою кнопкою у формі налаштувань, а не тягне з кожної операції. Тому сигнатура як у
    // ТестУстройства: БЕЗ ИДУстройства і без Подключить - ціль береться з поточних
    // УстановитьПараметр, живий канал не рветься (RunOnTarget).
    // Истина + порожній СерийныйНомер = термінал відповів, але номер однозначно не виділено:
    // вгаданого значення у фіскальний чек компонента не дає; ВерсияПО - сирий рядок для показу.
    // Контракт - docs/integration-1c/ecr-privatjson.md §8, п.17.
    AddFunction(u"GetTerminalSerialNumber", u"ПолучитьСерийныйНомерТерминала",
        Ret([this](VH serialOut, VH versionOut) -> bool {
            try {
                bool openFailed = false;
                const ResultEnvelope env = RunOnTarget(
                    [](IAcquiringDriver& d) { return d.TerminalIdentity(); }, openFailed);
                if (!env.ok) { SetErrorFromEnv(env); return false; }
                serialOut = PayloadStr(env, "serialNumber");
                versionOut = PayloadStr(env, "version");
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка ПолучитьСерийныйНомерТерминала: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"SerialNumber",    u"СерийныйНомер", false, {} },
                                ParamSpec{ u"FirmwareVersion", u"ВерсияПО",      false, {} } });

    // ---- Еквайрингові методи БЕЗ гілок за ревізією (3004 і 4000 однакові) ----

    AddFunction(u"CardDayTotals", u"ИтогиДняПоКартам",
        Ret([this](VH deviceId, VH slip) -> bool {
            if (!CheckDeviceId(VariantToString(deviceId))) return false;
            const ResultEnvelope env = RunDayTotals();
            if (!MapEnvToBool(env)) return false;
            slip = PayloadStr(env, "receipt");
            return true;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства",  false, {} },
                                ParamSpec{ u"SlipText", u"ТекстСлипЧека", false, {} } });

    AddFunction(u"EmergencyCancelOperation", u"АварийнаяОтменаОперации",
        Ret([this](VH deviceId) -> bool {
            if (!CheckDeviceId(VariantToString(deviceId))) return false;
            return MapEnvToBool(RunEmergencyVoid());
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства", false, {} } });

    RegisterAsyncExtensions();

    REPORT_INFO("Реєстрація еквайрингових методів БПО-фасаду завершена");
}

// ==================== асинхронне розширення поверх БПО ====================
//
// Штатний обробник БПО цих методів не знає й ніколи не покличе — він працює лише
// синхронним контрактом. Їх бере РОЗШИРЕННЯ 1С із точки розширення РМК
// (`МенеджерОборудованияРМККлиентПереопределяемый.НачатьВыполнениеОперацииНа-
// ЭквайринговомТерминале`), взявши ТОЙ САМИЙ екземпляр через
// `ПодключенноеУстройство.ОбъектДрайвера`.
//
// Чому саме тут, а не в адаптері протоколу: доступ до термінала МОНОПОЛЬНИЙ.
// Обладнання вже підключене цим об'єктом, тож другий об'єкт до того самого
// термінала не під'єднається. Один об'єкт — обидва режими.
//
// Навіщо взагалі: під час синхронного виклику драйвера клієнтський потік 1С мертвий
// (зміряно зондом — див. bpo-contract.md §4), тож живий статус можливий лише коли
// операцію веде розширення: старт → полінг стану й статусу → результат.
void AcquiringFacadeBase::RegisterAsyncExtensions() {

    AddFunction(u"StartPurchase", u"НачатьОплату",
        Ret([this](VH amount) -> bool {
            try {
                TakeOriginalRef();   // оплаті не потрібні, але до наступної команди дожити не сміють
                RequestIdGuard requestId(Driver());
                if (DeviceId().empty()) { SetError(1, "Обладнання не підключено"); return false; }
                if (amount.type() == VTYPE_EMPTY) { SetError(CodeToInt("BAD_INPUT"), "Не передано суму операції"); return false; }
                ClearError();
                const bool started = Driver().StartPurchase(VariantToDouble(amount));
                if (started) requestId.Release();
                return started;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка НачатьОплату: ") + e.what());
                return false;
            }
        }),
        // Обов'язковість НЕ на ParamSpec: порожній required-параметр ядро відбиває ще до хендлера
        // (AddInNative::ValidateParams), і значення сеттера реквізитів дожило б до чужої команди.
        std::vector<ParamSpec>{ ParamSpec{ u"Amount", u"Сумма", false, {} } });

    AddFunction(u"StartRefund", u"НачатьВозврат",
        Ret([this](VH amount, VH rrn) -> bool {
            try {
                const OriginalRef fromSetter = TakeOriginalRef();
                RequestIdGuard requestId(Driver());
                if (DeviceId().empty()) { SetError(1, "Обладнання не підключено"); return false; }
                if (amount.type() == VTYPE_EMPTY) { SetError(CodeToInt("BAD_INPUT"), "Не передано суму операції"); return false; }
                ClearError();
                OriginalRef orig;
                if (!ResolveOriginalRef(fromSetter, OriginalRef{ VariantToString(rrn), {}, {} }, orig)) return false;
                const bool started = Driver().StartRefund(VariantToDouble(amount), orig);
                if (started) requestId.Release();
                return started;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка НачатьВозврат: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"Amount", u"Сумма", false, {} },   // не required - як у НачатьОплату
                                ParamSpec{ u"RRN", u"СсылочныйНомер", false, {} } });

    // 0 Idle, 1 Running, 2 Interrupting, 3 Done, 4 Error
    AddFunction(u"OperationState", u"СостояниеОперации",
        Ret([this]() -> int { return Driver().OperationState(); }));

    AddFunction(u"OperationResult", u"РезультатОперацииJSON",
        Ret([this]() -> std::string {
            AcquiringReply out;
            if (Driver().TryGetOperationResult(out))
                return out.ToJson().dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            return std::string("{}");
        }));

    // Онлайн-статус термінала; числа - за протоколом драйвера, -1 - ще не було. Живий ЛИШЕ під час операції; читання дешеве
    // (атомік), термінала не турбує — тож полінг розширенням безпечний.
    AddFunction(u"LastStatus", u"СтатусТерминала",
        Ret([this]() -> int { return Driver().LastStatus(); }));

    AddProcedure(u"CancelOperation", u"ПрерватьОперацию",
        MethFunction(std::function<void()>([this]() {
            try { Driver().CancelOperation(); }
            catch (const std::exception& e) {
                REPORT_ERROR(std::string("Помилка ПрерватьОперацию: ") + e.what());
            }
        })));

    // Доля перерваної операції. Читається у будь-якому стані зв'язку (драйвер із з'єднанням на запит
    // при цьому робить коротку мережеву спробу з'ясування) - саме
    // тому доступна одразу після Ложь від платіжного методу, коли потік 1С уже живий.
    // ІНВАРІАНТ (ecrprivatjson.md §7.0): НЕ чіпає lastError - ні ClearError(), ні SetError(). 1С читає
    // ПолучитьОшибку() і цей знімок у довільному порядку (integration-1c/ecr-privatjson.md §8); ClearError «за симетрією
    // з сусідами» тихо дав би 0 замість 17. Перевіряється в ecr_native_host.
    AddFunction(u"InquireLastOutcome", u"ИсходПоследнейОперацииJSON",
        Ret([this]() -> std::string {
            try {
                return Driver().InquireLastOutcome().ToJson()
                           .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } catch (const std::exception& e) {
                REPORT_ERROR(std::string("Помилка ИсходПоследнейОперацииJSON: ") + e.what());
                return ResultEnvelope::Fail("EXCEPTION", e.what()).ToJson()
                           .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            }
        }));

    // Кличеться ПЕРЕД штатною платіжною командою, у тій самій точці, де 1С пише намір
    // у реєстр. Рядок прозорий: не парситься, не валідується, не обрізається.
    // lastError теж НЕ чіпає: код помилки належить попередній команді, поки наступна не перепише.
    AddProcedure(u"SetRequestId", u"УстановитьИдентификаторЗапроса",
        MethFunction(std::function<void(VH)>([this](VH id) {
            try { Driver().SetRequestId(VariantToString(id), false); }
            catch (const std::exception& e) {
                REPORT_ERROR(std::string("Помилка УстановитьИдентификаторЗапроса: ") + e.what());
            }
        })),
        std::vector<ParamSpec>{ ParamSpec{ u"Id", u"ИдентификаторЗапроса", /*required*/true, {} } });

    // Вихідні реквізити повернення й скасування (ADR-0017). Окремий канал потрібен тому, що штатний БПО
    // код авторизації у команду повернення не кладе. Ложь - JSON не прийнято, попереднє значення теж
    // скинуто: краща відмова драйвера, ніж реквізити чужої операції. lastError НЕ чіпає, як і сеттер вище.
    AddFunction(u"SetOriginalRef", u"УстановитьРеквизитыИсходнойОперации",
        Ret([this](VH json) -> bool {
            pendingOriginalRef_ = OriginalRef{};
            try {
                const nlohmann::json j = nlohmann::json::parse(VariantToString(json));
                if (!j.is_object()) throw std::invalid_argument("очікується об'єкт JSON");
                // Лише рядки: число втратило б провідні нулі.
                auto field = [&j](const char* key) {
                    const auto it = j.find(key);
                    if (it == j.end() || it->is_null()) return std::string();
                    if (!it->is_string()) throw std::invalid_argument(std::string("поле ") + key + " має бути рядком");
                    return it->get<std::string>();
                };
                OriginalRef ref;
                ref.rrn = field("rrn");
                ref.approvalCode = field("approvalCode");
                ref.invoiceNumber = field("invoiceNumber");
                pendingOriginalRef_ = std::move(ref);
                return true;
            } catch (const std::exception& e) {
                REPORT_WARN(std::string("УстановитьРеквизитыИсходнойОперации: JSON не прийнято: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"JSON", u"РеквизитыJSON", /*required*/false, {} } });   // порожній теж мусить скинути попереднє значення
}
