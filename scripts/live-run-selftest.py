#!/usr/bin/env python3
"""Самоперевірка анонімайзера й порівняння живих прогонів. Лише закомічені еталони й вигадані дані.

    python scripts/live-run-selftest.py        код 0 - усе пройдено, 1 - є збій
"""
import copy
import json
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
N950 = ROOT / "tests/data/ecr_privat/live-n950-20260829"
SSI = ROOT / "tests/data/ssi/live-20261218"
fails = 0


def check(name, ok, info=""):
    global fails
    fails += not ok
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  <<< " + info[-1500:]), flush=True)


def tool(name, *args):
    p = subprocess.run([sys.executable, str(ROOT / "scripts" / name), *map(str, args)], capture_output=True)
    return p.returncode, (p.stdout + p.stderr).decode("utf-8", "replace")


def write(d, events):
    d = pathlib.Path(d); d.mkdir(parents=True, exist_ok=True)
    (d / "run.jsonl").write_text("".join(json.dumps(e, ensure_ascii=False) + "\n" for e in events), encoding="utf-8")
    return d


def rx(events, method, n=1):
    return [e for e in events if e["ev"] == "rx" and (e.get("json") or {}).get("method") == method][n - 1]["json"]


# ---- Порівняння: еталон із навмисними змінами --------------------------------------------------------------------------
def compare_cases(tmp):
    base = [json.loads(x) for x in (N950 / "run.jsonl").read_text(encoding="utf-8").splitlines()]
    for e in (N950, SSI):
        rc, o = tool("compare-live-run.py", e, e); check("%s сам із собою: 0" % e.name, rc == 0, o)

    # Інші номери й час, ті самі зв'язки.
    text = (N950 / "run.jsonl").read_text(encoding="utf-8")
    for a, b in (("000000000001", "999900000771"), ("000000000003", "999900000994"), ("0000000001\"", "9999000017\""),
                 ("\"000001\"", "\"9Z9999\""), ("01.01.2001", "05.02.2027"), (rx(base, "Purchase")["params"]["time"], "11:45:02")):
        assert a in text, a
        text = text.replace(a, b)
    d = pathlib.Path(tmp) / "other"; d.mkdir(); (d / "run.jsonl").write_text(text, encoding="utf-8")
    rc, o = tool("compare-live-run.py", N950, d); check("інші rrn, номери, час, ті самі зв'язки: 0", rc == 0, o)

    def red(name, change, want, code=1):
        ev = copy.deepcopy(base); change(ev)
        rc, o = tool("compare-live-run.py", N950, write(pathlib.Path(tmp) / "red", ev))
        check(name, rc == code and want in o, o)

    def swap(ev):
        i = next(i for i, e in enumerate(ev) if e["ev"] == "rx" and (e.get("json") or {}).get("params", {}).get("msgType") == "interruptTransmitted")
        j = next(k for k in range(i, len(ev)) if ev[k]["ev"] == "rx" and (ev[k].get("json") or {}).get("method") == "Purchase")
        ev[i], ev[j] = ev[j], ev[i]

    red("rrn повернення не той, що в оплати: 1", lambda ev: rx(ev, "Refund")["params"].update(rrn="999999999999"), "зв'язок порушено")
    red("txnType 5 -> 2: 1", lambda ev: rx(ev, "Refund")["params"].update(txnType="2"), 'txnType: "5" -> "2"')
    red('"1.00" -> "100": 1', lambda ev: rx(ev, "Purchase")["params"].update(amount="100"), 'amount: "1.00" -> "100"')
    red("зникле поле: 1", lambda ev: rx(ev, "Purchase")["params"].pop("trnStatus"), "зникло поле trnStatus")
    red("невідоме поле: 1", lambda ev: rx(ev, "Purchase")["params"].update(novel="x"), "нове поле novel")
    red("інший тип: 1", lambda ev: rx(ev, "Purchase")["params"].update(txnType=1), "інший тип")
    red("інший порядок відповідей: 1", swap, "на своєму місці")
    red("інший порядок станів: 1", lambda ev: next(e for e in ev if e["ev"] == "rx" and e["case"] == "C1" and "tLast" in e)["json"]["params"]
        .update(LastStatMsgCode="6"), "порядок станів")

    def more(ev):
        e = next(e for e in ev if e["ev"] == "rx" and e["case"] == "C1" and "repeat" in e); e["repeat"] += 40
    def extra(code, **top):
        """Ще одне опитування після відповіді на останню оплату: порядок станів там не порівнюється, а сам стан - так."""
        def change(ev):
            e = [e for e in ev if e.get("step") == "C1#2" and "LastStatMsgCode" in ((e.get("json") or {}).get("params") or {})][-1]
            e["json"].update(top); e["json"]["params"]["LastStatMsgCode"] = code
        return change
    red("відомий стан після відповіді: 0", extra("10"), "стани після відповіді", 0)
    red("вигаданий стан після відповіді: 1", extra("99"), "стан 99, якого в еталоні немає")
    red("відомий стан з іншим вмістом: 1", extra("10", error=True), "error: false -> true")
    red("станів операції немає зовсім: 1", lambda ev: ev.__setitem__(slice(None), [e for e in ev if not (e.get("case") == "C5" and (e.get("json") or {}).get("params", {}).get("msgType") == "getLastStatMsgCode")]),
        "C5 №1: стани операції лише в еталоні: 3>9>3>10>5")
    red("більше опитувань того самого стану: 0, названо у звіті", more, "кількість опитувань стану", 0)
    red("крок без еталона: 3", lambda ev: ev.extend(dict(copy.deepcopy(e), case="C6", run=99) for e in base if e.get("run") == 1), "крок C6: немає в еталоні", 3)
    whole = lambda ev: [e.update(state="frame", json=copy.deepcopy(rx(base, "Refund"))) for e in ev if e.get("state") == "incomplete"]
    red("повний кадр проти неповного в еталоні: 3", whole, "кадр неповний", 3)
    cut = lambda ev: next(e for e in ev if e["ev"] == "rx" and (e.get("json") or {}).get("method") == "Purchase").update(state="incomplete", label="Purchase", json=None)
    red("неповний кадр у записі: 3", cut, "у записі кадр неповний", 3)
    red("пошкоджений кадр опитування: 1", lambda ev: next(e for e in ev if "tLast" in e).update(term0=False, jsonOk=False), "jsonOk кадру")
    rc, o = tool("compare-live-run.py", N950, SSI); check("інший протокол: 2", rc == 2, o)


