#pragma once
#include <cstddef>
#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

/// Приховування даних журналу: значення й таблиця правил -> значення для файла (ADR-0024).
/// Пишеться лише те, що таблиця назвала дозволеним і що має дозволений вигляд; решта стає позначкою
/// {"~":тип,"len":N} або {"~":тип,"empty":false}, коли довжина сама щось видає.
/// Класів, AddInNative і журналу рушій не знає; REPORT_* і ServiceTools звідси не кликати: ними пише сам журнал.
namespace Hiding {

/// Скалярне значення: число, булеве, рядок UTF-8, null, BLOB - Json::binary(байти).
using Json = nlohmann::ordered_json;

/// Де стоїть значення. В Args незнайому назву поля дала 1С, тож вона ховається (~keyN), а її значення - без довжини.
/// В інших місцях назву дав пристрій чи бібліотека: схожа на ідентифікатор лишається.
enum class Place { Args, Result, Out, Frame };

/// Що дозволено полю. Відкритого правила без переліку, шаблону чи типу немає.
class Rule {
public:
    // ---- Відкрите ----
    static Rule Words(std::vector<std::string> words);
    /// ECMAScript, збіг із цілим рядком до 200 байтів. Номер картки в шаблон уміщатись не сміє: тут його не шукають.
    static Rule Pattern(const std::string& regex);
    static Rule Flag();                              ///< булеве, зокрема рядком (XML, ключ=значення)
    static Rule Integer();                           ///< до 12 цифр, зокрема рядком
    static Rule Decimal();                           ///< сума чи розмір: до 12 цифр разом із дробом, зокрема рядком
    // ---- Робочі номери ----
    static Rule Number(size_t maxLength = 64);       ///< UUID, IPv4 з портом або A-Z a-z 0-9 - _ . : / без номера картки й понад 19 цифр поспіль
    /// Ім'я черги друку: будь-які знаки, крім керівних, без "@" і "://", без номера картки, доріжки й понад 19 цифр
    /// поспіль. Довше за межу - позначка, а не обрізок.
    static Rule QueueName(size_t maxChars = 120);
    /// Лише вже маскований: відкрито щонайбільше 6 перших і рівно 4 останні цифри; words - сталі замість номера.
    static Rule Pan(std::vector<std::string> words = {});
    static Rule Path(std::vector<std::string> words = {});   ///< вид місця й розширення; words - сталі замість шляху
    // ---- Чуже ----
    static Rule Secret();                            ///< позначка без довжини
    static Rule Data();                              ///< позначка з довжиною
    static Rule Base64();                            ///< позначка з довжиною розкодованого
    static Rule Document();                          ///< Base64 або BLOB; від 1 КБ розкодованого - ще sha256
    static Rule DeviceText(size_t maxChars = 200);   ///< CleanDeviceText; спрацював - позначка
    /// КОД; "КОД: хвіст" -> "КОД: [приховано]"; стала фраза з переліку. Решта - позначка.
    static Rule ErrorCode(std::vector<std::string> phrases = {});
    // ---- Рядок, що має поля. Не розібрано, обірвано чи надто глибоко - одна позначка ----
    static Rule JsonText(std::vector<std::string> words = {});   ///< words - сталі, що JSON не є
    static Rule XmlText();                           ///< атрибут - "@Ім'я", текст вузла - "#text"
    static Rule JsonOrPairs();                       ///< починається з '{' - JSON, інакше ключ=значення

private:
    friend class Walker;
    enum class Kind { Words, Pattern, Flag, Integer, Decimal, Number, QueueName, Pan, Path, Secret, Data, Base64, Document,
                      DeviceText, ErrorCode, JsonText, XmlText, JsonOrPairs };
    explicit Rule(Kind kind, std::vector<std::string> words = {}, size_t limit = 0)
        : kind(kind), words(std::move(words)), limit(limit) {}

