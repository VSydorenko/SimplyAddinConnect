"""Правила полів SSI JSON. Поля без правила ховає ядро; нове дозволене значення дописується сюди свідомо."""
from .core import Amount, BOOL, CAUSE, DATE, Keep, Link, Protocol, RECEIPT, SECRET, Text, TIME, VARIES

METHODS = ("PingDevice GetStatus GetTerminalInfo GetMerchantList GetMerchantListDetailed GetMultiPosBankListDetailed "
           "GetLastResult GetLastReceipt GetResultByUid GetLastReport GetLastReportReceipt Interrupt Echo XReport ZReport "
           "Purchase Void Refund ProbeUnknownMethod unknown").split()
WORDS = ("APPROVED|DECLINED|ONLINE|OFFLINE|CANCELLED|FAILED|CONNECTION|TIMEOUT|TRY|AGAIN|ERROR|BLOCKED|INSUFFICIENT|FUNDS|"
         "UNSUPPORTED|PARTIAL|CARD|HOST")
SCHEMES = ("VISA", "MASTERCARD", "MAESTRO", "PROSTIR", "ПРОСТІР", "AMEX", "UNIONPAY")

RULES = {
    "method": Keep(*METHODS), "error": BOOL, "errorCode": Keep(rx=r"E\d\d"), "status": Keep(rx=r"S\d\d"),
    "errorDescription": Text(
        "Операцію не виконано", "Загальна помилка операціі", "Відсутні останні операції", "Помилка зв’язку",
        "Термінал зайнятий іншою операцією, повторіть запит пізніше", "Відсутні обов’язкові поля",
        "Версія протоколу не підтримується терміналом", "Помилка контрольної суми", "Помилка формату JSON повідомлення",
        "Невідомий метод", "Не знайдено торговця з вказаним Merchant ID", "Переривання заборонено",
        "Некоректний формат обов’язкових полів", "Дублікат операції"),
    "errorDetails": Text(
        "Операцію відмінено", "Операцію з таким UID не знайдено", "Таймаут при очікуванні платіжного засобу",
        "Таймаут з’єднання", "Номер чеку не знайдено", "A transaction with the specified transactionUId already exists."),
    "details": Keep(rx=r"actual: -?(0x)?\d{1,3}, expected: -?(0x)?\d{1,3}"),
    "errorParam": Keep("invoiceNum", "transAmount", "merchantId", "authCode", "rrn", "transactionUid", "transCurrency"),
    "originalTrnName": Keep(*METHODS), "ecrMethodName": Keep(*METHODS),
    "transactionResult": Keep(rx=r"(?:%s)(?:[_-](?:%s))*" % (WORDS, WORDS)),
    "responseCode": Keep(rx=r"\d{2,4}"), "processingCode": Keep(rx=r"\d\d0000"),
    "posEntryMode": Keep("CONTACTLESS", "CHIP", "ICC", "SWIPE", "MAGSTRIPE", "MANUAL", "FALLBACK"),
    "binName": Keep(*SCHEMES), "bankName": SECRET, "receiptBankName": SECRET,
    "transCurrency": Keep("980"), "transAmount": Amount("100", "1.00", "0"), "grossAmount": Amount("100", "0"),
    "manualEntry": BOOL, "isBatchEmpty": BOOL, "isDetailReport": BOOL, "parEnabled": Keep("true", "false"),
    "merchantCount": Keep(rx=r"\d"), "bankCount": Keep(rx=r"\d"),
    # Номери: заміна однакова в усьому прогоні.
    "merchantId": Link(), "merchantList": Link(), "terminalId": Link(), "terminalSerialNumber": Link(), "rrn": Link(),
    "invoiceNum": Link(), "pan": Link(), "authCode": Link(loose=True),
    "transactionUid": Link(loose=True), "transactionEcrUid": Link(loose=True),
    "date": DATE, "time": TIME, "receipt": RECEIPT, "busyCause": CAUSE,
    "mcc": VARIES, "batchNumber": VARIES, "stan": VARIES, "firstInstallTime": VARIES, "lastUpdateTime": VARIES,
    "cardHolderName": SECRET, "firstName": SECRET, "familyName": SECRET, "expiryDate": SECRET, "parValue": SECRET,
    "track1": SECRET, "track2": SECRET, "track3": SECRET, "merchantName": SECRET,
    # Термінал і його ПЗ.
    "terminalModel": Keep("Verifone X990 Pro+", rx=r"(?:Verifone|Newland|PAX|Ingenico) [A-Z]{1,3}\d{2,4}(?: Pro\+?)?"),
    "name": Keep("Термінал", "MiniVFSystemService", "MiniVFService", "ROM", "ServiceVer"),
    "packageName": Keep("com.vfi.smartpos.system_service", "com.vfi.smartpos.deviceservice", "com.paydustry.register.external"),
    "versionCode": Keep(rx=r"\d{1,7}"),
    "versionName": Keep("1A.1.10(202604291002 INTL)", "V1.0.6.20231019 (H554-I-B-1A.0.2(202512300000) H554-I-P-1A.0.23(202604240100))",
                        rx=r"\d{1,2}(?:\.\d{1,3}){1,4}(?:-verifone|\(\d{4}\))?"),
    "androidVersion": Keep("14 (UPSIDE_DOWN_CAKE)", rx=r"\d{1,2}"), "sdkVersion": Keep(rx=r"\d\d"),
}
RULES.update({"total%s%s" % (a, b): VARIES for a in ("Sale", "Refund", "Void", "Cash", "Payment", "FinAuth") for b in ("Count", "Amount")})
CONTAINERS = ("params", "transactions", "merchantList", "bankList", "serviceApps", "paymentApps", "externalRegisterApps",
              "thirdPartyApps", "currentApp", "rom", "securityDriver")

