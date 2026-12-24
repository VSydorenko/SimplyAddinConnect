"""Правила полів ПриватБанк JSON (docs/ECR_Privat_JSON_Protokol.md). Поля без правила ховає ядро."""
import re

from .core import Amount, BOOL, DATE, Keep, Link, Protocol, RECEIPT, Rule, SECRET, Text, TIME

METHODS = ("PingDevice ServiceMessage CheckConnection GetTerminalInfo Purchase Refund Withdrawal GetReceiptInfo "
           "Audit Verify").split()
MESSAGES = ("identify", "getLastStatMsgCode", "getLastResult", "getMaskList", "getMerchantList", "interrupt",
            "interruptTransmitted", "methodNotImplemented", "deviceBusy")
ISSUERS = ("Visa Credit", "Visa Debit", "VISA CREDIT", "VISA DEBIT", "Mastercard", "MasterCard", "Debit Mastercard",
           "MASTERCARD", "VISA", "VISA ПРИВАТ", "Maestro", "PROSTIR", "ПРОСТІР")

RULES = {
    "method": Keep(*METHODS), "msgType": Keep(*MESSAGES), "step": Keep(rx=r"\d"), "error": BOOL,
    "errorDescription": Text(
        "Операція була перервана за запитом користувача або системи.", "Transaction canceled by user",
        "Transaction is already complete", "Cannot obtain receipt: log file is empty!", "Операція неможлива",
        templates=(r"Oперація скасов\. Сума: 1\.0 UAH\. SessionId: PAXSESSION([A-Z0-9]+)-(\d+)",)),
    "code": Keep(rx=r"\d{2,4}"), "responseCode": Keep(*map(str, range(1000, 1009)), rx=r"\d{2,4}"),
    "txnType": Keep(rx=r"\d{1,2}"), "trnStatus": Keep(rx=r"\d{1,2}"), "signVerif": Keep(rx=r"\d"),
    "LastStatMsgCode": Keep(rx=r"\d{1,2}"), "LastResult": Keep(rx=r"\d{1,2}"),
    "posConditionCode": Keep(rx=r"\d\d"), "posEntryMode": Keep(rx=r"\d{3}"), "processingCode": Keep(rx=r"\d\d0000"),
    "amount": Amount("1.00", "0.00"), "discount": Amount("0.00"), "facepay": Keep("true", "false"),
    "merchantId": Keep(rx=r"\d{1,2}"),                       # індекс мерчанта, не номер
    "bankAcquirer": Keep("ПриватБанк"), "issuerName": Keep(*ISSUERS), "paymentSystem": Keep(*ISSUERS),
    "vendor": Keep("NEWLAND", "PAX", "INGENICO", "VERIFONE"), "model": Keep(rx=r"[A-Za-z]\d{3,4}"),
    "result": Keep("true", "false", "OK"),
    "adv": Rule("ad", ("ПриватБанк", "ПриватБанк.")), "adv2p": Text("Беремо i робимо!", "Беремо і робимо!"),
    "er": BOOL, "natr": Link(loose=True),
    # Номери: заміна однакова в усьому прогоні.
    "merchant": Link(), "terminalId": Link(), "rrn": Link(), "rrnExt": Link(), "invoiceNumber": Link(), "pan": Link(),
    "approvalCode": Link(loose=True), "captureReference": Link(loose=True), "#": Link(),       # "#" - маски getMaskList
    "date": DATE, "time": TIME, "receipt": RECEIPT, "hstFld63Sf89": RECEIPT, "version": Rule("version"),
    "cardExpiryDate": SECRET, "cardHolderName": SECRET, "track1": SECRET, "track2": SECRET, "subMerchant": SECRET,
}

LABELS = ("ПРИВАТБАНК", "ЄДРПОУ:", "Копія", "ОПЛАТА", "ЗАЯВКА НА ПОВЕРНЕННЯ", "ПОВЕРНЕННЯ", "СКАСУВАННЯ", "Сума:",
          "Буде зарахована на карту", "після оплати повернення", "торговою точкою", "Підпис власника картки не потрібен",
          "AID:", "Чек №", "Пакет:", "Мерчант:", "Термінал №", "Код авторизації:", "RRN:", "ПРИЙНЯТА", "ID ЗАЯВКИ:",
          "ТЕРМIНАЛ:", "АВТОРИЗАЦІЮ ВІДХИЛЕНО!")


def poll(j):
    """Стан з опитування; "" - це опитування без стану (запит); None - не опитування."""
    p = j.get("params") if isinstance(j, dict) else None
    if not isinstance(p, dict) or p.get("msgType") != "getLastStatMsgCode": return None
    return p["LastStatMsgCode"] if isinstance(p.get("LastStatMsgCode"), str) else ""


def unframe(b):
    """Дані й 0x00 у кінці; хендшейк має ще 0x00 на початку."""
    return b.strip(b"\0"), {"lead0": b[:1] == b"\0", "term0": b[-1:] == b"\0"}


# Доказ - еталон live-n950-20260829: у першому поверненні 9>3>10, у другому 9>10.
SHORT = {"3": (("9", "10"),)}

PROTOCOL = Protocol("privat", RULES, {}, METHODS, LABELS, ("merchant", "terminalId"), poll, unframe, containers=("params",),
                    short=SHORT, version=re.compile(r"\d{1,3}(?:\.\d{1,4}){1,4} ([0-9A-Za-z\-]{4,40})"))