    Kind kind;
    std::vector<std::string> words;
    size_t limit;
    std::shared_ptr<const std::regex> pattern;
};

/// Чи пише правило цей рядок як є - те саме рішення, що й в обході. Правило, що значення перетворює (шлях, текст
/// термінала, розбір), дозволу не дає. Порожній рядок - так.
bool Allows(const Rule& rule, std::string_view value);

/// Вигляд робочих значень пристрою: один і той самий в args (таблиці) і в тексті повідомлень (ServiceTools::Work*).
namespace Device {
const Rule& ComPort();        ///< "COM" (регістр будь-який) і до трьох цифр
const Rule& Address();        ///< хост і ідентифікатор пристрою
const Rule& PrintQueue();     ///< ім'я черги друку Windows
} // namespace Device

/// Ім'я поля макета: латиниця чи кирилиця, "_" і групи до 4 цифр, між якими є літера, тож номер не складається.
/// Один вигляд для args друку й тексту попереджень принтера.
const Rule& FieldName();

/// Значення рівня журналу, які приймають ИспользоватьЛогирование та параметр LogLevel: один перелік для таблиць.
const Rule& LogLevel();

/// Умова на сусіднє поле того самого об'єкта або на поле всередині сусіднього ("diagnostic.category"). Поля немає чи воно
/// не скаляр - умова не виконана.
struct Condition {
    static Condition Is(std::string field, std::vector<std::string> values) { return { std::move(field), std::move(values), true }; }
    static Condition Not(std::string field, std::vector<std::string> values) { return { std::move(field), std::move(values), false }; }

    std::string field;                 ///< порожньо - умови немає
    std::vector<std::string> values;
    bool expected = true;
};

struct Entry {
    std::string method;                ///< "Метод", "Метод/варіант", "Метод/*" - кожен відомий варіант, "*" - кожен метод
    Place place;
    std::string path;                  ///< повний: "Параметр.поле.поле"; результат і кадр - від ""; масив шляху не змінює
    Rule rule;
    Condition when{};                  ///< діє перше правило шляху, чия умова виконана; жодного - приховано
};

/// Правила методу визначає значення аргументу: ВызватьUAPKI - метод бібліотеки, УстановитьПараметр - ім'я параметра.
struct MethodByArgument {
    std::string method;
    std::string argument;
    std::vector<std::string> values;   ///< відомі; з іншим значенням приховано весь виклик, і саме значення теж
};

/// Таблицю тримати статичною всередині функції: шаблони компілюються під час її побудови.
struct Table {
    std::vector<MethodByArgument> byArgument;
    std::vector<Entry> entries;
};

/// Метод, за яким шукають правила: "Метод" або "Метод/варіант". args - об'єкт {ім'я: значення}.
/// Обчислюється раз, з аргументів до виклику обробника; той самий рядок іде в Hide для result і out.
std::string MethodKey(const Table& table, const std::string& method, const Json& args);

/// Об'єкт у розібраному рядку має до 256 полів, більший стає однією позначкою.
/// Args і Out: value - об'єкт {ім'я параметра: скаляр}, імена параметрів лишаються. Result і Frame: value - скаляр.
/// Для Args method може бути й самим методом: варіант визначається тут же. Готовий ключ, що з аргументами не збігається,
/// ховає весь виклик.
/// Розібраний рядок - {"~":"json","json":{...}} (xml, kv); тіло кадру - без обгортки.
Json Hide(const Table& table, const std::string& method, Place place, const Json& value);

/// Позначка з типом і довжиною: для значень, яких жодна таблиця не описує.
Json Marker(const Json& value);

/// {"~":"path","place":"module"|"profile"|"given","ext":".p12"}; невідоме розширення - "?", немає - без поля.
Json HidePath(const std::string& path);

/// Текст термінала: є номер картки, доріжка чи понад 19 цифр поспіль (крім номера сесії) - порожньо; інакше той
/// самий, до maxChars символів. Перевіряється весь текст, обрізається після перевірки. Дата й час цифр сусідніх чисел не
/// продовжують: "чек 000139, 2024-02-01 12:13:14" - не номер картки.
std::string CleanDeviceText(std::string_view text, size_t maxChars = 200);

/// ZPL -> масив команд. Лишаються відомі команди з числовими параметрами; дані полів, растр і решта - позначки.
/// Растр ^GFA, чия довжина збігається із заголовком, - {"~":"raster","len":N,"black":"0"|"<1"|"5".."100"}: груба частка чорного.
Json HideZpl(std::string_view zpl);

/// Рядок "ключ=значення, ключ='значення'". Непридатний - false.
bool ParsePairs(std::string_view text, std::vector<std::pair<std::string, std::string>>& pairs);

} // namespace Hiding
