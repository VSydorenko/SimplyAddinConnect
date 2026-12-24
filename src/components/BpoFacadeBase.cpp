#include "../core/pch.h"
#include "BpoFacadeBase.h"
#include "../helpers/ServiceTools.h"
#include "../platform/MoneyFormat.h"

BpoFacadeBase::BpoFacadeBase() = default;

BpoFacadeBase::~BpoFacadeBase() {
    // Пристрій закриває НАЩАДОК у своєму деструкторі: CloseDevice() віртуальний,
    // а на момент роботи базового деструктора нащадка вже немає.
    ServiceTools::DisableComponentLogging(this);
}

// ============================ помилки ============================

void BpoFacadeBase::SetError(int code, const std::string& description,
                             const std::string& source, const std::string& deviceCode,
                             const nlohmann::json& machine) {
    lastErrorCode_ = code;
    lastErrorDesc_ = description;
    // Невідома категорія (-1): таблиця її не знає, тож і джерело не стверджуємо.
    lastErrorName_ = code < 0 ? std::string("UNKNOWN") : CodeName(code);
    lastErrorSource_ = (code < 0 || source.empty()) ? std::string("component") : source;
    lastErrorDeviceCode_ = deviceCode;
    lastErrorMachine_ = machine.is_object() ? machine : nlohmann::json::object();
}

void BpoFacadeBase::ClearError() {
    lastErrorCode_ = 0;
    lastErrorDesc_.clear();
    lastErrorName_.clear();
    lastErrorSource_.clear();
    lastErrorDeviceCode_.clear();
    lastErrorMachine_ = nlohmann::json::object();
}

namespace {
// Числова таксономія для ПолучитьОшибку (LONG): ЛИШЕ категорії компоненти. Сирий код
// пристрою числом НЕ проходить (docs/architecture/bpo-contract.md §4.3): відмова банку "0017" інакше
// стала б 17 = UNKNOWN_OUTCOME, і каса пішла б з'ясовувати долю операції, якої не було.
// ⚠️ Таблиця ЄДИНА на всю компоненту: числа 0..11 — наявна нумерація еквайрингу
// (ecr_native_host жорстко чекає 3 = UNSUPPORTED), 12..16 — коди принтера етикеток,
// 17..18 — доля операції, 19..24 — відповідь термінала й оплата на іншу суму.
// Нові коди дописувати з 25, наявні НЕ РУХАТИ.
struct CodeEntry { const char* name; int code; };
constexpr CodeEntry kCodes[] = {
    { "OK",                       0 },
    { "NOT_CONNECTED",            1 },
    { "DEVICE_BUSY",              2 },
    { "UNSUPPORTED",              3 },
    { "TIMEOUT",                  4 },
    { "DISCONNECTED",             5 },
    { "SEND_FAILED",              6 },
    { "STOPPED",                  7 },
    { "CONCURRENT",               8 },
    { "DESYNC",                   9 },
    { "BAD_RESPONSE",            10 },
    { "EXCEPTION",               11 },
    { "BAD_INPUT",               12 },
    { "TRANSPORT_ERROR",         13 },
    { "UNSUPPORTED_BARCODE",     14 },
    { "BARCODE_TOO_WIDE",        15 },
    { "RENDER_ERROR",            16 },
    { "UNKNOWN_OUTCOME",         17 },
    { "RECONNECTING",            18 },
    { "BANK_DECLINED",           19 },
    { "TERMINAL_ERROR",          20 },
    { "CANCELLED_ON_TERMINAL",   21 },
    { "PARTIAL_REVERSED",        22 },   // оплату на іншу суму (зокрема часткове схвалення) скасовано, гроші не списано
    { "PARTIAL_NOT_REVERSED",    23 },   // проведено на іншу чи нерозібрану суму, скасування відхилено або його не було: гроші списано
    { "PARTIAL_REVERSAL_UNKNOWN", 24 },  // оплата на іншу суму, доля скасування невідома
};

// Текст-префікс категорії відповіді термінала: називає код пристрою (docs/architecture/bpo-contract.md §4.3).
const char* DeviceCodeLead(const std::string& category) {
    if (category == "BANK_DECLINED")         return "Банк відхилив операцію";
    if (category == "TERMINAL_ERROR")        return "Помилка термінала";
    if (category == "CANCELLED_ON_TERMINAL") return "Операцію скасовано на терміналі";
    return nullptr;
}
}

