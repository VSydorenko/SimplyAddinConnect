#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include "../platform/MoneyFormat.h"
#include "../platform/ResultEnvelope.h"
#include "AcquiringJudgement.h"

/// Що термінал і протокол РЕАЛЬНО вміють. Це властивість ОБЛАДНАННЯ, а не фасаду:
/// саме тому прапорці живуть тут, а не захардкожені в ПараметрыТерминала.
/// Термінал, що вміє часткове скасування, вмикає його одним рядком у своєму драйвері.
///
/// Дефолти — усе вимкнено СВІДОМО: непідтримуване має бути станом за замовчуванням,
/// щоб забути ввімкнути було безпечно, а забути вимкнути — неможливо.
struct AcquiringCapabilities {
    std::string terminalId;               ///< TerminalParameters@TerminalID
    bool printSlipOnTerminal = false;     ///< термінал друкує квитанції сам
    bool shortSlip = false;
    bool cashWithdrawal = false;
    bool electronicCertificates = false;
    bool partialCancellation = false;
    bool consumerPresentedQR = false;
    bool listCardTransactions = false;
};

/// Реквізити ВИХІДНОЇ операції, на яку посилається повернення чи скасування (ADR-0017).
/// Рядки - як прийшли від 1С; порожній = не передано. Який із них обов'язковий для
/// повернення чи скасування, знає протокол, тож перевіряє це драйвер.
struct OriginalRef {
    std::string rrn;            ///< СсылочныйНомер
    std::string approvalCode;   ///< КодАвторизации
    std::string invoiceNumber;  ///< НомерЧека - номер чека ТЕРМІНАЛА
    // Лише з посилання на оплату: сама 1С їх не передає.
    std::optional<long long> amount;   ///< фактична сума оплати, копійки; порожньо - невідома
    std::string terminalId;            ///< термінал оплати; порожньо - невідомий
};

/// Чесна відмова у формі, якої вимагає ІТС §1.3: в описі помилки має бути прямо
/// сказано, що функція обладнанням не підтримується.
inline ResultEnvelope AcquiringUnsupported(const std::string& method) {
    return ResultEnvelope::Fail("UNSUPPORTED",
        "Операція \"" + method + "\" не підтримується обладнанням");
}

/// Відмова до дроту. Відповідь без вердикту - review, тож rejected треба назвати явно.
inline AcquiringReply AcquiringRefused(ResultEnvelope envelope) {
    AcquiringReply reply = std::move(envelope);
    reply.judgement.verdict = AcquiringVerdict::Rejected;
    reply.judgement.description = reply.description;
    return reply;
}

/// Запитана сума мусить дорівнювати переданій (спека стандарту §5.2.4): частку копійки відхиляємо, а не округлюємо.
/// Питати до дроту й до MoneyToString: далі частки вже не видно. Порожньо - сума придатна або її судить інше правило.
inline std::optional<ResultEnvelope> AcquiringRefuseFraction(double amount) {
    if (IsWholeKopecks(amount)) return std::nullopt;
    return ResultEnvelope::Fail("BAD_INPUT", "Сума має мати не більше двох знаків після коми");
}

/// Межа, за якою ховається протокол еквайрингу. Фасад працює ВИКЛЮЧНО через неї.
///
/// ⚠️ Інтерфейс спроєктовано на ОДНОМУ відомому протоколі (ПриватБанк JSON), тож
/// ризик, що для BPOS1 він виявиться не зовсім тим, реальний і прийнятий свідомо.
/// Коли з'явиться друга реалізація — уточнюємо ЗА ФАКТОМ, а не вгадуємо наперед.
///
/// Операції мають ДЕФОЛТНІ реалізації з чесною відмовою: непідтримуване лишається
/// поведінкою за замовчуванням, а не обов'язком кожного драйвера.
class IAcquiringDriver {
public:
    virtual ~IAcquiringDriver() = default;

