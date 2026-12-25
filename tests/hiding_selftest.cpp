// hiding_selftest — L0.13-харнес приховування даних журналу без 1С і без UAPKI.
// Проходить tests/data/journal/hiding-cases.json: expect.journal кожного прикладу. Інший файл - першим аргументом.
// УВАГА: pch.h тут НЕ підключається (правило tests/).
#include "../src/components/FacadeHidingRules.h"
#include "../src/drivers/ecr_privatjson/EcrPrivatHidingRules.h"
#include "../src/drivers/ecr_ssijson/SsiHidingRules.h"
#include "../src/platform/HidingRules.h"
#include "../src/helpers/UAPKIConnect/UapkiHidingRules.h"
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using Hiding::Condition;
using Hiding::Json;
using Hiding::Place;
using Hiding::Rule;
using Hiding::Table;

static int g_failed = 0;
#define CHECK(cond, name) do { \
    if (cond) { std::printf("[PASS] %s\n", name); } \
    else { std::printf("[FAIL] %s\n", name); ++g_failed; } \
} while (0)

static void Fail(const std::string& text) { std::printf("[FAIL] %s\n", text.c_str()); ++g_failed; }

/// Мала таблиця: кожна можливість рушія, назви й методи вигадані за виглядом справжніх.
static const Table& TestTable() {
    static const Table table = {
        { { "Call", "Method", { "SIGN", "OPEN", "VERIFY" } },
          { "SetParameter", "Name", { "LogPath", "Port" } } },
        {
            { "Call/SIGN", Place::Args, "Params", Rule::JsonOrPairs() },
            { "Call/SIGN", Place::Args, "Params.signParams.signatureFormat", Rule::Words({ "CAdES-BES", "CAdES-T" }) },
            { "Call/SIGN", Place::Args, "Params.signParams.signAlgo", Rule::Pattern("[0-9]+(\\.[0-9]+){3,12}") },
            { "Call/SIGN", Place::Args, "Params.signParams.includeTime", Rule::Flag() },
            { "Call/SIGN", Place::Args, "Params.dataTbs.isDigest", Rule::Flag() },
            { "Call/SIGN", Place::Args, "Params.dataTbs.bytes", Rule::Base64(), Condition::Is("isDigest", { "true" }) },
            { "Call/SIGN", Place::Args, "Params.dataTbs.bytes", Rule::Document() },
            { "Call/OPEN", Place::Args, "Params", Rule::JsonOrPairs() },
            { "Call/OPEN", Place::Args, "Params.password", Rule::Secret() },
            { "Call/OPEN", Place::Args, "Params.storage", Rule::Path({ "file://memory" }) },
            { "Call/OPEN", Place::Args, "Params.openParams.bytes", Rule::Base64() },
            { "Call/*", Place::Result, "", Rule::JsonText() },
            { "Call/*", Place::Result, "errorCode", Rule::Integer() },
            { "Call/*", Place::Result, "error", Rule::ErrorCode({ "Invalid JSON parameters" }) },
            { "Call/VERIFY", Place::Result, "result.serialNumber", Rule::Number() },
            { "Call/VERIFY", Place::Result, "result.subject.country", Rule::Words({ "UA" }) },

            { "SetParameter/LogPath", Place::Args, "Value", Rule::Path() },
            { "SetParameter/Port", Place::Args, "Value", Rule::Integer() },

            { "Summary", Place::Result, "", Rule::JsonText() },
            { "Summary", Place::Result, "code", Rule::Words({ "OK", "TERMINAL_ERROR", "EXCEPTION" }) },
            { "Summary", Place::Result, "description", Rule::DeviceText(1000), Condition::Not("code", { "EXCEPTION" }) },
            { "Summary", Place::Result, "amount", Rule::Decimal() },
            { "Summary", Place::Result, "reference", Rule::Secret() },
            { "Summary", Place::Out, "ReceiptNumber", Rule::Number() },

            { "Print", Place::Args, "Labels", Rule::XmlText() },
            { "Print", Place::Args, "Labels.Data.Formatting.@Width", Rule::Decimal() },
            { "Print", Place::Args, "Labels.Data.Formatting.Text.@FieldName", Rule::Pattern("[A-Za-z]{1,40}") },
            { "Print", Place::Args, "Labels.Data.Formatting.Text.@Value", Rule::Data() },
            { "Print", Place::Args, "Labels.Data.Labels.Label.@Quantity", Rule::Integer() },
            { "Print", Place::Args, "Labels.Data.Labels.Label.Record.@Value", Rule::Data() },

            { "*", Place::Frame, "", Rule::JsonText() },
            { "*", Place::Frame, "method", Rule::Words({ "Purchase", "Void" }) },
            { "*", Place::Frame, "params.pan", Rule::Pan() },
            { "*", Place::Frame, "params.rrn", Rule::Number() },
            { "*", Place::Frame, "params.steps", Rule::Integer() },
            { "*", Place::Frame, "params.track2", Rule::Secret() },
            { "*", Place::Frame, "params.cardHolderName", Rule::Secret() },
            { "*", Place::Frame, "errorDescription", Rule::DeviceText() },
        }
    };
    return table;
}