int BpoFacadeBase::CodeToInt(const std::string& code) {
    for (const CodeEntry& e : kCodes)
        if (code == e.name) return e.code;
    return -1;   // невідома категорія (зокрема сирий код пристрою)
}

std::string BpoFacadeBase::CodeName(int code) {
    for (const CodeEntry& e : kCodes)
        if (code == e.code) return e.name;
    return std::string();
}

void BpoFacadeBase::SetErrorFromEnv(const ResultEnvelope& env) {
    const int code = CodeToInt(env.code);
    // Текст називає код пристрою: «Банк відхилив операцію (код 0005): <errorDescription>».
    // Порожній errorDescription драйвер уже замінив цим самим префіксом - не дублюємо.
    std::string text = env.description.empty() ? env.code : env.description;
    const char* lead = DeviceCodeLead(env.code);
    if (lead && !env.deviceCode.empty()) {
        const std::string prefix = std::string(lead) + " (код " + env.deviceCode + ")";
        text = (env.description.empty() || env.description == prefix) ? prefix : prefix + ": " + env.description;
    }
    // Машинні поля - лише для 22/23/24: їх кладе AcquiringFacadeBase у payload конверта.
    nlohmann::json machine = nlohmann::json::object();
    if (code >= 22 && code <= 24 && env.payload.is_object()) {
        for (const char* key : { "invoiceNumber", "rrn", "approvedAmount", "requestedAmount", "cancelCode" })
            machine[key] = PayloadStr(env, key);
    }
    // Відмова з порушенням протоколу (error:false) не однозначна: синхронний БПО бачить ознаку лише тут.
    if (env.payload.is_object() && env.payload.value("protocolViolation", false)) machine["protocolViolation"] = true;
    SetError(code, text, env.source, env.deviceCode, machine);
}

bool BpoFacadeBase::MapEnvToBool(const ResultEnvelope& env) {
    // Запобіжник: PARTIAL_APPROVED має ok:true, але БПО-фасад успіхом його не віддає ніколи.
    // Оплату й повернення розбирає AcquiringFacadeBase (22/23/24); сюди він доходить лише з
    // іншої операції. Там стан грошей неоднозначний, тож 24 («звірте чек»), а не 23 («X списано»).
    if (env.code == "PARTIAL_APPROVED") {
        const std::string invoice = PayloadStr(env, "invoiceNumber");
        const std::string approved = PayloadStr(env, "approvedAmount");
        const std::string text = "Термінал несподівано відповів частковим схваленням (код "
            + env.deviceCode + ", сума " + approved + ", чек " + invoice
            + "). Перевірте останній чек на терміналі";
        REPORT_ERROR(text);
        SetError(CodeToInt("PARTIAL_REVERSAL_UNKNOWN"), text, "bank", env.deviceCode,
                 nlohmann::json{ {"invoiceNumber", invoice}, {"rrn", PayloadStr(env, "rrn")},
                                 {"approvedAmount", approved}, {"requestedAmount", PayloadStr(env, "requestedAmount")},
                                 {"cancelCode", ""} });
        return false;
    }
    if (env.ok) { ClearError(); return true; }
    SetErrorFromEnv(env);
    return false;
}