    // ---- з'єднання ----
    /// Параметри — сирою мапою з УстановитьПараметр: набір імен у кожного протоколу
    /// свій (він же й описує їх у SettingsXml), тож фасад у них не заглядає.
    virtual ResultEnvelope Open(const std::map<std::string, std::string>& params) = 0;
    virtual void Close() = 0;
    virtual bool IsConnected() const = 0;
    /// Чи драйвер ще тримає ціль: канал відкритий або буде перевідкритий. Після невдалого Open фасад так вирішує, чи
    /// ТестУстройства перевіряє живе з'єднання. Без типової реалізації: IsConnected() у паузі перепідключення каже «ні»,
    /// і перевірка відкрила б друге з'єднання до монопольного термінала. Close від цього не залежить.
    virtual bool HasSomethingToClose() const = 0;

    // ---- ідентичність і опис ----
    virtual std::string Vendor() const = 0;
    virtual std::string Model() const = 0;
    virtual std::string DriverName() const = 0;          ///< DriverDescription@Name
    virtual std::string DriverDescription() const = 0;   ///< @Description
    virtual std::string SettingsXml() const = 0;         ///< форма налаштувань цього протоколу
    virtual AcquiringCapabilities Capabilities() const = 0;
    /// Стабільний ключ ЦІЛІ підключення для цих параметрів (напр. "tcp://10.0.0.5:2000").
    /// Потрібен фасаду, щоб зрозуміти, чи веде нова конфігурація на той самий канал,
    /// що й активне з'єднання. Підключення не робить і стану не змінює.
    ///
    /// ⚠️ КРИТЕРІЙ СКЛАДУ: у ключ входить рівно те, зміна чого робить НАЯВНИЙ КАНАЛ
    /// НЕПРИДАТНИМ, — а не те, що «ідентифікує пристрій». Різниця не теоретична: Baud
    /// для COM лишає фізичну ціль тією самою, але вимагає перевідкриття каналу, тож у
    /// ключ входить. І навпаки — параметри поведінки операцій, таймаути й журналювання
    /// у ключ НЕ входять: їх зміна не робить перевірене підключення неперевіреним.
    ///
    /// ⚠️ НЕ КОНКАТЕНУЙ УСЮ МАПУ params. Це очевидна лінива реалізація, і вона тиха:
    /// зміна будь-якого стороннього параметра (VoidAsRefund, таймаут з'єднання, рівень
    /// журналювання — жоден з них ціллю не є) дасть хибне «ціль змінилась». При живому
    /// каналі це не «просто помилка»: фасад відкриє ДРУГУ сесію до ТОГО САМОГО
    /// монопольного термінала, поки перша ще жива, — результат: хибне «недоступно» на
    /// справному обладнанні плюс зайвий стук у зайнятий термінал. Компілятор цього не
    /// спіймає, тест сусіднього драйвера — теж.
    ///
    /// ⚠️ КЛЮЧ МАЄ БУТИ ДЕТЕРМІНОВАНИМ: еквівалентні написання зводь до одного вигляду.
    /// Порожній Host і Host="0.0.0.0", або TERM01 і term01 — якщо для Open() це та сама
    /// адреса, ключ зобов'язаний це показати: підставляй ті самі дефолти, що й при
    /// підключенні, і нормалізуй регістр там, де він не значущий. Інакше — той самий
    /// дефект іншим шляхом: хибне «ціль змінилась» на насправді незмінному каналі, друга
    /// сесія в монопольний термінал, хибне «недоступно» про справне обладнання.
    /// Реалізація ПриватБанку (EcrPrivatJsonAcquiring::BuildConnectionString) це вже
    /// робить — дефолти Port/Baud, up-case TransportKind — можна брати за зразок.
    ///
    /// ⚠️ ЗНАЧЕННЯ ВИДИМЕ: воно потрапляє в текст результату ТестУстройства (на екран
    /// каси) і в журнал. Тому НЕ включай у нього облікові дані — паролі, токени, ключі
    /// мерчанта. Якщо таке поле справді потрібне для порівняння, включай його у
    /// вигляді, непридатному для відновлення (напр. хеш), а не відкритим текстом.
    ///
    /// ⚠️ Свідомо ЧИСТО ВІРТУАЛЬНИЙ, без дефолту: ідентичність каналу зобов'язаний
    /// уміти кожен драйвер — це така сама його властивість, як Vendor()/SettingsXml().
    /// Дефолт тут був би небезпечний: драйвер, що забув його перевизначити, віддавав би
    /// однаковий ключ для різних терміналів, і ТестУстройства мовчки перевіряло б не ту
    /// адресу — рівно той дефект, проти якого цей метод і заведено.
    virtual std::string TargetKey(const std::map<std::string, std::string>& params) const = 0;
    /// ИДУстройства для 1С; питати лише після вдалого Open. Однакові налаштування дають те саме значення в кожному сеансі.
    /// Типове - стале: один об'єкт - один пристрій (ADR-0012). Драйвер, чий об'єкт почергово обслуговує кілька
    /// терміналів, мусить розрізняти їх тут: за цим значенням фасад відбиває команду для попереднього (ADR-0023).
    virtual std::string DeviceIdentity() const { return "ECR-1"; }
    /// Коротка перевірка зв'язку для ТестУстройства. Фінансових наслідків не має.
    virtual ResultEnvelope Probe() = 0;
    /// Серійний номер ФІЗИЧНОГО термінала від самого термінала (не TID мерчанта на хості).
    /// Конверт: ok - термінал відповів; payload {serialNumber, version}. serialNumber порожній =
    /// відповідь є, але серійного номера з неї однозначно не виділено - вгадувати драйвер не сміє:
    /// значення йде у фіскальний чек. version - сирий рядок термінала, для показу адміністратору.
    /// Фінансових наслідків не має. Дефолт - чесна відмова.
    virtual ResultEnvelope TerminalIdentity() { return AcquiringUnsupported("Серійний номер термінала"); }

