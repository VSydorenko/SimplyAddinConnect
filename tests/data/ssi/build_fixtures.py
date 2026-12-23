"""Очищені фікстури SSI JSON із сирого польового запису (спека SSI §6.3, ADR-0019).

    python tests/data/ssi/build_fixtures.py <тека сирого запису> <файл приватних значень>

Сирий запис у репозиторій не входить. Правило - ПЕРЕЛІК ДОЗВОЛЕНОГО: лише події tx/rx і ключі з ALLOW;
усе інше відкидається. Значення, що ідентифікують клієнта, замінюються нейтральними, однаковими в усіх файлах.
Наприкінці вивід перевіряється на приватні значення; збіг - нічого не записується.
"""
import glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SCENARIOS = {  # крок польового запису -> файл фікстури
    "001": "read_only", "003": "idle_close", "004": "bad_requests", "008": "purchase_rejected", "009": "card_timeout",
    "010": "interrupt", "011": "cancel_on_terminal", "012": "busy", "013": "drop_waiting_card", "016": "purchase_ok",
    "018": "duplicate_uid", "019": "void_ok_and_rejected", "021": "purchase_ok_guid", "023": "refund_by_rrn_rejected",
    "024": "refund_by_auth_ok", "026": "drop_after_send", "027": "drop_in_bank_exchange", "028": "crash_in_bank_exchange",
    "029": "recover_after_crash", "030": "no_internet", "035": "find_by_uid", "036": "echo_overwrites", "042": "x_report",
}
RESULT = ("date time originalTrnName transactionResult responseCode transAmount authCode rrn invoiceNum transactionUid "
          "merchantId terminalId pan posEntryMode errorDetails").split()
ALLOW = {
    "GetLastResult": RESULT, "GetResultByUid": RESULT, "GetLastReceipt": ["receipt"],
    "GetMerchantList": ["merchantCount", "merchantList"], "GetMerchantListDetailed": ["merchantCount", "merchantList"],
    "GetTerminalInfo": ["terminalModel", "terminalSerialNumber", "currentApp"],
    "GetLastReport": ["originalTrnName", "isBatchEmpty", "transactionResult", "batchNumber", "transactions"]
        + ["total%s%s" % (a, b) for a in ("Sale", "Refund", "Void", "Cash", "Payment", "FinAuth") for b in ("Count", "Amount")],
    "GetLastReportReceipt": ["receipt"],
}
TOP = ["method", "error", "errorCode", "errorDescription", "status", "params"]
TXN = "date time originalTrnName transactionResult responseCode transAmount authCode rrn invoiceNum transactionEcrUid merchantId pan posEntryMode".split()

seen = {}


def neutral(kind, v, fmt):
    if not v or v == "*":
        return v
    d = seen.setdefault(kind, {})
    return d.setdefault(v, fmt % (len(d) + 1))


def value(k, v):
    if not isinstance(v, str):
        return v
    if k == "merchantId": return neutral("mer", v, "MERCHANT%07d")
    if k == "terminalId": return neutral("term", v, "TERM%04d")
    if k == "rrn": return neutral("rrn", v, "9000000000%02d")
    if k == "authCode": return neutral("auth", v, "A000%02d")
    if k == "invoiceNum": return neutral("inv", v, "0001%02d")
    if k in ("transactionUid", "transactionEcrUid"):
        return neutral("uid", v, "00000000-0000-4000-8000-0000000000%02d" if len(v) == 36 else "uid-%012d")
    if k == "pan": return neutral("pan", v, "400000******%04d")
    if k == "terminalSerialNumber": return neutral("sn", v, "SN%08d")
    return v


def pick(d, keys):
    return {k: value(k, d[k]) for k in d if k in keys}


NAMES = {"merchantName": "ТЕСТОВИЙ МЕРЧАНТ", "merchantAddress1": "МІСТО", "merchantAddress2": "ВУЛИЦЯ, 1",
         "merchantAddress3": "example.com", "merchantAddress4": "ЄДРПОУ: 00000000"}


def receipt(text):
    if not text:
        return text
    out = []
    for it in json.loads(text):
        it = dict(it)
        if it["type"] == "DynamicImageItem":
            it["data"] = "89504e47"                       # логотип прибрано, сам елемент лишено
        info = it.get("infoType", "")
        for f in ("text", "data"):
            if f in it and it["type"] == "TextItem":
                s = NAMES.get(info, it[f])
                for kind in seen.values():                # номери вже замінено в результаті тієї ж операції
                    for a, b in kind.items():
                        s = s.replace(a, b)
                it[f] = s
        out.append({k: it[k] for k in it if k in ("type", "text", "data", "alignAttribute", "infoType", "sizeAttribute", "weightAttribute")})
    return json.dumps(out, ensure_ascii=False, separators=(",", ":"))