LABELS = ("Чек торговця", "Чек клієнта", "Термінал №", "Торговець №", "Номер картки:", "Номер чеку:", "Номер операції:",
          "Код авторизації:", "Заг. сума:", "S/N", "Версія", "ЄДРПОУ:", "Безконтактна операція", "Оплата",
          "Скасування операції", "Повернення за кодом авторизації", "Повернення", "Операцію схвалено", "ОПЕРАЦІЮ СХВАЛЕНО",
          "Таймаут з’єднання", "ТАЙМАУТ З’ЄДНАННЯ")


def poll(j):
    """Стан з опитування; "" - це опитування без стану (запит); None - не опитування."""
    if not isinstance(j, dict) or j.get("method") != "GetStatus": return None
    return j["status"] if isinstance(j.get("status"), str) else ""


def unframe(b):
    """02 66 версія довжина(2) дані LRC."""
    data = b[5:-1]
    lrc = 0
    for x in data: lrc ^= x
    return data, {"ver": b[2], "lrcOk": lrc == b[-1]}


def frame(data):
    lrc = 0
    for x in data: lrc ^= x
    return b"\x02\x66\x01" + len(data).to_bytes(2, "big") + data + bytes([lrc])


def derived(report):
    """Підсумки звіту, пораховані з його ж рядків transactions."""
    rows = report.get("transactions")
    if not isinstance(rows, list) or not all(isinstance(x, dict) and str(x.get("transAmount", "")).isdigit() for x in rows): return {}
    out = {}
    for total, method in (("Sale", "Purchase"), ("Refund", "Refund"), ("Void", "Void")):
        sums = [int(x["transAmount"]) for x in rows if x.get("originalTrnName") == method]
        out.update({"total%sCount" % total: str(len(sums)), "total%sAmount" % total: str(sum(sums))})
    return {k: v for k, v in out.items() if k in report}


# Стани, які опитування застає не завжди. Доказ - еталон live-20261218: S01 перед карткою є в B7 і C4, у C1 немає; між карткою
# й банком є в C1 і першому Cancel, у C3 і останньому Cancel немає; серед очікування картки - лише в другому Cancel.
SHORT = {"S01": ((None, "S02"), ("S02", "S04"), ("S02", "S02"))}

RECEIPT_ITEMS = (
    {"merchantName": "ТЕСТОВИЙ МЕРЧАНТ", "merchantAddress1": "МІСТО", "merchantAddress2": "ВУЛИЦЯ, 1", "merchantAddress3": "example.com",
     "merchantAddress4": "ЄДРПОУ: 00000000", "cardHolderName": " "},
    {"type": ("DynamicImageItem", "NewLinetItem", "TextItem"), "alignAttribute": ("center", "left", "right"),
     "sizeAttribute": ("large", "normal", "small"), "weightAttribute": ("bold", "normal", "xbold"),
     "infoType": ("applicationId", "applicationLabel", "bankLogo", "cardHolderName", "merchantAddress1", "merchantAddress2",
                  "merchantAddress3", "merchantAddress4", "merchantName", "pos_entry_mode", "receiptType",
                  "string:approval_code,approvalCode", "string:card_number,pan", "string:invoice_no,invoiceNumber",
                  "string:rrn_receipt,rrn", "string:serial_no_short,serialNumber,string:version,version",
                  "string:terminal_id,string:merchant_id", "string:total_amount,amount,currencySymbol",
                  "terminalIDForPrinter,merchantIDForPrinter", "tranDate,tranTime", "transactionName", "transactionResultString")},
    r"1\.00₴|A0000000031010|A0000000041010|A0000000043060|VISA CREDIT|VISA|MASTERCARD|\b\d\.\d\.\d\d\.\d{3}\b")

PROTOCOL = Protocol("ssi", RULES, {}, METHODS, LABELS, ("merchantId", "terminalId", "merchantList"), poll, unframe,
                    frame=frame, receipt_items=RECEIPT_ITEMS, containers=CONTAINERS, sealed=("thirdPartyApps",),
                    derived=derived, short=SHORT,
                    # Чиї це номери: операцію веде transactionUid каси, на неї посилаються invoiceNum, authCode і rrn.
                    money=("Purchase", "Void", "Refund", "Echo"), recall=("GetLastResult", "GetLastReceipt"), lookup="GetResultByUid",
                    uid="transactionUid", row_uid="transactionEcrUid", refs=("invoiceNum", "authCode", "rrn"))
