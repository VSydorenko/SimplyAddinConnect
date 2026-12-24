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

/// Ім'я поля макета: латиниця чи кирилиця, "_" і групи до 4 цифр, між якими є літера, тож номер не складається.
Rule FieldName() {
    const std::string letter = "(?:[A-Za-z]|\xD0.|\xD1.|\xD2.)";   // другі-треті байти UTF-8 - кирилиця
    const std::string tail = "(?:" + letter + "|_)*";
    return Rule::Pattern(letter + tail + "(?:[0-9]{1,4}_*" + letter + tail + ")*[0-9]{0,4}");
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

const std::vector<std::string>& LogLevels() {
    static const std::vector<std::string> levels = {
        "off", "error", "warn", "info", "debug", "trace", "Off", "Error", "Warn", "Info", "Debug", "Trace",
        "0", "1", "2", "3", "4", "5" };
    return levels;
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
    const Rule fieldName = FieldName();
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
    rules.push_back({ "SetParameter/LogLevel", Place::Args, "Value", Rule::Words(LogLevels()) });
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

const Hiding::Table& PrroDriverInfo() {
    static const Hiding::Table table = BuildPrroDriverInfo();
    return table;
}

const Hiding::Table& TestComponent() {
    static const Hiding::Table table = BuildTestComponent();
    return table;
}

} // namespace FacadeHiding