std::string BpoFacadeBase::LastErrorJson() const {
    nlohmann::json j = {
        {"code",        lastErrorCode_},
        {"name",        lastErrorCode_ == 0 ? std::string("OK") : lastErrorName_},
        {"source",      lastErrorSource_.empty() ? std::string("component") : lastErrorSource_},
        {"deviceCode",  lastErrorDeviceCode_},
        {"description", lastErrorDesc_}};
    for (auto it = lastErrorMachine_.begin(); it != lastErrorMachine_.end(); ++it) j[it.key()] = it.value();
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// ============================ хелпери ============================

std::string BpoFacadeBase::XmlEscape(const std::string& s) {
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

std::string BpoFacadeBase::ToUpperAscii(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

std::string BpoFacadeBase::PayloadStr(const ResultEnvelope& env, const char* field) {
    try {
        if (!env.payload.is_object()) return {};
        auto it = env.payload.find(field);
        if (it == env.payload.end()) return {};
        if (it->is_string()) return it->get<std::string>();
        if (it->is_number_integer()) return std::to_string(it->get<int64_t>());
        if (it->is_number()) return MoneyToString(it->get<double>());
        return {};
    } catch (...) { return {}; }
}

std::string BpoFacadeBase::VariantToString(VH value) {
    try {
        switch (value.type()) {
        case VTYPE_PWSTR:
            return static_cast<std::string>(value);
        case VTYPE_EMPTY:
        case VTYPE_NULL:
            return {};
        case VTYPE_BOOL:
            return static_cast<bool>(value) ? "true" : "false";
        case VTYPE_R4:
        case VTYPE_R8: {
            const double d = value;
            // Ціле значення віддаємо без дробової частини: Port=2000, а не 2000.00.
            if (d == static_cast<double>(static_cast<long long>(d)))
                return std::to_string(static_cast<long long>(d));
            return MoneyToString(d);
        }
        default:
            return std::to_string(static_cast<int64_t>(value));
        }
    } catch (...) {
        return {};
    }
}

std::optional<double> BpoFacadeBase::VariantToNumber(VH value) {
    if (value.type() == VTYPE_ERROR) return std::nullopt;   // код помилки, а не число, хоч ядро його читає
    try { return static_cast<double>(value); }
    catch (...) { return std::nullopt; }
}

std::string BpoFacadeBase::Param(const char* name, const std::string& fallback) const {
    auto it = params_.find(name);
    return (it == params_.end() || it->second.empty()) ? fallback : it->second;
}

bool BpoFacadeBase::ParamBool(const char* name, bool fallback) const {
    const std::string raw = Param(name);
    if (raw.empty()) return fallback;
    const std::string v = ToUpperAscii(raw);
    if (v == "FALSE" || v == "0" || v == "НЕТ" || v == "НІ") return false;
    if (v == "TRUE"  || v == "1" || v == "ДА"  || v == "ТАК") return true;
    return fallback;
}

bool BpoFacadeBase::CheckDeviceId(const std::string& deviceId) {
    if (deviceId_.empty()) {
        SetError(1, "Обладнання не підключено");
        return false;
    }
    if (deviceId != deviceId_) {
        SetError(1, "Невідомий ідентифікатор пристрою: " + deviceId);
        return false;
    }
    return true;
}

// ======================= дефолти гачків =======================

std::string BpoFacadeBase::BuildActionsXml() const {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Actions/>";
}

bool BpoFacadeBase::RunAction(const std::string& name) {
    SetError(CodeToInt("BAD_INPUT"), "Невідома додаткова дія: " + name);
    return false;
}

// ============================ системні методи ============================

void BpoFacadeBase::RegisterSystemMethods() {

    AddFunction(u"GetInterfaceRevision", u"ПолучитьРевизиюИнтерфейса",
        Ret([this]() -> int { return InterfaceRevision(); }));

    AddFunction(u"GetVersionNumber", u"ПолучитьНомерВерсии",
        Ret([]() -> std::string { return AddInNative::version(); }));

    // Паспорт драйвера. EquipmentType тут ІНФОРМАЦІЙНИЙ (конфігурація його з переліком
    // не звіряє) — на відміну від EquipmentType, що ПРИХОДИТЬ в УстановитьПараметр.
    // Булеві конфігурація читає як ВРег(...) = "TRUE", тож "1" не спрацював би.
    AddFunction(u"GetDescription", u"ПолучитьОписание",
        Ret([this](VH out) -> bool {
            try {
                const DriverInfo info = BuildDriverInfo();
                const std::string ver = AddInNative::version();
                out = std::string(
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                    "<DriverDescription "
                    "Name=\"" + XmlEscape(info.name) + "\" "
                    "Description=\"" + XmlEscape(info.description) + "\" "
                    "EquipmentType=\"" + XmlEscape(info.equipmentType) + "\" "
                    "IntegrationComponent=\"false\" "
                    "MainDriverInstalled=\"true\" "
                    "DriverVersion=\"" + ver + "\" "
                    // Окремого інтеграційного компонента немає (IntegrationComponent="false"),
                    // а картка драйвера 1С дописує "/" + це поле, коли воно непорожнє:
                    // версія інакше показується двічі (#37, bpo-contract.md §4.2).
                    "IntegrationComponentVersion=\"\" "
                    "IsEmulator=\"false\" "
                    "LocalizationSupported=\"false\" "
                    "LogIsEnabled=\"" + (info.logEnabled ? "true" : "false") + "\" "
                    "LogPath=\"" + XmlEscape(Param("LogPath")) + "\"/>");
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка ПолучитьОписание: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DriverDescription", u"ОписаниеДрайвера", false, {} } });

    // Опис форми налаштувань. Формат СУВОРИЙ: корінь Settings, тип у TypeValue —
    // інакше форма БПО мовчки лишається без жодного поля (§3.1 контракту).
    AddFunction(u"GetParameters", u"ПолучитьПараметры",
        Ret([this](VH out) -> bool {
            try {
                out = BuildSettingsXml();
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DriverParameters", u"ПараметрыДрайвера", false, {} } });

    // Параметри приходять ПООДИНЦІ до Подключить, і першим — EquipmentType.
    AddFunction(u"SetParameter", u"УстановитьПараметр",
        Ret([this](VH name, VH value) -> bool {
            try {
                const std::string n = VariantToString(name);
                const std::string v = VariantToString(value);
                if (n == "EquipmentType" && !AcceptEquipmentType(v)) {
                    SetError(CodeToInt("BAD_INPUT"), "Непідтримуваний тип обладнання: " + v);
                    return false;
                }
                params_[n] = v;
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"Name", u"ИмяПараметра", true, {} },
                                ParamSpec{ u"Value", u"ЗначениеПараметра", false, DefaultHelper(u"") } });

    // Підключення: параметрів не приймає (вони вже накопичені), ИДУстройства — OUT.
    AddFunction(u"Connect", u"Подключить",
        Ret([this](VH deviceIdOut) -> bool {
            try {
                // Журнал вмикаємо ДО OpenDevice — щоб діагностика самого підключення
                // потрапила у файл. Рівень і шлях — з параметрів підключення.
                const std::string logPath = Param("LogPath");
                if (!logPath.empty())
                    ServiceTools::EnableComponentLogging(this, Param("LogLevel", "Info"), logPath);

                std::string id;
                if (!OpenDevice(id)) return false;   // OpenDevice сам поставив lastError
                deviceId_ = id;
                deviceIdOut = deviceId_;
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                REPORT_ERROR(std::string("Помилка Подключить: ") + e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства", false, {} } });

    AddFunction(u"Disconnect", u"Отключить",
        Ret([this](VH deviceId) -> bool {
            try {
                const std::string id = VariantToString(deviceId);
                if (!deviceId_.empty() && id != deviceId_) {
                    SetError(1, "Невідомий ідентифікатор пристрою: " + id);
                    return false;
                }
                CloseDevice();
                deviceId_.clear();
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"DeviceID", u"ИДУстройства", false, {} } });

    // Перевірка параметрів підключення з форми налаштувань. Підключеним бути НЕ
    // зобов'язана: форма кличе ТестУстройства одразу після УстановитьПараметр.
    AddFunction(u"EquipmentTest", u"ТестУстройства",
        Ret([this](VH resultOut, VH demoOut) -> bool {
            std::string text;
            bool demo = false;
            bool ok = false;
            try {
                ok = ProbeDevice(text, demo);
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                text = std::string("Помилка тесту: ") + e.what();
                ok = false;
            }
            demoOut = demo;
            resultOut = text;
            return ok;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"TestResult", u"РезультатТеста", false, {} },
                                ParamSpec{ u"DemoMode", u"АктивированДемоРежим", false, {} } });

    AddFunction(u"GetLastError", u"ПолучитьОшибку",
        Ret([this](VH descriptionOut) -> int {
            descriptionOut = lastErrorDesc_;
            return lastErrorCode_;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"ErrorDescription", u"ОписаниеОшибки", false, {} } });

    // Машинний вигляд тієї самої помилки: число, категорія, джерело, код пристрою, а для
    // 22/23/24 - номер чека й суми часткової оплати. ІНВАРІАНТ: lastError НЕ чіпає (ні
    // ClearError, ні SetError) - 1С читає його й ПолучитьОшибку в довільному порядку.
    AddFunction(u"LastErrorJSON", u"ПоследняяОшибкаJSON",
        Ret([this]() -> std::string { return LastErrorJson(); }));

    // Додаткові дії — пункти меню «Функції» форми налаштувань обладнання
    // (форма АДМІНІСТРАТОРА, не робоче місце касира).
    AddFunction(u"GetAdditionalActions", u"ПолучитьДополнительныеДействия",
        Ret([this](VH out) -> bool {
            try {
                out = BuildActionsXml();
                ClearError();
                return true;
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"Actions", u"ДополнительныеДействия", false, {} } });

    AddFunction(u"DoAdditionalAction", u"ВыполнитьДополнительноеДействие",
        Ret([this](VH actionName) -> bool {
            try {
                return RunAction(VariantToString(actionName));
            } catch (const std::exception& e) {
                SetError(-1, e.what());
                return false;
            }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"ActionName", u"ИмяДействия", true, {} } });

    REPORT_INFO("Реєстрація системних методів БПО-фасаду завершена");
}
