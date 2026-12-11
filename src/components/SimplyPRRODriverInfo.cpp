#include "../core/pch.h"
#include "SimplyPRRODriverInfo.h"
#include "../helpers/ServiceTools.h"

REGISTER_COMPONENT(u"SimplyPRRODriverInfo", SimplyPRRODriverInfo)

namespace {

const char* const kDriverName        = "simplyPRRO";
const char* const kDriverDescription = "Програмний реєстратор розрахункових операцій simplyConnect";
const char* const kEquipmentType     = "ФискальныйРегистратор";
// Значення за замовчуванням параметрів 2..7 ПолучитьОписание. Платформа приймає пропущений
// параметр лише тоді, коли компонента дає СПРАВЖНЄ значення за замовчуванням: порожнє
// (VTYPE_EMPTY) вона читає як «немає» і кидає «Недостаточно фактических параметров» ще до
// виклику (виміряно: BAS УНФ 2.0.1.3, 8.3.27.2342, компонента 3.3.0.266). Тому — маркер;
// семипараметрова форма передає в [1] порожній рядок, з маркером не плутається.
const char* const kOmitted = "SimplyPRRODriverInfo:omitted";

std::string XmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&':  out += "&amp;";  break;
        case '<':  out += "&lt;";   break;
        case '>':  out += "&gt;";   break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:   out += c;
        }
    }
    return out;
}

} // namespace

// Толерантне читання параметра в рядок: 1С передає значення ОГОЛОШЕНИМ типом (число, булеве),
// а static_cast<std::string>(VH) кидає на всьому, крім рядка.
std::string SimplyPRRODriverInfo::VariantToString(VH value) {
    try {
        switch (value.type()) {
        case VTYPE_PWSTR: return static_cast<std::string>(value);
        case VTYPE_BOOL:  return static_cast<bool>(value) ? "true" : "false";
        case VTYPE_EMPTY:
        case VTYPE_NULL:  return {};
        default:          return std::to_string(static_cast<int64_t>(value));
        }
    } catch (...) {
        return {};
    }
}

SimplyPRRODriverInfo::SimplyPRRODriverInfo() {
    REPORT_INFO("Ініціалізація SimplyPRRODriverInfo");
    RegisterMethods();
}

SimplyPRRODriverInfo::~SimplyPRRODriverInfo() {
    ServiceTools::DisableComponentLogging(this);
}

std::string SimplyPRRODriverInfo::DriverVersion() const {
    auto it = params_.find("DriverVersion");
    return (it == params_.end() || it->second.empty()) ? AddInNative::version() : it->second;
}

std::string SimplyPRRODriverInfo::DescriptionXml() const {
    // Ті самі контрактні атрибути, що й у БПО-фасадів (bpo-contract.md §4.2).
    // IntegrationComponentVersion порожній — інакше картка покаже версію двічі (#37).
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
           "<DriverDescription "
           "Name=\"" + XmlEscape(kDriverName) + "\" "
           "Description=\"" + XmlEscape(kDriverDescription) + "\" "
           "EquipmentType=\"" + XmlEscape(kEquipmentType) + "\" "
           "IntegrationComponent=\"false\" "
           "MainDriverInstalled=\"true\" "
           "DriverVersion=\"" + XmlEscape(DriverVersion()) + "\" "
           "IntegrationComponentVersion=\"\" "
           "IsEmulator=\"false\" "
           "LocalizationSupported=\"false\" "
           "LogIsEnabled=\"false\" "
           "LogPath=\"\"/>";
}

