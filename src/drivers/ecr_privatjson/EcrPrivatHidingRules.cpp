#include "../../core/pch.h"
#include "EcrPrivatHidingRules.h"

using Hiding::Entry;
using Hiding::Place;
using Hiding::Rule;

namespace {

// Поле, якого тут немає, приховане. Поле, відкрите в scripts/live_run/rules_privat.py, мусить бути відкрите й тут:
// scripts/check-hiding-cases.py звіряє обидва боки за прикладами.
Hiding::Table Build() {
    std::vector<Entry> rules;
    const auto add = [&](const std::string& path, const Rule& rule) { rules.push_back({ "*", Place::Frame, path, rule }); };
    const auto param = [&](std::initializer_list<const char*> names, const Rule& rule) {
        for (const char* name : names) add(std::string("params.") + name, rule);
    };
    // Термінал пише суму по-різному: "1.00", "100,50", "1 000.50". Разом до 11 цифр - номер картки не вміщається.
    const Rule amount = Rule::Pattern("-?([0-9]{1,9}|[0-9]{1,3}([ ,][0-9]{3}){1,2})([.,][0-9]{1,2})?");
    const Rule issuer = Rule::Words({ "Visa Credit", "Visa Debit", "VISA CREDIT", "VISA DEBIT", "Mastercard", "MasterCard",
                                      "Debit Mastercard", "MASTERCARD", "VISA", "VISA ПРИВАТ", "Maestro", "PROSTIR",
                                      "ПРОСТІР" });

    add("", Rule::JsonText());
    add("method", Rule::Words({ "PingDevice", "ServiceMessage", "CheckConnection", "GetTerminalInfo", "Purchase", "Refund",
                                "Withdrawal", "GetReceiptInfo", "Audit", "Verify" }));
    add("step", Rule::Integer());
    add("error", Rule::Flag());
    add("errorDescription", Rule::DeviceText());

    param({ "msgType" }, Rule::Words({ "identify", "getLastStatMsgCode", "getLastResult", "getMaskList", "getMerchantList",
                                       "interrupt", "interruptTransmitted", "correctTransaction", "correctionTransmitted",
                                       "methodNotImplemented", "deviceBusy" }));
    param({ "code", "responseCode", "txnType", "trnStatus", "signVerif", "LastStatMsgCode", "LastResult",
            "posConditionCode", "posEntryMode", "processingCode" }, Rule::Integer());
    param({ "result" }, Rule::Words({ "true", "false", "OK" }));
    param({ "amount", "discount" }, amount);
    param({ "facepay" }, Rule::Flag());

    // ---- Робочі номери ----
    param({ "merchantId", "merchant", "terminalId", "rrn", "rrnExt", "invoiceNumber", "approvalCode", "captureReference" },
          Rule::Number());
    param({ "pan" }, Rule::Pan());
    for (int index = 0; index < 100; ++index) add("params." + std::to_string(index), Rule::Number(16));    // getMaskList
    param({ "date" }, Rule::Pattern("[0-9]{2}[./][0-9]{2}[./][0-9]{4}"));
    param({ "time" }, Rule::Pattern("[0-9]{2}:[0-9]{2}(:[0-9]{2})?"));

    // ---- Термінал і банк ----
    param({ "vendor" }, Rule::Words({ "NEWLAND", "PAX", "INGENICO", "VERIFONE" }));
    param({ "model" }, Rule::Pattern("[A-Za-z][0-9]{3,4}"));
    // Версія, пробіл, маска мерчанта разом із серійним номером; 13 цифр поспіль - уже не номер термінала.
    param({ "version" }, Rule::Pattern("[0-9]{1,2}(\\.[0-9]{1,3}){1,3}( (?![0-9A-Za-z-]*[0-9-]{13})[0-9A-Za-z-]{4,40})?"));
    param({ "bankAcquirer" }, Rule::Words({ "ПриватБанк" }));
    param({ "issuerName", "paymentSystem" }, issuer);
    param({ "adv" }, Rule::JsonText({ "ПриватБанк", "ПриватБанк." }));
    param({ "adv.er" }, Rule::Flag());
    param({ "adv.natr" }, Rule::Number());
    param({ "adv2p" }, Rule::Words({ "Беремо i робимо!", "Беремо і робимо!" }));

    // ---- Чек: видно, чи він порожній ----
    param({ "receipt", "hstFld63Sf89" }, Rule::Data());
    // ---- Ніколи ----
    param({ "track1", "track2", "track3", "cardExpiryDate", "cardHolderName", "subMerchant", "pinblock", "pinblockNew",
            "OTPpassword", "PhoneNumber" }, Rule::Secret());
    return { {}, std::move(rules) };
}

} // namespace

const Hiding::Table& EcrPrivatHiding::Frames() {
    static const Hiding::Table table = Build();
    return table;
}
