#include "../core/pch.h"
#include "AcquiringBpo3004.h"
#include "../helpers/ServiceTools.h"

AcquiringBpo3004::AcquiringBpo3004() {
    RegisterSystemMethods();
    RegisterAcquiringMethods();
    RegisterPaymentMethods();
}

void AcquiringBpo3004::RegisterPaymentMethods() {

    // Спільна сімка ревізії 3004 для оплати/повернення/скасування:
    //   (ИДУстройства, НомерКарты, СуммаОперации, НомерЧека, СсылочныйНомер,
    //    КодАвторизации, ТекстСлипЧека)
    // Усі ШІСТЬ параметрів після ИДУстройства — IN/OUT: конфігурація читає їх назад
    // (Параметры[1..6]). Позиція 0 — тільки IN.
    const std::vector<ParamSpec> seven{
        ParamSpec{ u"DeviceID",      u"ИДУстройства",   false, {} },
        ParamSpec{ u"CardNumber",    u"НомерКарты",     false, {} },
        ParamSpec{ u"Amount",        u"СуммаОперации",  false, {} },
        ParamSpec{ u"ReceiptNumber", u"НомерЧека",      false, {} },
        ParamSpec{ u"RRN",           u"СсылочныйНомер", false, {} },
        ParamSpec{ u"AuthCode",      u"КодАвторизации", false, {} },
        ParamSpec{ u"SlipText",      u"ТекстСлипЧека",  false, {} },
    };

    // Заповнення OUT-частини після успішної операції. Сума - з вердикту, а не з payload: термінал пише ту саму
    // суму по-різному, "100,50" чи "1 000.50" (спека стандарту §5.2.4).
    auto fillOut = [](const AcquiringReply& env,
                      VH cardNo, VH amount, VH receiptNo, VH rrn, VH authCode, VH slip) {
        // Протокол ПриватБанк називає це поле "pan" (§5.1 успішна відповідь Purchase,
        // §5.30 GetReceiptInfo). "cardPAN" у специфікації НЕ зустрічається ЖОДНОГО разу:
        // це ім'я виникло всередині нашого коду й підтверджувалось лише нашим же тестом,
        // який сам його й підставляв. До 2026-09-15 читалось саме воно, тож номер картки
        // не потрапляв у НомерКарты НІКОЛИ - ні на емуляторі, ні на живому терміналі.
        // Фолбеку на "cardPAN" свідомо НЕМАЄ: сценарію, у якому воно прийде, не існує
        // навіть гіпотетично, а лишений фолбек читався б як друге легітимне ім'я.
        const std::string pan = PayloadStr(env, "pan");
        if (!pan.empty()) cardNo = pan;

        if (env.judgement.amount) amount = static_cast<double>(*env.judgement.amount) / 100.0;

        const std::string invoice = PayloadStr(env, "invoiceNumber");
        if (!invoice.empty()) receiptNo = invoice;

        const std::string rrnValue = PayloadStr(env, "rrn");
        if (!rrnValue.empty()) rrn = rrnValue;

        const std::string auth = PayloadStr(env, "approvalCode");
        if (!auth.empty()) authCode = auth;

        // ТекстСлипЧека додатково лягає в ПодключаемоеОборудование.ПоследнийСлипЧек —
        // звідти працює команда «Надрукувати останній сліп-чек».
        slip = env.judgement.receiptText;   // чистий текст; payload несе чек таким, як його дав термінал
    };

    using Kind = PaymentCommand::Kind;
    // Вхідні НомерЧека/СсылочныйНомер/КодАвторизации повернення й скасування - реквізити ВИХІДНОЇ операції; на тих
    // самих позиціях повертаються реквізити нової.
    auto run = [this, fillOut](Kind kind, VH deviceId, VH cardNo, VH amount, VH receiptNo,
                               VH rrn, VH authCode, VH slip) -> bool {
        PaymentCommand command{ kind, VariantToString(deviceId), VariantToNumber(amount) };
        if (kind != Kind::Sale)
            command.original = { VariantToString(rrn), VariantToString(authCode), VariantToString(receiptNo) };
        return RunPayment(command, [&](const AcquiringReply& reply) {
            fillOut(reply, cardNo, amount, receiptNo, rrn, authCode, slip);
        });
    };

    AddFunction(u"PayByPaymentCard", u"ОплатитьПлатежнойКартой",
        Ret([run](VH deviceId, VH cardNo, VH amount, VH receiptNo, VH rrn, VH authCode, VH slip) -> bool {
            return run(Kind::Sale, deviceId, cardNo, amount, receiptNo, rrn, authCode, slip);
        }),
        seven);

    AddFunction(u"ReturnPaymentByPaymentCard", u"ВернутьПлатежПоПлатежнойКарте",
        Ret([run](VH deviceId, VH cardNo, VH amount, VH receiptNo, VH rrn, VH authCode, VH slip) -> bool {
            return run(Kind::Refund, deviceId, cardNo, amount, receiptNo, rrn, authCode, slip);
        }),
        seven);

    // Скасування (сторно) — сценарій «картку списано, а чек не пробився»; РМК кличе
    // його з ВыполнитьСторноОплатыПоКарте. Механізм (RunVoid): спершу питаємо
    // ВЛАСНУ операцію скасування драйвера; якщо цієї оплати він сам не скасує (код
    // UNSUPPORTED) — за параметром `VoidAsRefund` (дефолт увімкнено) скасування
    // виконується ПОВЕРНЕННЯМ, а зі знятим параметром — чесна відмова
    // (§2.3.1 доку). Будь-яку ІНШУ помилку драйвера повертаємо як є: відкат на
    // повернення дозволений лише при UNSUPPORTED, бо при невизначеній відповіді
    // (напр. TIMEOUT) термінал міг операцію вже виконати, і повернення зрушило б
    // гроші вдруге.
    // На 3004 прапорця перед викликом немає, тож обидві гілки досяжні.
    AddFunction(u"CancelPaymentByPaymentCard", u"ОтменитьПлатежПоПлатежнойКарте",
        Ret([run](VH deviceId, VH cardNo, VH amount, VH receiptNo, VH rrn, VH authCode, VH slip) -> bool {
            return run(Kind::Void, deviceId, cardNo, amount, receiptNo, rrn, authCode, slip);
        }),
        seven);

    // ИтогиДняПоКартам і АварийнаяОтменаОперации гілок за ревізією не мають —
    // вони зареєстровані в базі й однакові для всіх фасадів.

    REPORT_INFO("Реєстрація платіжних методів ревізії 3004 завершена");
}
