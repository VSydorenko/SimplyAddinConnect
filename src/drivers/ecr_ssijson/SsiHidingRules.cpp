#include "../../core/pch.h"
#include "SsiHidingRules.h"

using Hiding::Entry;
using Hiding::Place;
using Hiding::Rule;

namespace {

// Поле, якого тут немає, приховане. Поле, відкрите в scripts/live_run/rules_ssi.py, мусить бути відкрите й тут:
// scripts/check-hiding-cases.py звіряє обидва боки за прикладами.
Hiding::Table Build() {
    std::vector<Entry> rules;
    const auto add = [&](const std::string& path, const Rule& rule) { rules.push_back({ "*", Place::Frame, path, rule }); };
    const auto fields = [&](const std::string& at, std::initializer_list<const char*> names, const Rule& rule) {
        for (const char* name : names) add(at + "." + name, rule);
    };
    const Rule method = Rule::Words({ "PingDevice", "GetStatus", "GetTerminalInfo", "GetMerchantList", "GetMerchantListDetailed",
                                      "GetMultiPosBankListDetailed", "GetLastResult", "GetLastReceipt", "GetResultByUid",
                                      "GetLastReport", "GetLastReportReceipt", "Interrupt", "Echo", "XReport", "ZReport",
                                      "Purchase", "Void", "Refund", "ProbeUnknownMethod", "unknown" });

    add("", Rule::JsonText());
    add("method", method);
    add("error", Rule::Flag());
    add("errorCode", Rule::Pattern("E[0-9]{2}"));
    add("status", Rule::Pattern("S[0-9]{2}"));
    add("errorDescription", Rule::DeviceText());

    // ---- Операція: результат і рядок детального звіту мають ті самі поля ----
    const std::string word = "(APPROVED|DECLINED|ONLINE|OFFLINE|CANCELLED|FAILED|CONNECTION|TIMEOUT|TRY|AGAIN|ERROR|BLOCKED|"
                             "INSUFFICIENT|FUNDS|UNSUPPORTED|PARTIAL|CARD|HOST)";
    for (const std::string at : { "params", "params.transactions" }) {
        fields(at, { "originalTrnName", "ecrMethodName", "method" }, method);
        fields(at, { "transactionResult" }, Rule::Pattern(word + "([_-]" + word + "){0,5}"));
        fields(at, { "responseCode", "processingCode", "transCurrency" }, Rule::Integer());
        fields(at, { "transAmount", "grossAmount" }, Rule::Decimal());
        fields(at, { "merchantId", "terminalId", "rrn", "invoiceNum", "authCode", "transactionUid", "transactionEcrUid", "stan",
                     "batchNumber", "mcc" }, Rule::Number());
        fields(at, { "pan" }, Rule::Pan({ "*" }));
        fields(at, { "date" }, Rule::Pattern("[0-9]{2}[./][0-9]{2}[./][0-9]{4}"));
        fields(at, { "time" }, Rule::Pattern("[0-9]{2}:[0-9]{2}(:[0-9]{2})?"));
        fields(at, { "posEntryMode" }, Rule::Words({ "CONTACTLESS", "CHIP", "ICC", "SWIPE", "MAGSTRIPE", "MANUAL", "FALLBACK" }));
        fields(at, { "binName" }, Rule::Words({ "VISA", "MASTERCARD", "MAESTRO", "PROSTIR", "ПРОСТІР", "AMEX", "UNIONPAY" }));
        fields(at, { "manualEntry", "parEnabled" }, Rule::Flag());
        fields(at, { "errorDetails" }, Rule::DeviceText());
        fields(at, { "receipt" }, Rule::Data());          // видно, чи порожній
        fields(at, { "track1", "track2", "track3", "cardHolderName", "firstName", "familyName", "expiryDate", "parValue",
                     "bankName", "receiptBankName", "merchantName" }, Rule::Secret());
    }

    // ---- Відмова прийняти запит ----
    fields("params", { "errorParam" }, Rule::Words({ "invoiceNum", "transAmount", "merchantId", "authCode", "rrn",
                                                     "transactionUid", "transCurrency" }));
    fields("params", { "details" }, Rule::Pattern("actual: -?(0x)?[0-9]{1,3}, expected: -?(0x)?[0-9]{1,3}"));
    fields("params", { "busyCause" }, Rule::Pattern("(Task\\[[A-Za-z]{1,40}\\]|[A-Za-z]{1,40})@[0-9a-f]{1,8}"));

    // ---- Звіт ----
    fields("params", { "isBatchEmpty", "isDetailReport" }, Rule::Flag());
    for (const char* kind : { "Sale", "Refund", "Void", "Cash", "Payment", "FinAuth" })
        for (const char* what : { "Count", "Amount" }) add(std::string("params.total") + kind + what, Rule::Decimal());

    // ---- Мерчанти: GetMerchantList віддає рядки, решта - об'єкти ----
    rules.push_back({ "GetMerchantList", Place::Frame, "params.merchantList", Rule::Number() });
    fields("params", { "merchantCount", "bankCount" }, Rule::Integer());
    for (const std::string list : { "params.merchantList", "params.bankList" }) {
        fields(list, { "merchantId", "terminalId" }, Rule::Number());
        fields(list, { "merchantName", "bankName" }, Rule::Secret());
    }

    // ---- Термінал і його програми ----
    fields("params", { "terminalSerialNumber", "pos_sn" }, Rule::Number());
    fields("params", { "terminalModel", "model" },
           Rule::Pattern("((Verifone|Newland|PAX|Ingenico) )?[A-Z]{1,3}[0-9]{2,4}( Pro\\+?)?"));
    fields("params", { "androidVersion" }, Rule::Pattern("[0-9]{1,2}( \\([A-Z_]{1,30}\\))?"));
    fields("params", { "sdkVersion" }, Rule::Integer());
    const Rule version = Rule::Pattern(
        "[0-9]{1,2}(\\.[0-9]{1,3}){1,3}(-verifone)?|[0-9]\\.[0-9]{1,2}\\.[0-9]{1,2}\\.[0-9]{1,3}\\([0-9]{4}\\)"
        "|1A\\.1\\.10\\(202604291002 INTL\\)"
        "|V1\\.0\\.6\\.20231019 \\(H554-I-B-1A\\.0\\.2\\(202512300000\\) H554-I-P-1A\\.0\\.23\\(202604240100\\)\\)");
    for (const char* app : { "currentApp", "serviceApps", "paymentApps", "externalRegisterApps", "rom", "securityDriver" }) {
        const std::string at = std::string("params.") + app;
        fields(at, { "name" }, Rule::Words({ "Термінал", "MiniVFSystemService", "MiniVFService", "ROM", "ServiceVer" }));
        fields(at, { "packageName" }, Rule::Words({ "com.vfi.smartpos.system_service", "com.vfi.smartpos.deviceservice",
                                                    "com.paydustry.register.external" }));
        fields(at, { "versionName" }, version);
        fields(at, { "versionCode", "firstInstallTime", "lastUpdateTime" }, Rule::Integer());
    }
    // Чужі програми на терміналі - справа клієнта: видно лише, скільки їх.
    fields("params.thirdPartyApps", { "name", "packageName", "versionName", "versionCode", "firstInstallTime", "lastUpdateTime" },
           Rule::Secret());
    return { {}, std::move(rules) };
}

} // namespace

const Hiding::Table& SsiHiding::Frames() {
    static const Hiding::Table table = Build();
    return table;
}
