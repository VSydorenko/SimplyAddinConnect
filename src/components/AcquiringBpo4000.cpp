#include "../core/pch.h"
#include "AcquiringBpo4000.h"
#include "../helpers/ServiceTools.h"

AcquiringBpo4000::AcquiringBpo4000() {
    RegisterSystemMethods();
    RegisterAcquiringMethods();
    RegisterPaymentMethods();
}

void AcquiringBpo4000::RegisterPaymentMethods() {

    // Дев'ятка оплати/повернення:
    //   (ИДУстройства, НомерМерчанта, РеквизитыКартыQR, СуммаОперации,
    //    НомерКарты, НомерЧека, СсылочныйНомер, КодАвторизации, ТекстСлипЧека)
    // Читаються назад Параметры[1..8], тобто ВСЕ після ИДУстройства — IN/OUT.
    const std::vector<ParamSpec> nine{
        ParamSpec{ u"DeviceID",      u"ИДУстройства",     false, {} },
        ParamSpec{ u"MerchantID",    u"НомерМерчанта",    false, {} },
        ParamSpec{ u"CardQRData",    u"РеквизитыКартыQR", false, {} },
        ParamSpec{ u"Amount",        u"СуммаОперации",    false, {} },
        ParamSpec{ u"CardNumber",    u"НомерКарты",       false, {} },
        ParamSpec{ u"ReceiptNumber", u"НомерЧека",        false, {} },
        ParamSpec{ u"RRN",           u"СсылочныйНомер",   false, {} },
        ParamSpec{ u"AuthCode",      u"КодАвторизации",   false, {} },
        ParamSpec{ u"SlipText",      u"ТекстСлипЧека",    false, {} },
    };

    // Хвіст результату однаковий у всіх чотирьох методів, різниться лише зсув:
    // у дев'ятці він починається з позиції 4, у десятках — з позиції 5.
    auto fillTail = [](const AcquiringReply& env,
                       VH cardNo, VH receiptNo, VH rrn, VH authCode, VH slip) {
        // Протокол ПриватБанк називає це поле "pan" (§5.1 успішна відповідь Purchase,
        // §5.30 GetReceiptInfo). "cardPAN" у специфікації НЕ зустрічається ЖОДНОГО разу:
        // це ім'я виникло всередині нашого коду й підтверджувалось лише нашим же тестом,
        // який сам його й підставляв. До 2026-09-15 читалось саме воно, тож номер картки
        // не потрапляв у НомерКарты НІКОЛИ - ні на емуляторі, ні на живому терміналі.
        // Фолбеку на "cardPAN" свідомо НЕМАЄ: сценарію, у якому воно прийде, не існує
        // навіть гіпотетично, а лишений фолбек читався б як друге легітимне ім'я.
        const std::string pan = PayloadStr(env, "pan");
        if (!pan.empty()) cardNo = pan;
        const std::string invoice = PayloadStr(env, "invoiceNumber");
        if (!invoice.empty()) receiptNo = invoice;
        const std::string rrnValue = PayloadStr(env, "rrn");
        if (!rrnValue.empty()) rrn = rrnValue;
        const std::string auth = PayloadStr(env, "approvalCode");
        if (!auth.empty()) authCode = auth;
        slip = env.judgement.receiptText;   // чистий текст; payload несе чек таким, як його дав термінал
    };

    // СуммаОперации читається назад у всіх чотирьох (Параметры[3]). Вона - з вердикту, а не з payload: термінал пише
    // ту саму суму по-різному, "100,50" чи "1 000.50" (спека стандарту §5.2.4).
    auto fillAmount = [](const AcquiringReply& env, VH amount) {
        if (env.judgement.amount) amount = static_cast<double>(*env.judgement.amount) / 100.0;
    };

    using Kind = PaymentCommand::Kind;
    // Спільне тіло трьох команд. originalAmount - лише скасування: IN-only, назад не пишеться.
    // НомерМерчанта і РеквизитыКартыQR приймаємо (розкладка цієї ревізії того вимагає), але драйверу не передаємо:
    // номер мерчанта — налаштування самого термінала, а не параметр виклику; QR доступний лише коли драйвер
    // задекларував ConsumerPresentedQR (знятий прапорець означає, що 1С його й не надішле).
    auto run = [this, fillTail, fillAmount](Kind kind, VH deviceId, VH amount, std::optional<double> originalAmount, VH cardNo,
                                            VH receiptNo, VH rrn, VH authCode, VH slip) -> bool {
        PaymentCommand command{ kind, VariantToString(deviceId), VariantToNumber(amount) };
        if (kind != Kind::Sale)
            command.original = { VariantToString(rrn), VariantToString(authCode), VariantToString(receiptNo) };
        command.originalAmount = originalAmount;
        return RunPayment(command, [&](const AcquiringReply& reply) {
            fillAmount(reply, amount);
            fillTail(reply, cardNo, receiptNo, rrn, authCode, slip);
        });
    };

    AddFunction(u"PayByPaymentCard", u"ОплатитьПлатежнойКартой",
        Ret([run](VH deviceId, VH, VH, VH amount, VH cardNo, VH receiptNo, VH rrn, VH authCode, VH slip) -> bool {
            return run(Kind::Sale, deviceId, amount, 0.0, cardNo, receiptNo, rrn, authCode, slip);
        }),
        nine);

    AddFunction(u"ReturnPaymentByPaymentCard", u"ВернутьПлатежПоПлатежнойКарте",
        Ret([run](VH deviceId, VH, VH, VH amount, VH cardNo, VH receiptNo, VH rrn, VH authCode, VH slip) -> bool {
            return run(Kind::Refund, deviceId, amount, 0.0, cardNo, receiptNo, rrn, authCode, slip);
        }),
        nine);

    // Скасування — ДЕСЯТКА: на позиції 4 додається СуммаОригинальнойОперации,
    // решта зсунута на одну.
    //
    // ⚠️⚠️ ПАСТКА: позицію 4 конфігурація НАЗАД НЕ ЧИТАЄ (читання стрибає з
    // Параметры[3] одразу на [5]). Це єдиний IN-only параметр на цій ревізії серед
    // сусідів-IN/OUT — записане туди зникне без винятку й без сліду. Тому параметр
    // приймаємо, використовуємо для рішення про часткове скасування, і НЕ пишемо.
    AddFunction(u"CancelPaymentByPaymentCard", u"ОтменитьПлатежПоПлатежнойКарте",
        Ret([run](VH deviceId, VH, VH, VH amount, VH originalAmount, VH cardNo, VH receiptNo,
                  VH rrn, VH authCode, VH slip) -> bool {
            const std::optional<double> original = originalAmount.type() == VTYPE_EMPTY ? 0.0 : VariantToNumber(originalAmount);
            return run(Kind::Void, deviceId, amount, original, cardNo, receiptNo, rrn, authCode, slip);
        }),
        std::vector<ParamSpec>{
            ParamSpec{ u"DeviceID",       u"ИДУстройства",              false, {} },
            ParamSpec{ u"MerchantID",     u"НомерМерчанта",             false, {} },
            ParamSpec{ u"CardQRData",     u"РеквизитыКартыQR",          false, {} },
            ParamSpec{ u"Amount",         u"СуммаОперации",             false, {} },
            ParamSpec{ u"OriginalAmount", u"СуммаОригинальнойОперации", false, {} },
            ParamSpec{ u"CardNumber",     u"НомерКарты",                false, {} },
            ParamSpec{ u"ReceiptNumber",  u"НомерЧека",                 false, {} },
            ParamSpec{ u"RRN",            u"СсылочныйНомер",            false, {} },
            ParamSpec{ u"AuthCode",       u"КодАвторизации",            false, {} },
            ParamSpec{ u"SlipText",       u"ТекстСлипЧека",             false, {} } });

    // Видача готівки — друга ДЕСЯТКА, з іншим змістом позиції 4 (СуммаНаличных).
    // Драйвер операції не має; прапорець CashWithdrawal знято, тож конфігурація
    // відсіє виклик раніше. Метод усе одно зареєстровано — вимога ІТС §1.3.
    AddFunction(u"PayByPaymentCardWithCashWithdrawal", u"ОплатитьПлатежнойКартойCВыдачейНаличных",
        Ret([this](VH deviceId, VH, VH, VH amount, VH, VH, VH, VH, VH, VH) -> bool {
            return RunPayment({ Kind::SaleWithCash, VariantToString(deviceId), VariantToNumber(amount) },
                              [](const AcquiringReply&) {});
        }),
        std::vector<ParamSpec>{
            ParamSpec{ u"DeviceID",       u"ИДУстройства",     false, {} },
            ParamSpec{ u"MerchantID",     u"НомерМерчанта",    false, {} },
            ParamSpec{ u"CardQRData",     u"РеквизитыКартыQR", false, {} },
            ParamSpec{ u"Amount",         u"СуммаОперации",    false, {} },
            ParamSpec{ u"CashAmount",     u"СуммаНаличных",    false, {} },
            ParamSpec{ u"CardNumber",     u"НомерКарты",       false, {} },
            ParamSpec{ u"ReceiptNumber",  u"НомерЧека",        false, {} },
            ParamSpec{ u"RRN",            u"СсылочныйНомер",   false, {} },
            ParamSpec{ u"AuthCode",       u"КодАвторизации",   false, {} },
            ParamSpec{ u"SlipText",       u"ТекстСлипЧека",    false, {} } });

    // Досяжний лише з ревізії 4000 (на 3004 конфігурація відмовляє сама, не
    // доходячи до драйвера). Термінал списку операцій не віддає; прапорець
    // ListCardTransactions знято.
    AddFunction(u"GetCardTransactions", u"ПолучитьОперацииПоКартам",
        Ret([this](VH deviceId, VH) -> bool {
            if (!CheckDeviceId(VariantToString(deviceId))) return false;
            return MapEnvToBool(Unsupported("ПолучитьОперацииПоКартам"));
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID",     u"ИДУстройства", false, {} },
                                ParamSpec{ u"Transactions", u"XMLОпераций",  false, {} } });

    REPORT_INFO("Реєстрація платіжних методів ревізії 4000 завершена");
}