# ---- Анонімайзер: вигаданий сирий запис -----------------------------------------------------------------------------------
NAME, RRN, MASK, SERIAL = "Вигаданенко", "771234567890", "Z9Q877X1", "ABC123456789"


def raw_run(tmp, extra=None, purchase=None, link=None, json_ok=True, polls=()):
    ev, t = [{"ev": "meta", "tool": "privat-test/1"}], 0

    def add(kind, **kw):
        nonlocal t
        t += 100
        ev.append(dict({"seq": len(ev), "t": t, "wall": "2027-02-05T11:45:%02d.000+02:00" % (t // 1000), "case": "C1", "ev": kind, "conn": 1}, **kw))

    def send(o): add("tx", label=o["method"], hex=(json.dumps(o).encode() + b"\0").hex())
    def got(o): b = json.dumps(o, ensure_ascii=False); add("rx", state="frame", len=len(b.encode()), jsonOk=json_ok, body=b)

    p = {"amount": "1.00", "rrn": RRN, "merchant": MASK, "date": "05.02.2027", "time": "11:45:09", "txnType": "1",
         "cardHolderName": "IVAN " + NAME, "receipt": "ФОП %s\nСума: 1,00\nRRN: %s" % (NAME.upper(), RRN)}
    p.update(purchase or {}); p.update(extra or {})
    if link: add("connect", **link)
    send({"method": "GetTerminalInfo", "step": 0})
    got({"method": "GetTerminalInfo", "step": 0, "params": {"version": "3.1 %s%s" % (MASK, SERIAL)}, "error": False, "errorDescription": ""})
    send({"method": "Purchase", "step": 0, "params": {"amount": "1.00"}})
    for facts in polls:
        send({"method": "ServiceMessage", "step": 0, "params": {"msgType": "getLastStatMsgCode"}})
        got({"method": "ServiceMessage", "step": 0, "params": {"msgType": "getLastStatMsgCode", "LastStatMsgCode": "9"}, "error": False, "errorDescription": ""})
        ev[-1].update(facts)
    got({"method": "Purchase", "step": 0, "params": p, "error": False, "errorDescription": ""})
    send({"method": "Refund", "step": 0, "params": {"amount": "1.00", "rrn": RRN}})
    got({"method": "Refund", "step": 0, "params": dict(p, txnType="5"), "error": False, "errorDescription": ""})
    d = pathlib.Path(tempfile.mkdtemp(dir=tmp))
    ev[0].update(t=0, wall="2027-02-05T11:45:00.000+02:00", case="C1", conn=0)
    (d / "001-C1.jsonl").write_text("".join(json.dumps(e, ensure_ascii=False) + "\n" for e in ev), encoding="utf-8")
    return d


def anonymize(raw, tmp, *args):
    out = pathlib.Path(tempfile.mkdtemp(dir=tmp)) / "out"
    rc, o = tool("anonymize-live-run.py", raw, out, *args)
    f = out / "run.jsonl"
    return rc, o, f.read_text(encoding="utf-8") if f.exists() else None


def anonymizer_cases(tmp):
    rc, o, text = anonymize(raw_run(tmp), tmp)
    low = (text or "").lower()
    check("вигаданий запис очищено", rc == 0 and text is not None, o)
    check("справжніх значень немає", not any(x.lower() in low for x in (NAME, RRN, MASK, SERIAL, "IVAN", "05.02.2027", "11:45:09")), text or o)
    ev = [json.loads(x) for x in (text or "{}").splitlines()]
    check("rrn оплати й повернення - та сама заміна", rx(ev, "Purchase")["params"]["rrn"] == rx(ev, "Refund")["params"]["rrn"] != RRN)
    check("маска в version - та сама, що merchant", rx(ev, "GetTerminalInfo")["params"]["version"].split()[1].startswith(rx(ev, "Purchase")["params"]["merchant"]))
    check("розбіжність годинників збережено", rx(ev, "Purchase")["params"]["time"] == "03:00:09", str(rx(ev, "Purchase")))

    # Незнайоме поле: ім'я, тип і довжина лишаються, значення - ні.
    rc, o, text = anonymize(raw_run(tmp, {"novel": NAME, "novelNumber": 5550123456}), tmp)
    p = rx([json.loads(x) for x in text.splitlines()], "Purchase")["params"] if text else {}
    check("незнайоме поле сховано з попередженням", rc == 0 and p.get("novel") == {"~": "str", "len": len(NAME)}
          and p.get("novelNumber") == {"~": "int", "len": 10} and "novel" in o and NAME not in text + o and "5550123456" not in text + o, o)

    # Кожен рядок - вхід, що колись проходив: (додаткові поля, що мусить зникнути). Код 0 чи 1, але не значення у виході.
    for name, extra, secret in (
            ("серійний замість версії ПЗ", {"version": "XKD556677889 Z9Q877X1"}, "XKD556677889"),
            ("номер мерчанта - ключем", {"merchants": {"Q7W588K6": {"on": True}}}, "Q7W588K6"),
            ("ім'я - ключем", {"owners": {"vydumka": "x"}}, "vydumka"),
            ("ціле число", {"novel": "5566", "responseCode": 5566}, "5566"),
            ("провідний нуль", {"novel": "0866", "responseCode": "0866"}, "0866"),
            ("останні цифри картки", {"pan": "5355********8866", "responseCode": "8866"}, "8866"),
            ("слово в моделі", {"model": "Vydumka866"}, "Vydumka"),
            ("переповнення лічильника", {"version": "3.1 ----"}, None)):
        rc, o, text = anonymize(raw_run(tmp, extra), tmp)
        check("не протікає: " + name, rc in (0, 1) and "Traceback" not in o and (not secret or secret not in (text or "")), (text or "") + o)
    rc, o, text = anonymize(raw_run(tmp, link={"port": "10.9.8.7:2000", "ms": "vydumka", "error": "Vydumka"}), tmp)
    check("не протікає: адреса й слово в події connect", rc == 0 and not any(x in text for x in ("10.9.8.7", "ydumka")), o)

    # Витік: дозволене поле, що несе справжній номер, і той самий номер усередині іншого поля.
    rc, o, text = anonymize(raw_run(tmp, {"novel": "4477"}, {"responseCode": "4477"}), tmp)
    check("приватне значення в дозволеному полі: 1, нічого не записано", rc == 1 and text is None and "4477" not in o, o)
    f = pathlib.Path(tmp) / "tokens.txt"; f.write_text("GetTerminalInfo\n", encoding="utf-8")
    rc, o, text = anonymize(raw_run(tmp), tmp, "--tokens", f)
    check("значення з додаткового переліку: 1, нічого не записано", rc == 1 and text is None, o)
    bad = pathlib.Path(tmp) / "bad"; bad.mkdir(); (bad / "001-A1.jsonl").write_text("{", encoding="utf-8")
    rc, o, text = anonymize(bad, tmp); check("битий вхід: 2", rc == 2 and text is None, o)


def recorder_fields(tmp):
    """Еталон N950 зроблено з журналу компоненти: службових полів комплекту в ньому немає."""
    rc, o = tool("compare-live-run.py", N950, raw_run(tmp))
    check("запис комплекту проти еталона з журналу: службове поле - не різниця", " кадру: " not in o and "jsonOk: службове поле" in o, o)
    rc, o = tool("compare-live-run.py", N950, raw_run(tmp, json_ok=False)); check("jsonOk:false у записі - різниця завжди", rc == 1 and "jsonOk кадру" in o, o)
    # Те саме опитування двічі, друга відповідь із пошкодженим кадром: згортання однакових не сміє її сховати.
    d = pathlib.Path(tempfile.mkdtemp(dir=tmp)); (d / "run.jsonl").write_text(anonymize(raw_run(tmp, polls=({}, {})), tmp)[2], encoding="utf-8")
    rc, o = tool("compare-live-run.py", d, raw_run(tmp, polls=({}, {}, {}))); check("ще одне таке саме опитування: 0", rc == 0, o)
    for facts, want in (({"extra": 5}, "extra кадру: 0 -> 5"), ({"skipped": 3}, "skipped кадру: 0 -> 3"), ({"jsonOk": False}, "jsonOk кадру: True -> False")):
        rc, o = tool("compare-live-run.py", d, raw_run(tmp, polls=({}, facts))); check("сирий запис, друге опитування: " + want, rc == 1 and want in o, o)
    base = [json.loads(x) for x in (SSI / "run.jsonl").read_text(encoding="utf-8").splitlines()]
    for name, change, want in (("еталон поле має, запис ні", lambda e: e.pop("jsonOk"), "jsonOk кадру: True -> None"),
                               ("зайві байти після кадру", lambda e: e.update(extra=5), "extra кадру: 0 -> 5")):
        ev = copy.deepcopy(base); change(next(e for e in ev if e["ev"] == "rx" and "jsonOk" in e))
        rc, o = tool("compare-live-run.py", SSI, write(pathlib.Path(tempfile.mkdtemp(dir=tmp)), ev)); check(name + ": різниця", rc == 1 and want in o, o)


def run_of_play(tmp):
    """Короткі стани, попередня операція й підсумки: де інший хід прогону, а де інший термінал."""
    base = [json.loads(x) for x in (SSI / "run.jsonl").read_text(encoding="utf-8").splitlines()]

    def case(name, change, code, want, no=None):
        ev = copy.deepcopy(base); ev = change(ev) or ev
        rc, o = tool("compare-live-run.py", SSI, write(pathlib.Path(tempfile.mkdtemp(dir=tmp)), ev))
        check(name, rc == code and want in o and not (no and no in o), o)

    def statuses(ev, step): return [e for e in ev if e.get("step") == step and e["ev"] == "rx" and "status" in (e.get("json") or {})]
    def without(step, status, after):
        """Відповіді зі станом status, що йдуть одразу за станом after, зникли разом зі своїм запитом."""
        def change(ev):
            st = statuses(ev, step); gone = []
            for a, b in zip(st, st[1:]):
                if b["json"]["status"] == status and (a["json"]["status"] == after or any(a is g for g in gone)): gone.append(b)
            assert gone; return [e for i, e in enumerate(ev) if not any(e is g for g in gone) and not (i + 1 < len(ev) and any(ev[i + 1] is g for g in gone))]
        return change

    case("S01 між карткою й банком не застали: 0, названо", without("C1", "S01", "S02"), 0, "C1: короткий стан")
    case("S01 після банку зник: 1", without("C1", "S01", "S04"), 1, "C1: порядок станів")
    case("S04 зник: 1", without("C1", "S04", "S01"), 1, "C1: порядок станів")
    def short(**top):
        """S01 між карткою й банком у C9: сам еталон стану S01 у цьому кроці не має, але має в інших."""
        def change(ev):
            s04 = next(i for i, e in enumerate(ev) if e.get("step") == "C9" and (e.get("json") or {}).get("status") == "S04")
            e = copy.deepcopy(next(e for e in ev if (e.get("json") or {}).get("status") == "S01"))
            e.update(run=ev[s04]["run"], case="C9", step="C9"); e["json"].update(top); ev[s04 - 1:s04 - 1] = [copy.deepcopy(ev[s04 - 1]), e]
        return change
    case("S01, якого цей крок еталона не застав: 0", short(), 0, "C9: короткий стан")
    case("той самий S01 з error:true: 1", short(error=True), 1, "C9 / стан S01 / error: false -> true")
    case("новий стан: 1", lambda ev: next(e for e in statuses(ev, "C1") if e["json"]["status"] == "S01")["json"].update(status="S03"), 1, "C1: порядок станів")
    case("без попереднього кроку: 3, результат попередньої операції - поіменно", lambda ev: [e for e in ev if e.get("case") not in ("C10", "C12", "C14")],
         3, "C11: результат попередньої операції - в еталоні C10, у записі C9", "  - C11 /")
    case("та сама попередня операція, інший результат: 1", lambda ev: [e for e in ev if e.get("step") == "C11" and (e.get("json") or {}).get("errorCode")][0]["json"].update(errorCode="E12"),
         1, "C11 / rx GetLastResult / errorCode")

    from live_run import core, rules_ssi
    def report(amounts, **totals):
        a = core.Anonymizer(rules_ssi.PROTOCOL)
        return a, a.clean(dict({"transactions": [{"originalTrnName": "Purchase", "transAmount": x} for x in amounts]}, **totals), "params")
    a, out = report(["100", "100"], totalSaleAmount="200", totalSaleCount="2", totalVoidAmount="7788")
    check("підсумок лишається, коли дорівнює сумі рядків", out["totalSaleAmount"] == "200" and out["totalSaleCount"] == "2" and out["totalVoidAmount"] == {"~": "str"}
          and any("totalVoidAmount" in k for k in a.warnings), str(out))
    a, out = report(["100", "458790"], totalSaleAmount="458890", totalSaleCount="2")
    check("чужа сума в рядку: підсумок сховано", out["totalSaleAmount"] == {"~": "str"} and "458790" not in str(out) and not a.known, str(out))


def ssi_raw(tmp, auth, **more):
    """Сирий запис SSI: оплата, uid каси - GUID із хвостом «літера й п'ять цифр»; код авторизації стає відомим лише з відповіді."""
    from live_run import rules_ssi
    pay = {"transAmount": "100", "transactionUid": "3f0c9a1e-5b7d-4e2a-9c41-0b6d2fc71538"}
    got = {"method": "Purchase", "params": dict(pay, authCode=auth, **more), "error": False, "errorCode": "", "errorDescription": ""}
    ev = [{"ev": "meta", "tool": "ssi-test/1"},
          {"ev": "tx", "hex": rules_ssi.frame(json.dumps({"method": "Purchase", "params": pay}).encode()).hex()},
          {"ev": "rx", "state": "frame", "body": json.dumps(got)}]
    ev = [dict(e, seq=i, t=100 * i, wall="2027-02-05T11:45:00.%d00+02:00" % i, case="C4", conn=1) for i, e in enumerate(ev)]
    d = pathlib.Path(tempfile.mkdtemp(dir=tmp))
    (d / "001-C4.jsonl").write_text("".join(json.dumps(e) + "\n" for e in ev), encoding="utf-8")
    return d


def replacement_clash(tmp):
    """Заміна GUID має той самий вигляд: нулі, «a» й одиниця в кінці. Її хвіст «a00001» - не справжній код «A00001» (#140)."""
    rc, o, text = anonymize(ssi_raw(tmp, "A00001"), tmp)
    ev = [json.loads(x) for x in (text or "{}").splitlines()]
    check("заміна не збігається зі справжнім значенням того самого прогону", rc == 0 and "a00001" not in text.lower()
          and ev[1]["json"]["params"]["transactionUid"] == ev[2]["json"]["params"]["transactionUid"], o + (text or ""))
    rc, o, text = anonymize(ssi_raw(tmp, "A00001", invoiceNum="4477", responseCode="4477"), tmp)
    check("поряд зі збігом заміни справжній номер у дозволеному полі: 1, названо рід", rc == 1 and text is None
          and "у результаті: 1 (номер - 1)" in o and "4477" not in o, o)
    # Той самий рід у тому самому місці, але значення справжнє: заміни тут не було.
    from live_run import core, rules_ssi
    a = core.Anonymizer(rules_ssi.PROTOCOL); a._link("A00001")
    try: a.check([core.dump({"ev": "tx", "json": {"params": {"transactionUid": "00000000-aaaa-0000-0000-000000a00001"}}})]); msg = ""
    except core.Leak as e: msg = str(e)
    check("справжній код авторизації в uid: відмова з родом, без значення", "(номер - 1)" in msg and "00001" not in msg, msg)


def wrapped_name():
    """Ім'я великими літерами, з перенесенням і латинськими двійниками кирилиці - те саме ім'я."""
    from live_run import core, rules_privat
    a = core.Anonymizer(rules_privat.PROTOCOL); a._secret(NAME)
    try: a.check([core.dump({"ev": "rx", "json": {"x": "ВИГА-  ДАHEHKO"}})]); ok = False
    except core.Leak: ok = True
    check("перенесене ім'я з латинськими літерами впізнано", ok)


if __name__ == "__main__":
    for s in (sys.stdout, sys.stderr): s.reconfigure(encoding="utf-8")
    with tempfile.TemporaryDirectory() as tmp:
        compare_cases(tmp); anonymizer_cases(tmp); recorder_fields(tmp); run_of_play(tmp); replacement_clash(tmp)
    wrapped_name()
    print("ЗБОЇВ:", fails)
    sys.exit(bool(fails))