void SimplyPRRODriverInfo::RegisterMethods() {
    AddFunction(u"GetInterfaceRevision", u"ПолучитьРевизиюИнтерфейса",
        Ret([]() -> int { return kInterfaceRevision; }));

    AddFunction(u"GetVersionNumber", u"ПолучитьНомерВерсии",
        Ret([this]() -> std::string { return DriverVersion(); }));

    // ⚠️ ДВІ форми під одним іменем. Одне ім'я методу = одна арність, тому метод
    // зареєстровано з 7 параметрами, а 2..7 мають значення за замовчуванням — маркер kOmitted.
    // Пропущені в 1С параметри платформа заповнює з GetParamDefValue. Звідси й розрізнення
    // форм (розкладку звірено з кодом конфігурацій ua і ru):
    //  - однопараметрова: ПолучитьОписание(ОписаниеДрайвераXML[OUT]) — у [1] маркер;
    //  - семипараметрова (ревізія ≥ 2005): (Наименование, Описание, ТипОборудования, РевизияИнтерфейса,
    //    ИнтеграционныйКомпонент, ОсновнойДрайверУстановлен, URLЗагрузкиДрайвера). Усі сім 1С читає
    //    як OUT і передає НЕпорожніми ("", Ложь, число ревізії).
    // Позиція 0 у двох формах означає різне (XML проти Наименование). Тому форму визначає
    // маркер у позиції 1, а не вміст позиції 0. Спільні модулі БПО додатково розпізнають
    // XML за префіксом "<?" у [0] — однопараметрова форма його дає.
    AddFunction(u"GetDescription", u"ПолучитьОписание",
        Ret([this](VH p0, VH p1, VH p2, VH p3, VH p4, VH p5, VH p6) -> bool {
            try {
                const bool sevenForm = VariantToString(p1) != kOmitted;
                if (!sevenForm) {
                    p0 = DescriptionXml();
                    return true;
                }
                p0 = std::string(kDriverName);
                p1 = std::string(kDriverDescription);
                p2 = std::string(kEquipmentType);
                p3 = static_cast<int64_t>(kInterfaceRevision);
                p4 = false;   // ИнтеграционныйКомпонент
                p5 = true;    // ОсновнойДрайверУстановлен
                p6 = std::string();   // URLЗагрузкиДрайвера
                return true;
            } catch (const std::exception& e) {
                REPORT_ERROR(std::string("Помилка ПолучитьОписание: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{
            ParamSpec{ u"DriverDescription", u"ОписаниеДрайвера", false, {} },
            ParamSpec{ u"Description", u"Описание", false, DefaultHelper(u"SimplyPRRODriverInfo:omitted") },
            ParamSpec{ u"EquipmentType", u"ТипОборудования", false, DefaultHelper(u"SimplyPRRODriverInfo:omitted") },
            ParamSpec{ u"InterfaceRevision", u"РевизияИнтерфейса", false, DefaultHelper(u"SimplyPRRODriverInfo:omitted") },
            ParamSpec{ u"IntegrationComponent", u"ИнтеграционныйКомпонент", false, DefaultHelper(u"SimplyPRRODriverInfo:omitted") },
            ParamSpec{ u"MainDriverInstalled", u"ОсновнойДрайверУстановлен", false, DefaultHelper(u"SimplyPRRODriverInfo:omitted") },
            ParamSpec{ u"DownloadURL", u"URLЗагрузкиДрайвера", false, DefaultHelper(u"SimplyPRRODriverInfo:omitted") } });

    // Обладнання немає — параметрів підключення теж. Порожня форма налаштувань, щоб
    // обгортки БПО (УстановитьПараметрыДрайвера / ПараметрыДрайвера) не падали.
    AddFunction(u"GetParameters", u"ПолучитьПараметры",
        Ret([](VH out) -> bool {
            out = std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?><Settings/>");
            return true;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DriverParameters", u"ПараметрыДрайвера", false, {} } });

    // Приймає будь-який параметр; змістовний лише DriverVersion — версія розширення 1С
    // для картки, бо драйвер ПРРО — код розширення, а не ця компонента.
    AddFunction(u"SetParameter", u"УстановитьПараметр",
        Ret([this](VH name, VH value) -> bool {
            params_[VariantToString(name)] = VariantToString(value);
            return true;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"Name", u"ИмяПараметра", true, {} },
                                ParamSpec{ u"Value", u"ЗначениеПараметра", false, DefaultHelper(u"") } });

    // ru: ПодключаемоеОборудованиеДрайверКлиент.ПараметрыДрайвераАсинх кличе його одразу після
    // ПолучитьПараметры і читає [0]. Виняток там дає «Ошибка получения описания драйвера».
    AddFunction(u"GetAdditionalActions", u"ПолучитьДополнительныеДействия",
        Ret([](VH out) -> bool {
            out = std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?><Actions/>");
            return true;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"Actions", u"ДополнительныеДействия", false, {} } });

    // Помилок у класі опису не буває; метод є, бо обгортки БПО питають його після відмови.
    AddFunction(u"GetLastError", u"ПолучитьОшибку",
        Ret([](VH descriptionOut) -> int {
            descriptionOut = std::string();
            return 0;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"ErrorDescription", u"ОписаниеОшибки", false, {} } });
}
