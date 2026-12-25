#include "../core/pch.h"
#include "FacadeHidingRules.h"

using Hiding::Condition;
using Hiding::Entry;
using Hiding::Place;
using Hiding::Rule;

namespace FacadeHiding {
namespace {

// Поле, аргумент чи метод, яких тут немає, приховані. Імена - англійські імена методів і параметрів (ParamSpec);
// у методу без ParamSpec параметр - його номер.
using Entries = std::vector<Entry>;

Rule Version() {   // до 12 цифр разом: номер картки в шаблон не вміщається
    return Rule::Pattern("[0-9]{1,2}\\.[0-9]{1,3}(\\.[0-9]{1,3}(\\.[0-9]{1,4})?)?");
}

/// Методи, однакові в БПО-фасадів і в паспорта ПРРО.
void System(Entries& out) {
    out.push_back({ "GetInterfaceRevision", Place::Result, "", Rule::Integer() });
    out.push_back({ "GetVersionNumber", Place::Result, "", Version() });
    out.push_back({ "GetParameters", Place::Out, "DriverParameters", Rule::Data() });       // статична форма
    out.push_back({ "GetAdditionalActions", Place::Out, "Actions", Rule::Data() });
    out.push_back({ "GetLastError", Place::Result, "", Rule::Integer() });
    out.push_back({ "GetLastError", Place::Out, "ErrorDescription", Rule::Data() });        // текст - у error того ret
}

/// XML паспорта драйвера в OUT ПолучитьОписание. Назву, опис і тип клас складає сам.
void Passport(Entries& out, const std::string& name, const std::string& description, const std::string& type) {
    const auto add = [&](const std::string& attribute, const Rule& rule) {
        out.push_back({ "GetDescription", Place::Out, "DriverDescription.DriverDescription.@" + attribute, rule });
    };
    out.push_back({ "GetDescription", Place::Out, "DriverDescription", Rule::XmlText() });
    add("Name", Rule::Words({ name }));
    add("Description", Rule::Words({ description }));
    add("EquipmentType", Rule::Words({ type }));
    for (const char* flag : { "IntegrationComponent", "MainDriverInstalled", "IsEmulator", "LocalizationSupported",
                              "LogIsEnabled" })
        add(flag, Rule::Flag());
    add("DriverVersion", Version());
    add("IntegrationComponentVersion", Version());
    add("LogPath", Rule::Path());
}

Hiding::Table BuildLabelPrinter() {
    Entries rules;
    Passport(rules, "Драйвер принтера этикеток (SimplyAddinConnect)",
             "Друк етикеток на ZPL-принтер через spooler-RAW або TCP:9100", "LabelPrinter");

    // ---- Параметри форми налаштувань ----
    const auto setting = [&](const char* name, const Rule& rule) {
        rules.push_back({ std::string("SetParameter/") + name, Place::Args, "Value", rule });
    };
    setting("TransportKind", Rule::Words({ "spooler", "tcp", "Spooler", "Tcp", "SPOOLER", "TCP" }));
    setting("PrinterName", Hiding::Device::PrintQueue());
    setting("Host", Hiding::Device::Address());
    for (const char* name : { "Port", "DotsPerMm", "Darkness", "Speed" }) setting(name, Rule::Integer());
    setting("LabelWidthMm", Rule::Decimal());
    setting("LabelHeightMm", Rule::Decimal());

    // ---- Друк ----
    rules.push_back({ "InitializePrinter", Place::Args, "DeviceID", Hiding::Device::Address() });
    rules.push_back({ "PrintLabels", Place::Args, "DeviceID", Hiding::Device::Address() });
    rules.push_back({ "PrintLabels", Place::Args, "PackageStatus", Rule::Words({ "first", "regular", "last" }) });
    rules.push_back({ "PrintLabels", Place::Args, "LabelsTable", Rule::XmlText() });

    // Розмітка, розміри й кількості видно; тексти, штрихкоди, картинки й дані користувача - позначки. Правило має
    // лише атрибут, який LabelXml.cpp читає з цього елемента.
    const std::string formatting = "LabelsTable.Data.Formatting";
    const auto field = [&](const std::string& path, const Rule& rule) {
        rules.push_back({ "PrintLabels", Place::Args, path, rule });
    };
    const Rule& fieldName = Hiding::FieldName();
    const Rule border = Rule::Pattern("((None|none|Left|Top|Right|Bottom)[, ]{0,2}){1,4}");
    const auto geometry = [&](const std::string& at) {
        for (const char* size : { "Left", "Top", "Width", "Height" }) field(at + size, Rule::Decimal());
        field(at + "Orientation", Rule::Integer());
    };
    const auto frame = [&](const std::string& at) {
        field(at + "Border", border);
        field(at + "BorderWidth", Rule::Integer());
        field(at + "BorderStyle", Rule::Words({ "None", "Solid" }));
    };
    field(formatting + ".@Width", Rule::Decimal());
    field(formatting + ".@Height", Rule::Decimal());
    for (const char* element : { "Text", "Barcode", "Image", "UserData" }) {
        const std::string at = formatting + "." + element + ".@";
        field(at + "FieldName", fieldName);
        field(at + "Static", Rule::Flag());
        field(at + "Value", Rule::Data());
    }
    const std::string text = formatting + ".Text.@";
    geometry(text);
    frame(text);
    field(text + "FontName", Rule::Pattern("[A-Za-z]+([ -][A-Za-z]+){0,5}( ?[0-9]{1,2})?"));
    field(text + "FontSize", Rule::Integer());
    field(text + "FontStyle", Rule::Pattern("((Regular|Bold|Italic|Underline|StrikeOut)[, ]{0,2}){1,4}"));
    field(text + "Align", Rule::Words({ "Left", "Center", "Right" }));           // значення, які знає LabelRaster
    field(text + "VAlign", Rule::Words({ "Top", "Center", "Bottom" }));
    field(text + "Multiline", Rule::Flag());
    const std::string barcode = formatting + ".Barcode.@";
    geometry(barcode);
    field(barcode + "FontSize", Rule::Integer());
    field(barcode + "Type", Rule::Words({                                       // типи, які знає BarcodeZpl
        "EAN13", "EAN8", "Code128", "EAN128", "Code39", "Code93", "ITF14", "QRCode", "DataMatrix", "PDF417",
        "GS1DataBarExpandedStacked" }));
    field(barcode + "PrintHRI", Rule::Flag());
    field(barcode + "CheckSymbol", Rule::Flag());
    field(barcode + "ValueBase64", Rule::Data());
    const std::string image = formatting + ".Image.@";
    geometry(image);
    frame(image);
    field("LabelsTable.Data.Labels.Label.@Quantity", Rule::Integer());
    field("LabelsTable.Data.Labels.Label.Record.@FieldName", fieldName);
    field("LabelsTable.Data.Labels.Label.Record.@Value", Rule::Data());

    return BpoTable({ "TransportKind", "PrinterName", "Host", "Port", "DotsPerMm", "Darkness", "Speed",
                      "LabelWidthMm", "LabelHeightMm" }, std::move(rules));
}

/// ИтогОперацииJSON: поля AcquiringFacadeBase SummaryJson і ключі diagnostic, які ставлять фасад і драйвери.
void Summary(Entries& out) {
    const auto add = [&](const std::string& path, const Rule& rule, Condition when = {}) {
        out.push_back({ "OperationSummaryJSON", Place::Result, path, rule, std::move(when) });
    };
    const Rule code = Rule::Pattern("[A-Z][A-Z_]{1,30}|-?[0-9]{1,4}");
    const Rule number = Rule::Number(100);
    add("", Rule::JsonText());
    add("status", Rule::Words({ "found", "unknown_request", "error" }));
    add("requestId", number);
    add("verdict", Rule::Words({ "approved", "rejected", "pending", "review" }));
    add("operation", Rule::Words({ "sale", "refund", "void" }));
    add("requestedAmount", Rule::Decimal());
    add("amount", Rule::Decimal());
    add("description", Rule::Words({ "Не передано ИдентификаторЗапроса", "Внутрішній збій компоненти, підсумку операції немає" }),
        Condition::Is("status", { "error" }));
    // Текст тут уже без позначок Foreign: де в нього міг потрапити виняток чи значення від 1С, каже категорія.
    add("description", Rule::Words({ "Обладнання не підключено", "Термінал не підключено",
                                     "Немає зв'язку з терміналом. Команду не надіслано" }),
        Condition::Is("diagnostic.category", { "NOT_CONNECTED" }));
    add("description", Rule::DeviceText(1000), Condition::Not("diagnostic.category", { "EXCEPTION" }));
    for (const char* name : { "rrn", "approvalCode", "invoiceNumber", "terminalId", "merchantId" }) add(name, number);
    add("pan", Rule::Pan({ "*" }));
    add("dateTime", Rule::Pattern("[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}"));
    add("receiptText", Rule::Data());                    // видно, чи порожні
    add("reference", Rule::Secret());

    for (const char* name : { "category", "code", "factsCode", "cancelCode" }) add(std::string("diagnostic.") + name, code);
    add("diagnostic.deviceCode", Rule::Pattern("[A-Z]?[0-9]{1,4}"));
    add("diagnostic.reason", Rule::Pattern("[A-Z][A-Z_]{1,30}"));
    add("diagnostic.merchantCheck", Rule::Words({ "match", "mismatch", "unknown" }));
    for (const std::string at : { "diagnostic.receipt.", "diagnostic.reversed." })
        for (const char* name : { "responseCode", "amount", "txnType", "rrn", "invoiceNumber", "date", "time" }) add(at + name, number);
}

/// Спільне обох банків: платіжні команди обох ревізій, методи стандарту й можливості термінала.
Hiding::Table BuildAcquiring(const std::string& name, const std::string& description, std::vector<std::string> settings,
                             Entries rules) {
    const Rule& address = Hiding::Device::Address();
    const auto add = [&](const char* method, Place place, const char* path, const Rule& rule) {
        rules.push_back({ method, place, path, rule });
    };
    Passport(rules, name, description, "POSTerminal");
    add("SetParameter/VoidAsRefund", Place::Args, "Value", Rule::Flag());
    settings.push_back("VoidAsRefund");

    for (const char* method : { "PayByPaymentCard", "ReturnPaymentByPaymentCard", "CancelPaymentByPaymentCard",
                                "PayByPaymentCardWithCashWithdrawal" })
        for (const Place place : { Place::Args, Place::Out }) {
            add(method, place, "DeviceID", address);
            for (const char* sum : { "Amount", "OriginalAmount", "CashAmount" }) add(method, place, sum, Rule::Decimal());
            for (const char* number : { "MerchantID", "ReceiptNumber", "RRN", "AuthCode" }) add(method, place, number, Rule::Number());
            add(method, place, "CardNumber", Rule::Pan({ "*" }));
            add(method, place, "CardQRData", Rule::Secret());
            add(method, place, "SlipText", Rule::Data());
        }
    for (const char* method : { "GetCardTransactions", "TerminalParameters", "CardDayTotals", "EmergencyCancelOperation" })
        add(method, Place::Args, "DeviceID", address);
    add("GetCardTransactions", Place::Out, "Transactions", Rule::Data());
    add("CardDayTotals", Place::Out, "SlipText", Rule::Data());

    add("TerminalParameters", Place::Out, "Parameters", Rule::XmlText());
    add("TerminalParameters", Place::Out, "Parameters.TerminalParameters.@TerminalID", Rule::Number());
    for (const char* flag : { "PrintSlipOnTerminal", "ShortSlip", "CashWithdrawal", "ElectronicCertificates", "PartialCancellation",
                              "ConsumerPresentedQR", "ListCardTransactions" })
        rules.push_back({ "TerminalParameters", Place::Out, std::string("Parameters.TerminalParameters.@") + flag, Rule::Flag() });
    add("AcquiringContractVersion", Place::Result, "", Rule::Integer());
    add("GetTerminalSerialNumber", Place::Out, "SerialNumber", Rule::Number());
    add("GetTerminalSerialNumber", Place::Out, "FirmwareVersion", Rule::DeviceText(100));

    add("SetRequestId", Place::Args, "Id", Rule::Number(100));
    add("OperationSummaryJSON", Place::Args, "Id", Rule::Number(100));
    add("SetOriginalRef", Place::Args, "JSON", Rule::JsonText());
    for (const char* number : { "JSON.rrn", "JSON.approvalCode", "JSON.invoiceNumber" })
        add("SetOriginalRef", Place::Args, number, Rule::Number());
    add("SetOriginalRef", Place::Args, "JSON.reference", Rule::Secret());
    Summary(rules);
    return BpoTable(std::move(settings), std::move(rules));
}

Hiding::Table BuildAcquiringPrivat() {
    Entries rules;
    const auto setting = [&](const char* name, const Rule& rule) {
        rules.push_back({ std::string("SetParameter/") + name, Place::Args, "Value", rule });
    };
    setting("TransportKind", Rule::Words({ "tcp", "com", "Tcp", "Com", "TCP", "COM" }));
    setting("Host", Hiding::Device::Address());
    setting("ComPort", Hiding::Device::ComPort());
    for (const char* name : { "Port", "Baud", "MerchantIndex" }) setting(name, Rule::Integer());
    return BuildAcquiring("Драйвер еквайрингового термінала (SimplyAddinConnect)",
                          "Платіжний термінал ПриватБанк, JSON-протокол, TCP/COM",
                          { "TransportKind", "Host", "Port", "ComPort", "Baud", "MerchantIndex" }, std::move(rules));
}

Hiding::Table BuildAcquiringSsi() {
    Entries rules{ { "SetParameter/Host", Place::Args, "Value", Hiding::Device::Address() },
                   { "SetParameter/Port", Place::Args, "Value", Rule::Integer() },
                   { "SetParameter/MerchantId", Place::Args, "Value", Rule::Number() } };
    return BuildAcquiring("Драйвер еквайрингового термінала SSI (SimplyAddinConnect)",
                          "Платіжний термінал із застосунком SSI, протокол SSI ECR JSON, TCP",
                          { "Host", "Port", "MerchantId" }, std::move(rules));
}

Hiding::Table BuildPrroDriverInfo() {
    const std::string name = "simplyPRRO";
    const std::string description = "Програмний реєстратор розрахункових операцій simplyConnect";
    const std::string type = "ФискальныйРегистратор";

    Entries rules;
    // Семипараметрова форма ПолучитьОписание віддає в OUT DriverDescription назву, а не XML; її видає сусідній
    // змінений параметр. Правило стоїть перед XML-правилом паспорта.
    rules.push_back({ "GetDescription", Place::Out, "DriverDescription", Rule::Words({ name }),
                      Condition::Is("EquipmentType", { type }) });
    Passport(rules, name, description, type);
    rules.push_back({ "GetDescription", Place::Out, "Description", Rule::Words({ description }) });
    rules.push_back({ "GetDescription", Place::Out, "EquipmentType", Rule::Words({ type }) });
    rules.push_back({ "GetDescription", Place::Out, "InterfaceRevision", Rule::Integer() });
    rules.push_back({ "GetDescription", Place::Out, "IntegrationComponent", Rule::Flag() });
    rules.push_back({ "GetDescription", Place::Out, "MainDriverInstalled", Rule::Flag() });
    System(rules);
    rules.push_back({ "SetParameter/DriverVersion", Place::Args, "Value", Version() });
    rules.push_back({ "*", Place::Result, "", Rule::Flag() });
    return { { { "SetParameter", "Name", { "DriverVersion" } } }, std::move(rules) };
}

Hiding::Table BuildTestComponent() {
    const Rule& port = Hiding::Device::ComPort();
    Entries rules;
    for (const char* method : { "CheckPortExists", "IsPortAvailable", "OpenPort", "ClosePort" })
        rules.push_back({ method, Place::Args, "0", port });
    rules.push_back({ "OpenPort", Place::Args, "1", Rule::Integer() });
    rules.push_back({ "GetAvailablePorts", Place::Result, "", Rule::Pattern("COM[0-9]{1,3}(,COM[0-9]{1,3}){0,40}") });
    rules.push_back({ "*", Place::Result, "", Rule::Flag() });      // текст ПолучитьТекст правила не має
    return { {}, std::move(rules) };
}

} // namespace

Hiding::Table BpoTable(std::vector<std::string> settings, Entries own) {
    // УстановитьПараметр - один запис MethodByArgument на таблицю: другий закрив би всі параметри класу.
    settings.insert(settings.end(), { "EquipmentType", "LogPath", "LogLevel" });
    Hiding::Table table{ { { "SetParameter", "Name", std::move(settings) } }, std::move(own) };
    Entries& rules = table.entries;
    System(rules);
    rules.push_back({ "SetParameter/EquipmentType", Place::Args, "Value",
                      Rule::Words({ "ПринтерЭтикеток", "LabelPrinter", "ЭквайринговыйТерминал" }) });
    rules.push_back({ "SetParameter/LogPath", Place::Args, "Value", Rule::Path() });
    rules.push_back({ "SetParameter/LogLevel", Place::Args, "Value", Hiding::LogLevel() });
    rules.push_back({ "Connect", Place::Args, "DeviceID", Hiding::Device::Address() });   // журнал відкрив сам виклик
    rules.push_back({ "Connect", Place::Out, "DeviceID", Hiding::Device::Address() });
    rules.push_back({ "Disconnect", Place::Args, "DeviceID", Hiding::Device::Address() });
    rules.push_back({ "EquipmentTest", Place::Out, "TestResult", Rule::Data() });
    rules.push_back({ "EquipmentTest", Place::Out, "DemoMode", Rule::Flag() });
    rules.push_back({ "*", Place::Result, "", Rule::Flag() });
    return table;
}

const Hiding::Table& LabelPrinter() {
    static const Hiding::Table table = BuildLabelPrinter();
    return table;
}

const Hiding::Table& AcquiringPrivat() {
    static const Hiding::Table table = BuildAcquiringPrivat();
    return table;
}

const Hiding::Table& AcquiringSsi() {
    static const Hiding::Table table = BuildAcquiringSsi();
    return table;
}

const Hiding::Table& PrroDriverInfo() {
    static const Hiding::Table table = BuildPrroDriverInfo();
    return table;
}

const Hiding::Table& TestComponent() {
    static const Hiding::Table table = BuildTestComponent();
    return table;
}

} // namespace FacadeHiding