static Json HideText(const std::string& text) {
    const std::string clean = Hiding::CleanDeviceText(text);
    return clean.empty() ? Hiding::Marker(text) : Json(clean);
}

static std::string Str(const Json& one, const char* key) { return one.contains(key) && one[key].is_string() ? one[key].get<std::string>() : ""; }

/// Те, що пише журнал. false - таблиця чи місце невідомі.
static bool Run(const Json& one, Json& out) {
    static const Table empty;
    static const std::map<std::string, const Table*> tables = {
        { "test", &TestTable() }, { "empty", &empty }, { "uapki", &UapkiHiding::Rules() },
        { "label", &FacadeHiding::LabelPrinter() }, { "prro", &FacadeHiding::PrroDriverInfo() },
        { "testcomponent", &FacadeHiding::TestComponent() },
        { "acqprivat", &FacadeHiding::AcquiringPrivat() }, { "acqssi", &FacadeHiding::AcquiringSsi() },
        { "privat", &EcrPrivatHiding::Frames() }, { "ssi", &SsiHiding::Frames() } };
    static const std::map<std::string, Place> places = {
        { "args", Place::Args }, { "result", Place::Result }, { "out", Place::Out }, { "frame", Place::Frame } };
    const std::string table = Str(one, "table"), at = Str(one, "at");
    const Json& input = one["input"];
    if (table == "text" && at == "text" && input.is_string()) { out = HideText(input.get<std::string>()); return true; }
    if (table == "zpl" && at == "frame" && input.is_string()) { out = Hiding::HideZpl(input.get<std::string>()); return true; }
    const auto rules = tables.find(table);
    const auto place = places.find(at);
    if (rules == tables.end() || place == places.end()) return false;
    out = Hiding::Hide(*rules->second, Str(one, "method"), place->second, input);
    return true;
}

static void RunCases(const char* path) {
    std::ifstream in(path, std::ios::binary);
    const std::string text{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    const Json file = Json::parse(text, nullptr, false);
    if (!file.is_object() || !file.contains("cases") || !file["cases"].is_array() || file["cases"].empty()) {
        Fail(std::string("немає файла прикладів, він не JSON або cases порожній: ") + path);
        return;
    }
    size_t done = 0;
    for (const Json& one : file["cases"]) {
        const std::string name = one.is_object() ? Str(one, "name") : "";
        const auto expect = one.is_object() ? one.find("expect") : one.end();
        if (name.empty() || !one.contains("input") || expect == one.end() || !expect->contains("journal")) {
            Fail("приклад без name, input чи expect.journal: " + name);
            continue;
        }
        bool known = true;
        for (const auto& [level, value] : expect->items()) known = known && (level == "journal" || level == "git");
        Json got;
        if (!known) { Fail(name + ": невідомий ключ expect"); continue; }
        if (!Run(one, got)) { Fail(name + ": невідомі table чи at"); continue; }
        ++done;
        const std::string wanted = (*expect)["journal"].dump(), have = got.dump(-1, ' ', false, Json::error_handler_t::replace);
        if (wanted == have) std::printf("[PASS] %s\n", name.c_str());
        else Fail(name + "\n    чекали: " + wanted + "\n    маємо:  " + have);
    }
    std::printf("виконано %zu з %zu\n", done, file["cases"].size());
}

/// Те, чого у файлі прикладів не записати: байти й теки цієї машини.
static void RunBeyondJson() {
    const Json blob = Json::binary({ 1, 2, 3 });
    CHECK(Hiding::Hide(TestTable(), "Print", Place::Args, { { "Labels", blob } }).dump() == R"({"Labels":{"~":"bytes","len":3}})"
          && Hiding::Hide(Table{}, "Print", Place::Args, { { "Labels", blob } }).dump() == R"({"Labels":{"~":"bytes","empty":false}})",
          "BLOB - позначка bytes");

    wchar_t module[MAX_PATH] = {}, profile[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, module, MAX_PATH);
    GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    CHECK(Hiding::HidePath(std::filesystem::path(module).u8string()).dump() == R"({"~":"path","place":"module","ext":"?"})"
          && Hiding::HidePath(std::filesystem::path(profile).u8string() + "/x/../key.p12").dump()
              == R"({"~":"path","place":"profile","ext":".p12"})",
          "Шлях: поруч із DLL і профіль");
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    RunCases(argc > 1 ? argv[1] : HIDING_CASES);
    RunBeyondJson();
    std::printf("=== hiding_selftest: %s, збоїв: %d ===\n", g_failed ? "FAIL" : "OK", g_failed);
    return g_failed ? 1 : 0;
}
