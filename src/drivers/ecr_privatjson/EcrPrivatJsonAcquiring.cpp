#include "../../core/pch.h"
#include "EcrPrivatJsonAcquiring.h"
#include "../../platform/MoneyFormat.h"
#include "../AcquiringFields.h"
#include "../../helpers/ServiceTools.h"
#include <algorithm>
#include <sstream>

namespace {
constexpr const char* kTag = "EcrPrivatJsonAcquiring";
/// Таймаут короткого службового запиту (перевірка зв'язку при ТестУстройства).
constexpr int kProbeTimeoutMs = 5000;

std::string ToUpperAscii(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

std::string Get(const std::map<std::string, std::string>& p, const char* name,
                const std::string& fallback = "") {
    auto it = p.find(name);
    return (it == p.end() || it->second.empty()) ? fallback : it->second;
}
} // namespace

std::string EcrPrivatJsonAcquiring::BuildConnectionString(
        const std::map<std::string, std::string>& params) {
    const std::string kind = ToUpperAscii(Get(params, "TransportKind", "tcp"));
    if (kind == "COM") {
        const std::string port = Get(params, "ComPort");
        const std::string baud = Get(params, "Baud", "115200");
        return port.empty() ? std::string() : (port + ":" + baud);
    }
    const std::string host = Get(params, "Host");
    const std::string port = Get(params, "Port", "2000");
    return host.empty() ? std::string() : ("tcp://" + host + ":" + port);
}

// MerchantIndex: порожнє або ціле число >= 1 (docs/architecture/ecrprivatjson.md §6.9). 0 означає «усі мерчанти» у протоколі звітів,
// тож явний нуль у записі обладнання закрив би пакети всіх організацій - відхиляється, як і нечислове.
bool EcrPrivatJsonAcquiring::ParseMerchantIndex(const std::map<std::string, std::string>& params,
                                                std::string& normalized) {
    normalized.clear();
    auto it = params.find("MerchantIndex");
    if (it == params.end()) return true;
    std::string v = it->second;
    const char* ws = " \t\r\n";
    const size_t b = v.find_first_not_of(ws);
    if (b == std::string::npos) return true;   // лише пробіли = порожнє
    v = v.substr(b, v.find_last_not_of(ws) - b + 1);
    if (v.empty()) return true;
    if (v.size() > 9) return false;   // індекс мерчанта - мала кількість; довшим числам тут не місце
    // Строго ^[1-9][0-9]{0,8}$: провідний нуль ("007", "00", "0") - неоднозначний ввід для індексу, що веде
    // на гроші іншої організації; відхиляється, а не нормалізується.
    if (v[0] < '1' || v[0] > '9') return false;
    for (char c : v) if (c < '0' || c > '9') return false;
    normalized = v;
    return true;
}

nlohmann::json EcrPrivatJsonAcquiring::MerchantExtra() const {
    nlohmann::json extra = nlohmann::json::object();
    if (!merchantIndex_.empty()) extra["merchantId"] = merchantIndex_;
    return extra;
}

ResultEnvelope EcrPrivatJsonAcquiring::Open(const std::map<std::string, std::string>& params) {
    const std::string conn = BuildConnectionString(params);
    if (conn.empty())
        return ResultEnvelope::Fail("BAD_INPUT", "Не задано параметри підключення до термінала");
    // Знімок мерчанта: валідується й запам'ятовується тут; операції беруть його, а не поточні параметри.
    std::string merchant;
    if (!ParseMerchantIndex(params, merchant))
        return ResultEnvelope::Fail("BAD_INPUT",
            "Індекс мерчанта (MerchantIndex) має бути порожнім або цілим числом від 1; 0 і нечислові значення не допускаються");
    if (!drv_.Connect(conn))
        return ResultEnvelope::Fail("NOT_CONNECTED", "Не вдалося підключитися до термінала: " + conn);
    // Мерчант і ключ цілі - лише ПІСЛЯ успішного Connect: невдалий Connect може лишити живою стару
    // сесію (docs/tech-debt.md), і наступна оплата пішла б на старий термінал з новим merchantId, а
    // навчання відповідності записало б номер старого мерчанта під новим ключем.
    merchantIndex_ = merchant;
    drv_.SetTargetKey(TargetKey(params));
    return ResultEnvelope::Ok({ { "connection", conn } });
}

void EcrPrivatJsonAcquiring::Close()            { drv_.Disconnect(); }
bool EcrPrivatJsonAcquiring::IsConnected() const { return drv_.IsConnected(); }
bool EcrPrivatJsonAcquiring::HasSomethingToClose() const { return drv_.HasSession(); }
std::string EcrPrivatJsonAcquiring::Vendor() const { return drv_.Vendor(); }
std::string EcrPrivatJsonAcquiring::Model() const  { return drv_.Model(); }

std::string EcrPrivatJsonAcquiring::DriverName() const {
    return "Драйвер еквайрингового термінала (SimplyAddinConnect)";
}
std::string EcrPrivatJsonAcquiring::DriverDescription() const {
    return "Платіжний термінал ПриватБанк, JSON-протокол, TCP/COM";
}

// Опис форми налаштувань ЦЬОГО протоколу. Формат СУВОРИЙ: корінь Settings, тип у
// TypeValue — інакше форма БПО мовчки лишається без жодного поля (§3.1 контракту).
// Літерал живе тут, а не у фасаді: у BPOS1 набір параметрів підключення буде свій,
// і фасад не має про це знати.
std::string EcrPrivatJsonAcquiring::SettingsXml() const {
    return std::string(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<Settings>"
        "<Page Caption=\"Параметри\">"
        "<Group Caption=\"Підключення\">"
        "<Parameter Name=\"TransportKind\" Caption=\"Транспорт\" TypeValue=\"String\" DefaultValue=\"tcp\">"
        "<ChoiceList>"
        "<Item Value=\"tcp\">Мережа (TCP/Wi-Fi)</Item>"
        "<Item Value=\"com\">COM/USB</Item>"
        "</ChoiceList>"
        "</Parameter>"
        "<Parameter Name=\"Host\" Caption=\"IP-адреса термінала\" TypeValue=\"String\" DefaultValue=\"\""
        " Description=\"Лише для транспорту tcp\"/>"
        "<Parameter Name=\"Port\" Caption=\"Порт\" TypeValue=\"Number\" DefaultValue=\"2000\""
        " Description=\"Лише для транспорту tcp; типовий порт термінала — 2000\"/>"
        "<Parameter Name=\"ComPort\" Caption=\"COM-порт\" TypeValue=\"String\" DefaultValue=\"\""
        " Description=\"Лише для транспорту com, напр. COM4\"/>"
        "<Parameter Name=\"Baud\" Caption=\"Швидкість COM\" TypeValue=\"Number\" DefaultValue=\"115200\"/>"
        "</Group>"
        "<Group Caption=\"Мерчант\">"
        "<Parameter Name=\"MerchantIndex\" Caption=\"Індекс мерчанта термінала\" TypeValue=\"String\" DefaultValue=\"\""
        " Description=\"Порожньо — як зараз (усі мерчанти, merchantId 0). Ціле число від 1 — оплати, повернення,"
        " X-звіт і звірка цієї каси йдуть лише на цього мерчанта. Для спільного термінала: свій індекс на кожну касу\"/>"
        "</Group>"
        "<Group Caption=\"Поведінка операцій\">"
        "<Parameter Name=\"VoidAsRefund\" Caption=\"Скасування виконувати поверненням\""
        " TypeValue=\"Boolean\" DefaultValue=\"true\""
        " Description=\"Термінал не має власної операції скасування. Увімкнено —"
        " скасування виконується поверненням за RRN (зворотна транзакція)."
        " Вимкнено — операція відхиляється як непідтримувана\"/>"
        "</Group>"
        "<Group Caption=\"Журналювання\">"
        "<Parameter Name=\"LogLevel\" Caption=\"Рівень деталізації\" TypeValue=\"String\" DefaultValue=\"Info\">"
        "<ChoiceList>"
        "<Item Value=\"Error\">Лише помилки</Item>"
        "<Item Value=\"Warn\">Попередження</Item>"
        "<Item Value=\"Info\">Звичайний</Item>"
        "<Item Value=\"Debug\">Детальний</Item>"
        "<Item Value=\"Trace\">Повний, з обміном</Item>"
        "</ChoiceList>"
        "</Parameter>"
        "<Parameter Name=\"LogPath\" Caption=\"Файл журналу\" TypeValue=\"String\" DefaultValue=\"\""
        " Description=\"Порожньо — журнал не пишеться у файл\"/>"
        "</Group>"
        "</Page>"
        "</Settings>");
}

AcquiringCapabilities EcrPrivatJsonAcquiring::Capabilities() const {
    AcquiringCapabilities c;
    // Маска мерчанта (TID) у протоколі своя в кожного мерчанта (getMaskList, §6.5), а серійний номер термінала
    // вимагає двох запитів (TerminalIdentity) - ПараметрыТерминала їх не робить. Тут модель як
    // стабільне значення без мережі; що 1С робить із TerminalID - у цьому репо неперевірюване.
    c.terminalId = drv_.Model();
    c.printSlipOnTerminal = true;   // N950 друкує квитанції сам; 1С не проситиме друк на ЧПУ
    // Решта лишається false: часткове скасування, видача готівки, Consumer-Presented QR,
    // електронні сертифікати й список операцій протокол/термінал не вміють
    // (docs/architecture/ecrprivatjson.md §8). Конфігурація відсіє їх ДО виклику драйвера.
    return c;
}

// Ключ цілі — ТОЙ САМИЙ рядок підключення, який піде в Open: він і є повний набір
// того, зміна чого робить наявний канал непридатним (TransportKind + Host/Port або
// ComPort/Baud). Baud тут не зайвий: порт лишається тим самим, але на іншій швидкості
// канал доведеться перевідкрити. Решта параметрів форми — VoidAsRefund, журналювання —
// у ключ НЕ входить: їх зміна не робить перевірене підключення неперевіреним.
// Облікових даних протокол у параметрах не має, тож показувати ключ адміністратору
// безпечно (див. вимогу видимості в IAcquiringDriver::TargetKey).
std::string EcrPrivatJsonAcquiring::TargetKey(
        const std::map<std::string, std::string>& params) const {
    return BuildConnectionString(params);
}

ResultEnvelope EcrPrivatJsonAcquiring::Probe() {
    return drv_.Execute("GetTerminalInfo", nlohmann::json::object(), kProbeTimeoutMs);
}

std::vector<std::string> EcrPrivatJsonAcquiring::MasksFromPayload(const nlohmann::json& payload) {
    std::vector<std::string> masks;
    if (!payload.is_object()) return masks;
    for (auto it = payload.begin(); it != payload.end(); ++it) {
        const std::string& key = it.key();
        // Лише "індекс -> маска" (§6.5); msgType та інші службові поля відкидаємо.
        const bool numericKey = !key.empty()
            && std::all_of(key.begin(), key.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
        if (numericKey && it.value().is_string() && !it.value().get<std::string>().empty())
            masks.push_back(it.value().get<std::string>());
    }
    return masks;
}

std::string EcrPrivatJsonAcquiring::ExtractSerialNumber(const std::string& version,
                                                        const std::vector<std::string>& masks) {
    // Токени через пробільні символи. Рівно два: «ПЗ» і «маска + с/н». Інша кількість - формат
    // не той, що описаний у §5.8, і будь-яке «найкраще припущення» пішло б у фіскальний чек.
    std::vector<std::string> tokens;
    {
        std::istringstream in(version);
        for (std::string t; in >> t;) tokens.push_back(t);
    }
    if (tokens.size() != 2) return {};
    const std::string& tail = tokens[1];

    // Рівно ОДНА різна маска-префікс. Дві різні (напр. "TESTKKM" і "TESTKKM0") - межа неоднозначна;
    // однакова маска під кількома індексами - це одна маска. Маска, РІВНА хвосту, теж кандидат:
    // відкинь її мовчки - і коротша сусідня маска віддала б залишок як «номер» (#88, рев'ю).
    std::string match;
    for (const auto& m : masks) {
        if (m.empty() || tail.size() < m.size() || tail.compare(0, m.size(), m) != 0) continue;
        if (match.empty()) match = m;
        else if (m != match) return {};
    }
    // Хвіст = маска: номера в рядку немає.
    return (match.empty() || match.size() == tail.size()) ? std::string{} : tail.substr(match.size());
}

ResultEnvelope EcrPrivatJsonAcquiring::TerminalIdentity() {
    try {
        ResultEnvelope info = drv_.Execute("GetTerminalInfo", nlohmann::json::object(), kProbeTimeoutMs);
        if (!info.ok) return info;
        const std::string version = info.payload.is_object() && info.payload.contains("version")
                                    && info.payload["version"].is_string()
            ? info.payload["version"].get<std::string>() : std::string{};

        std::string serial;
        if (!version.empty()) {
            const ResultEnvelope masks = drv_.GetMaskList();
            if (masks.ok) {
                serial = ExtractSerialNumber(version, MasksFromPayload(masks.payload));
            } else if (masks.code != "UNSUPPORTED") {
                // Перехідна відмова (доріжка зайнята, таймаут, обрив) - чесна помилка, щоб адміністратор
                // повторив. «Не розібрано» тут було б неправдою: термінал просто не встиг відповісти.
                return masks;
            }
            // UNSUPPORTED: термінал не знає getMaskList - межу маски підтвердити нічим, serial лишається "".
        }
        if (serial.empty())
            NEUTRAL_REPORT_WARN(kTag, "Серійний номер з відповіді термінала не виділено, version: " + version);
        return ResultEnvelope::Ok({ { "serialNumber", serial }, { "version", version } });
    }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка TerminalIdentity: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

AcquiringReply EcrPrivatJsonAcquiring::Purchase(double amount) {
    try { return drv_.Purchase(MoneyToString(amount), MerchantExtra()); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка Purchase: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

AcquiringReply EcrPrivatJsonAcquiring::Refund(double amount, const OriginalRef& orig) {
    try { return drv_.Refund(MoneyToString(amount), orig.rrn, MerchantExtra()); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка Refund: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

AcquiringReply EcrPrivatJsonAcquiring::CancelByReceipt(const std::string& invoiceNumber, const std::string&) {
    try { return drv_.Withdrawal(AcquiringTrim(invoiceNumber)); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка CancelByReceipt: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

AcquiringReply EcrPrivatJsonAcquiring::DayTotals() {
    // ИтогиДняПоКартам = підсумки на хост для звірки = Verify драйвера (протокол §5.18).
    try { return drv_.Verify(merchantIndex_.empty() ? std::string("0") : merchantIndex_); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка DayTotals: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

ResultEnvelope EcrPrivatJsonAcquiring::Audit() {
    try { return drv_.Audit(merchantIndex_.empty() ? std::string("0") : merchantIndex_); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка Audit: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

std::string EcrPrivatJsonAcquiring::ReferenceProtocol() const { return "privat"; }

bool EcrPrivatJsonAcquiring::StartPurchase(double amount) {
    return drv_.StartPurchase(MoneyToString(amount), MerchantExtra());
}
bool EcrPrivatJsonAcquiring::StartRefund(double amount, const OriginalRef& orig) {
    return drv_.StartRefund(MoneyToString(amount), orig.rrn, MerchantExtra());
}
int  EcrPrivatJsonAcquiring::OperationState() const { return static_cast<int>(drv_.OperationState()); }
bool EcrPrivatJsonAcquiring::TryGetOperationResult(AcquiringReply& out) const {
    return drv_.TryGetOperationResult(out);
}
int  EcrPrivatJsonAcquiring::LastStatus() const { return drv_.LastStatus(); }
void EcrPrivatJsonAcquiring::CancelOperation()  { drv_.CancelOperation(); }

AcquiringReply EcrPrivatJsonAcquiring::InquireLastOutcome() {
    try { return drv_.InquireLastOutcome(); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка InquireLastOutcome: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

std::optional<AcquiringReply> EcrPrivatJsonAcquiring::InquireOutcomeOf(std::uint64_t generation) {
    try { return drv_.InquireOutcomeOf(generation); }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, std::string("Помилка InquireOutcomeOf: ") + e.what());
        return ResultEnvelope::Fail("EXCEPTION", e.what());
    }
}

void EcrPrivatJsonAcquiring::SetRequestId(const std::string& id, bool repeated) { drv_.SetRequestId(id, repeated); }