def params(label, p):
    r = pick(p, ALLOW.get(label, ["errorDetails", "details"]))
    if "receipt" in r: r["receipt"] = receipt(r["receipt"])
    if "currentApp" in r: r["currentApp"] = pick(r["currentApp"], ["name", "versionName"])
    if "merchantList" in r:
        r["merchantList"] = [value("merchantId", m) if isinstance(m, str)
                             else dict(pick(m, ["merchantId", "terminalId"]), merchantName="ТЕСТОВИЙ МЕРЧАНТ") for m in r["merchantList"]]
    if "transactions" in r: r["transactions"] = [pick(t, TXN) for t in r["transactions"]]
    return r


def frame(data):
    x = 0
    for b in data: x ^= b
    return (b"\x02\x66\x01" + len(data).to_bytes(2, "big") + data + bytes([x])).hex()


def dump(o): return json.dumps(o, ensure_ascii=False, separators=(",", ":"))


def convert(path):
    steps, req = [], None
    for line in open(path, encoding="utf-8"):
        e = json.loads(line)
        if e["ev"] in ("connect", "close"):
            steps.append({"ev": e["ev"], "t": e["t"]})
        elif e["ev"] == "tx":
            raw = bytes.fromhex(e["hex"])
            s = {"ev": "tx", "t": e["t"]}
            try:
                q = json.loads(raw[5:-1]); same = dump(q)
                if "params" in q: q["params"] = {k: value(k, v) for k, v in q["params"].items()}
                s["json"] = q
                # Кадр без приватних значень лишається байт у байт: для хибних запитів це і є предмет сценарію.
                s["hex"] = e["hex"] if dump(q) == same else frame(dump(q).encode())
            except ValueError:
                s["hex"] = e["hex"]
            req = s; steps.append(s)
        elif e["ev"] == "rx":
            if e.get("state") != "frame":
                steps.append({"ev": "rx", "t": e["t"], "state": e["state"]}); continue
            b = json.loads(e["body"]); r = {k: b[k] for k in b if k in TOP}
            if "params" in r: r["params"] = params(b["method"] if b["method"] != "unknown" else "", r["params"])
            verbatim = dump(r) == e["body"]
            s = {"ev": "rx", "t": e["t"], "verbatim": verbatim, "json": r}
            data = dump(r).encode()
            if verbatim: assert frame(data)[-2:] == e["lrc"], path      # LRC, порахований ТЕРМІНАЛОМ
            if len(data) < 1500: s["hex"] = frame(data)
            prev = [x for x in steps[-4:] if x["ev"] == "rx"]
            if b["method"] == "GetStatus" and prev and prev[-1].get("json") == r and steps[-2]["ev"] == "rx":
                steps.pop(); prev[-1]["repeat"] = prev[-1].get("repeat", 1) + 1; continue
            steps.append(s)
    return steps


def main(src, private):
    out = {}
    files = sorted(glob.glob(os.path.join(src, "[0-9][0-9][0-9]-*.jsonl")))
    for f in files:                                       # спершу зібрати всі заміни
        name = SCENARIOS.get(os.path.basename(f)[:3])
        if name: convert(f)
    for f in files:
        name = SCENARIOS.get(os.path.basename(f)[:3])
        if name:
            steps = convert(f)
            out[name] = '{"derived":"похідне від польового запису 2026-12-18, значення клієнта замінено","source":"field","steps":[\n' \
                + ",\n".join(dump(s) for s in steps) + "\n]}\n"
    tokens = [t for t in open(private, encoding="utf-8").read().split("\n") if t]
    assert tokens, "порожній перелік приватних значень"
    def leaks(text):
        # Маска PAN і номер можуть стояти і в тексті, і в hex-кадрі.
        plain = text + "".join(bytes.fromhex(h).decode("utf-8", "replace") for h in re.findall(r'"hex":"([0-9a-f]+)"', text))
        return [t for t in tokens if (re.search(r"(?<!\d)%s(?!\d)" % re.escape(t), plain) if t.isdigit() else t in plain)]
    assert leaks('{"hex":"%s"}' % tokens[-1].encode().hex()) == [tokens[-1]] or tokens[-1] in leaks(tokens[-1]), "перевірка витоку не працює"
    bad = {n: len(leaks(t)) for n, t in out.items() if leaks(t)}
    if bad: sys.exit("ВИТІК, нічого не записано: %s" % bad)
    for n, t in out.items():
        open(os.path.join(HERE, n + ".json"), "w", encoding="utf-8", newline="\n").write(t)
    print("фікстур:", len(out))


if __name__ == "__main__":
    main(*sys.argv[1:3])