    // ---- операції ----
    virtual AcquiringReply Purchase(double amount) {
        (void)amount; return AcquiringUnsupported("Оплата");
    }
    virtual AcquiringReply Refund(double amount, const OriginalRef& orig) {
        (void)amount; (void)orig; return AcquiringUnsupported("Повернення");
    }
    /// Власна операція скасування протоколу. UNSUPPORTED - сам скасувати не може, але за orig можна повернути amount:
    /// фасад піде шляхом VoidAsRefund. Лише до дроту (ADR-0004). Інша відмова до дроту - через AcquiringRefused.
    virtual AcquiringReply Void(double amount, const OriginalRef& orig) {
        (void)amount; (void)orig; return AcquiringUnsupported("Скасування");
    }
    /// Скасування операції за номером чека термінала (invoiceNumber). Потрібне фасаду, щоб
    /// скасувати оплату, проведену на іншу суму: протокол ПриватБанку вимагає для цього саме такий метод.
    /// rrn - скасовуваної операції, як його назвав термінал; порожній - не назвав. Протокол, що називає RRN у відповіді на
    /// скасування, звіряє його: скасувати термінал міг не ту операцію.
    virtual AcquiringReply CancelByReceipt(const std::string& invoiceNumber, const std::string& rrn) {
        (void)invoiceNumber; (void)rrn; return AcquiringUnsupported("Скасування за чеком");
    }
    virtual AcquiringReply DayTotals()     { return AcquiringUnsupported("Підсумки дня по картах"); }
    virtual ResultEnvelope Audit()         { return AcquiringUnsupported("X-звіт"); }
    virtual ResultEnvelope EmergencyVoid() { return AcquiringUnsupported("Аварійне скасування"); }

    /// Ознака протоколу в посиланні на оплату (AcquiringReference.h): малі латинські літери й цифри. Лежить у базах 1С
    /// роками, тож НЕ міняється ніколи. Без типової реалізації: дві однакові ознаки пустили б чужу оплату на дріт.
    virtual std::string ReferenceProtocol() const = 0;

    /// Доля фінансової операції покоління generation (AcquiringReply::generation), хоч би скільки команд пройшло після
    /// неї. ПриватБанк чекає фонового з'ясування не довше за залишок його межі (ecrprivatjson.md §6.7); SSI робить одну
    /// коротку спробу. Доки доля невідома, вердикт - pending, а його текст - факт на мить питання. nullopt - драйвер цієї
    /// операції вже не пам'ятає.
    virtual std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t generation) {
        (void)generation; return std::nullopt;
    }
    /// Correlation id каси (ИдентификаторЗапроса БПО), прозорим рядком. repeated - каса ним
    /// уже позначала операцію, яка могла рухати гроші: команда на дріт не йде (AcquiringOperation::SetRequestId).
    /// Без типової реалізації: драйвер, що мовчки відкинув би repeated, списав би гроші вдруге.
    virtual void SetRequestId(const std::string& id, bool repeated) = 0;
};
