#!/usr/bin/env python3
"""Повний сценарій польового комплекту проти емулятора термінала. Клієнту НЕ передавати.

    python tools/check-kits.py <privat|ssi> <exe емулятора> [-v] [--keep]

Доводить: комплект проходить усі кроки, запобіжники тримають, запис придатний для anonymize-live-run.py.
Звіряє емулятор з еталоном живого прогону: різниця поза переліком KNOWN або новий пропуск у звірці - провал.
Емулятор відтворює лише те, що є в еталоні; решта його поведінки - наші припущення.
Емулятор запускається власний, на вільному порту; чужих процесів скрипт не чіпає.
"""
import concurrent.futures
import hashlib
import json
import pathlib
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT / "scripts"))
import live_run
from live_run import compare

ETALON = {"privat": "tests/data/ecr_privat/live-n950-20260829", "ssi": "tests/data/ssi/live-20261218"}
V = "-v" in sys.argv
fails = 0


def check(name, ok, info=""):
    global fails
    fails += not ok
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else "  <<< " + str(info)[-1500:]), flush=True)


TAKEN, TAKING = set(), threading.Lock()      # порти, вже роздані в цьому процесі


def free_port():
    """(вільний порт, тримач «порт + 1»). Крок A1 комплекту пробує «порт + 1» і чекає відмови, а Windows роздає вільні
    порти поспіль, тож сусід часто дістається іншій частині. Тримач прив'язаний без listen: з'єднання дістає відмову, а
    інший процес цей порт не візьме. Тримач закриває той, хто брав порт.
    Порт лише парний, тож тримач завжди непарний: інакше другий прогін check-kits, який щойно взяв «наш порт - 1», поставив
    би свій тримач на наш порт раніше, ніж його займе емулятор (замок і TAKEN діють тільки в межах процесу)."""
    with TAKING:
        for _ in range(1000):
            with socket.socket() as s: s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]
            if port % 2 or port in TAKEN: continue
            guard = socket.socket()
            try:
                # Чужий слухач на всіх адресах тримачу не заважає, а з'єднання прийняв би, тож спершу проба на 0.0.0.0.
                with socket.socket() as s: s.bind(("0.0.0.0", port + 1))
                guard.bind(("127.0.0.1", port + 1))
            except (OSError, OverflowError): guard.close(); continue
            TAKEN.update((port, port + 1))
            return port, guard
    raise OSError("немає пари вільних сусідніх портів")


class Bench:
    def __init__(self, kit, exe, tmp):
        self.port, self.guard = free_port()
        self.ps1 = HERE / ("%s-field-test" % kit) / ("%s-test.ps1" % kit)
        self.dir = pathlib.Path(tmp) / ("%s-session" % kit)
        self.out = open(pathlib.Path(tmp) / "emulator.log", "wb")
        self.emu = subprocess.Popen([exe, str(self.port)], stdin=subprocess.PIPE, stdout=self.out, stderr=self.out)
        time.sleep(1)

    def tell(self, line): self.emu.stdin.write((line + "\n").encode()); self.emu.stdin.flush(); time.sleep(0.3)

    def run(self, case, *a, answer="Yes"):
        p = subprocess.run(["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(self.ps1), "-Case", case,
                            "-Session", str(self.dir), "-SelfTest", answer, *map(str, a)], capture_output=True)
        o = p.stdout.decode("utf-8", "replace") + p.stderr.decode("utf-8", "replace")
        if V: print("--- %s %s -> %d\n%s" % (case, a, p.returncode, o), flush=True)
        return p.returncode, o

    def step(self, name, want, case, *a, code=0, answer="Yes"):
        rc, o = self.run(case, *a, answer=answer)
        want = [want] if isinstance(want, str) else want
        check("%s: %s" % (case, name), rc == code and all(w in o for w in want), "код %d\n%s" % (rc, o))
        return o

    def ledger(self):
        ops, f = {}, self.dir / "ledger.jsonl"
        for l in f.read_text(encoding="utf-8").splitlines() if f.exists() else []:
            r = json.loads(l); ops.setdefault(r["op"], {}).update(r)
        return ops

    def refund_all(self):
        for n, x in self.ledger().items():
            if x["method"] == "Purchase" and x["fate"] == "paid" and not x.get("compensated"): self.step("повернути гроші №%d" % n, "УСПІШНА", "Cancel", "-Op", n)
        self.step("неповернутих немає", "треба скасувати: немає", "Status")

    def record(self):
        """Запис прогону: без збоїв скрипта й придатний для очищення."""
        raw = "".join(f.read_text(encoding="utf-8") for f in sorted(self.dir.glob("[0-9]*.jsonl")))
        check("збоїв скрипта немає", '"ev":"fatal"' not in raw)
        (self.dir / "agent-report.md").write_text("ок", encoding="utf-8")
        self.step("архів зібрано", "ГОТОВО", "Pack")
        clean = self.dir.parent / "clean"
        for args in (["anonymize-live-run.py", self.dir, clean], ["compare-live-run.py", clean, self.dir]):
            p = subprocess.run([sys.executable, str(ROOT / "scripts" / args[0]), *map(str, args[1:])], capture_output=True)
            check(args[0] + " приймає запис", p.returncode == 0, (p.stdout + p.stderr).decode("utf-8", "replace"))

    def close(self):
        try: self.tell("quit"); self.emu.wait(10)
        except (OSError, subprocess.TimeoutExpired): self.emu.kill()
        self.out.close(); self.guard.close()


def read_privat(b): b.step("читання", ["PAX s800", "версія"], "A1", "-Ip", "127.0.0.1", "-Port", b.port)


def privat_basic(b):
    b.step("без A1 грошовий крок не стартує", "Спершу успішний", "C1", "-Ip", "127.0.0.1", code=7)
    read_privat(b)
    b.step("маски", "мерчантів 3", "A2")
    b.step("простій", "розриву немає", "A3", "-MaxIdleSec", 2)
    b.step("останній чек", "Останній чек", "A4")
    n = len(b.ledger())
    b.step("людина натиснула Ні", "не підтвердила", "C1", code=4, answer="No"); b.step("Ні на звірку", "не підтвердила", "C16", code=4, answer="No")
    check("після «Ні» нічого не надіслано", len(b.ledger()) == n)
    b.tell("wait 4500"); b.step("переривання", ["interruptTransmitted", "НЕ проведена"], "B3"); b.tell("wait 2400")
    b.step("оплата", ["9 -> 3 -> 10 -> 5", "УСПІШНА"], "C1")
    b.step("чек за номером", "txnType='1'", "C12")
    b.step("повернення за rrn", "УСПІШНА", "C5")
    b.step("чужа адреса з -SelfTest", "лише для 127.0.0.1", "A1", "-Ip", "192.0.2.1", code=7)


def privat_fate(b):
    read_privat(b); b.step("оплата", "УСПІШНА", "C1")
    b.tell("complete on"); b.step("повтор дає 1008, доля невідома", ["1008", "НЕВІДОМА"], "C2", code=5)
    b.step("невідома доля блокує далі", "невідома", "C4", code=5); b.tell("complete off")
    b.step("свідчення людини знімає блок", "notpaid", "Witness", "-Op", max(b.ledger()), "-Fate", "notpaid")
    b.step("оплата й Withdrawal", ["УСПІШНА", "txnType='3'"], "C3")
    # Термінал повернув гроші, людина каже «ні»: оплата знову в переліку боргів.
    n = [k for k, x in b.ledger().items() if x["method"] == "Withdrawal"][-1]
    b.step("розбіжність названо", "РОЗБІЖНІСТЬ", "Witness", "-Op", n, "-Fate", "notpaid")
    b.step("борг повернувся в перелік", "треба скасувати: №", "Status"); b.step("і знову закрито свідченням", "paid", "Witness", "-Op", n, "-Fate", "paid")
    b.tell("reject 0005"); b.step("відмова банку", ["0005", "НЕ проведена"], "C6"); b.tell("reject off")
    b.step("ще оплата", "УСПІШНА", "C4"); pay = max(b.ledger())
    b.tell("withdraw-fail 5"); b.step("термінал відмовив у скасуванні", "НЕ проведена", "Cancel", "-Op", pay); b.tell("withdraw-fail off")
    b.step("людина каже «скасовано»", "РОЗБІЖНІСТЬ", "Witness", "-Op", max(b.ledger()), "-Fate", "paid")
    b.step("борг лишився", "скасувати: №1, №%d" % pay, "Status")      # №1 - оплата C1


def privat_breaks(b):
    read_privat(b); b.step("чіп", "УСПІШНА", "C4")
    b.step("розрив на старті: доля за чеком", "УСПІШНА", "C7")
    b.step("розрив після картки: доля за чеком", ["закрив з'єднання", "УСПІШНА"], "C8")
    b.step("аварія з кодом 9", "Аварія", "C9", code=9)
    b.step("після аварії нова оплата заблокована", "невідома", "C11", code=5)
    b.step("доля після аварії", "УСПІШНА", "Recover")


def privat_rest(b):
    read_privat(b); b.step("мертва сесія", "Термінал відпустив", "A5")
    b.tell("partial 0.50"); b.step("часткове схвалення", ["ЧАСТКОВО: 0.50", "0010"], "C15"); b.tell("partial off")
    b.step("скасування часткової: сума - схвалена", "УСПІШНА", "Cancel", "-Op", max(b.ledger()))      # емулятор тримає лише останній чек
    b.step("без інтернету", "УСПІШНА", "C10"); b.step("після збою", "УСПІШНА", "C11")
    b.step("X-звіт", "Audit", "C14"); b.step("X-звіт іншого мерчанта", "мерчант 1", "C14", "-Merchant", 1)
    b.step("звірка", "Verify", "C16")


# Картка (S02) триває довше за паузу між опитуваннями скрипта: на завантаженій машині пауза сягає секунд, а проґавлений
# стан - інший порядок станів, ніж в еталоні. Банк разом із S01 вкладається у 3 с: стільки C8 чекає після розриву.
def read_ssi(b, step="step 4000 1200"):
    b.tell(step); b.tell("merchants AA0000000000001"); b.step("читання", "Мерчант", "A1", "-Ip", "127.0.0.1", "-Port", b.port)


def ssi_basic(b):
    read_ssi(b)
    b.step("швидкість", "збоїв 0", "A2"); b.step("простій", "розриву немає", "A3", "-MaxIdleSec", 2)
    b.step("хибні запити", ["E05", "E02", "E03", "E01", "E08"], "A4"); b.step("останній результат", "GetLastResult", "A5")
    b.step("стан", "status=S00", "A6"); b.step("після сну", "status=S00", "A8")
    b.step("хибні оплати", ["E07", "E09", "E04"], "B1")


def ssi_nocard(b):
    # 20 с на картку - лише межа: B3, B5-B7 перериває скрипт. Коротшої на завантаженій машині бракує, і оплата проходить.
    read_ssi(b)
    b.tell("cardtimeout"); b.tell("step 4000 1200"); b.step("без картки", "НЕ проведена", "B2")
    b.tell("approve"); b.tell("step 20000 1200"); b.step("перервано", "НЕ проведена", "B3")
    b.tell("cancel"); b.tell("step 4000 1200"); b.step("скасування на терміналі", "НЕ проведена", "B4")
    b.tell("approve"); b.tell("step 20000 1200")
    for c in ("B5", "B6", "B7"): b.step("перервано", "НЕ проведена", c)


def ssi_money(b):
    read_ssi(b, "step 4000 1500")
    b.step("оплата", "УСПІШНА", "C1"); b.step("повтор uid", "E22", "C2"); b.step("скасування", "УСПІШНА", "C3")
    b.tell("card 2"); b.step("оплата, uid - GUID", "УСПІШНА", "C4"); b.step("повернення за RRN", "C5", "C5")
    if [x for x in b.ledger().values() if x["case"] == "C4"][-1].get("compensated") is not True:
        b.step("повернення за кодом авторизації", "УСПІШНА", "Refund", "-By", "auth")
    b.tell("card 1"); b.tell("decline"); b.tell("step 4000 1200"); b.step("відмова банку", "ДОЛЯ операції", "C6")
    for n, x in b.ledger().items():
        if x["fate"] == "unknown": b.step("свідчення людини", "notpaid", "Witness", "-Op", n, "-Fate", "notpaid")


def ssi_breaks(b):
    read_ssi(b)
    b.step("розрив на старті", "УСПІШНА", "C7"); b.step("розрив після картки", "УСПІШНА", "C8")
    b.step("аварія з кодом 9", "Аварія", "C9", code=9); b.step("нова оплата заблокована", "невідома", "C11", code=5)
    time.sleep(2); b.step("доля після аварії", "УСПІШНА", "Recover")


def ssi_rest(b):
    read_ssi(b)
    b.tell("nobank"); b.tell("step 4000 1200"); b.step("без інтернету", "НЕ проведена", "C10")
    b.tell("approve"); b.tell("step 4000 1200"); b.step("після збою", "УСПІШНА", "C11"); b.step("вимкнення", "УСПІШНА", "C15")
    b.step("старі операції", "uid операції", "C12"); b.step("Echo", "Echo", "C13"); b.refund_all()
    b.step("X-звіт", "XReport", "C14"); b.step("Z-звіт", "ZReport", "C16")


# ---- Емулятор проти живого термінала ------------------------------------------
# Свідомі відмінності: (різниця, причина). Різниця поза переліком - дефект емулятора; рядок, що не спрацював, - зайвий.
KNOWN = {
    "privat": (
        (r"identify / (vendor|model): ", "приклад протоколу; його називають інструкція для 1С і тести"),
        (r"GetTerminalInfo / version: ", "приклад протоколу: на ньому стоять перевірки серійного номера"),
        (r"^C12: стани операції лише в еталоні: 3>10$", "чек емулятор віддає миттєво: комплект питає його перед кожною операцією"),
        (r" / (merchant|terminalId): інший вигляд: A9A999A9 -> AAA99999", "EMU0000<індекс>: видно, який мерчант дійшов із 1С")),
    "ssi": (
        (r" / terminalId: інший вигляд: AA999999 -> AAAA9999", "TERM0001: вигаданий номер, довжина та сама"),
        (r"^A3: немає на своєму місці: (tx|rx) PingDevice", "у гейті простій обмежено 2 с, на живому терміналі - до розриву"))}
# Пропуски, що залежать від миті опитування: можуть бути, а можуть і ні.
TIMING = re.compile(r": (кількість опитувань стану|короткий стан застало не кожне опитування|стани після відповіді|стани опитано лише з одного боку)")
SKIPS = HERE / "check-kits-skips.json"      # решта «не порівнювалось» - поіменно: новий пропуск означає, що звірка звузилась


def against_terminal(kit, tmp):
    """Усі частини проти еталона живого прогону. Кроку без еталона - рядок у звіті, не провал."""
    proto, etalon = live_run.load_clean(ROOT / ETALON[kit])
    diffs, skipped, walked, extra = [], set(), set(), set()
    for part in PARTS[kit]:
        lines, _ = live_run.anonymize(pathlib.Path(tmp) / part.__name__ / ("%s-session" % kit))
        clean = [json.loads(x) for x in lines[1:]]
        r = compare.compare(proto, etalon, clean)
        diffs += ["%s: %s" % (part.__name__, x) for x in r.diffs]
        skipped |= {re.sub(r"^Link №\d+", "Link", x) for x in r.skipped if not TIMING.search(x)}
        walked |= {e["case"] for e in clean}
        extra |= {x.split(" (у записі")[0] for x in r.missing if "немає в еталоні" in x}
        skipped |= {x for x in r.missing if "немає в" not in x}
    skipped |= {"крок %s: жодна частина гейта не проходить" % c for c in dict.fromkeys(e["case"] for e in etalon) if c not in walked}
    known = [(re.compile(x), why) for x, why in KNOWN[kit]]
    odd = [d for d in diffs if not any(k.search(d.split(": ", 1)[1]) for k, _ in known)]
    check("проти живого термінала: лише свідомі відмінності емулятора", diffs and not odd, "\n".join(odd))
    idle = [k.pattern for k, _ in known if not any(k.search(d.split(": ", 1)[1]) for d in diffs)]
    check("перелік свідомих відмінностей без зайвих рядків", not idle, idle)
    want = set(json.loads(SKIPS.read_text(encoding="utf-8")).get(kit, []))
    check("«не порівнювалось» - рівно закріплений перелік", skipped == want, json.dumps({"нові": sorted(skipped - want), "зникли": sorted(want - skipped)}, ensure_ascii=False, indent=1))
    print("Немає еталона, лише у звіті: " + "; ".join(sorted(extra)), flush=True)
    for k, why in KNOWN[kit]: print("Свідома відмінність: %s - %s" % (k, why), flush=True)


# ---- Обірваний кадр ---------------------------------------------------------
CUT_PAN, CUT_NAME = "4539578763621486", "IVAN TESTENKO"
CUTS = {"track2": '"track2":"%s=2609 %s/1188' % (CUT_PAN, CUT_NAME), "pan": '"pan":"' + CUT_PAN[:12], "ім'я": '"cardHolderName":"IVAN TESTE',
        "чек": r'"receipt":"{\"x\":\"%s %s %s' % (CUT_PAN[:4], CUT_PAN[4:8], CUT_PAN[8:11])}


# Кадри, з яких на диск не сміє потрапити нічого з MASK_BAD: (назва, текст, чи це цілий правильний JSON, що має лишитись).
MASK_BAD = r"IVAN|TESTE|VANYA|78763|2812|87636"
MASKS = (
    ("цілий кадр", '{"params":{"pan":"%s","track2":"%s=2812","cardHolderName":"%s"}}' % (CUT_PAN, CUT_PAN, CUT_NAME), True),
    ("номер без лапок", '{"params":{"pan":%s,"x":1}}' % CUT_PAN, True),
    ("ім'я рядком чека", r'{"params":{"receipt":"[{\"type\":\"TextItem\",\"text\":\"%s\",\"infoType\":\"cardHolderName\",\"data\":\"%s\"}]"}}' % (CUT_NAME, CUT_NAME), True),
    ("ім'я в чеку, відоме з кадру", '{"params":{"cardHolderName":"%s","receipt":"<p>ivan testenko</p>"}}' % CUT_NAME, True),
    ("ім'я після переносу рядка", r'{"params":{"cardHolderName":"%s","receipt":"Card\nIVAN\nTESTENKO\n"}}' % CUT_NAME, True),
    ("коротке ім'я не псує екранування", r'{"params":{"cardHolderName":"LI NA","receipt":"Sum\nAddress\nA 1"}}', True, r"Sum\nAddress\nA 1"),
    ("ім'я не псує інших слів", '{"params":{"cardHolderName":"CHASE PRO","receipt":"Purchase APPROVED"}}', True, "Purchase APPROVED"),
    ("екранування в рядку чека з ім'ям", r'{"params":{"receipt":"[{\"text\":\"IVAN\\nTESTENKO\",\"infoType\":\"cardHolderName\"}]"}}', True),
    ("чуже число без лапок", '{"params":{"x":%s,"y":1}}' % CUT_PAN, True),
    ("обрив у рядку чека", r'{"params":{"receipt":"[{\"type\":\"TextItem\",\"text\":\"IVAN TESTE', False),
    ("обрив після зворотної риски", r'{"params":{"receipt":"PAN 453957876362\\'[:-1], False),
    ("хвіст імені", 'N TESTENKO","pan":"453957******1486"}}', False),
    ("хвіст назви поля", 'Name":"%s","x":"1"}}' % CUT_NAME, False),
    ("хвіст із цілим значенням", '"%s","x":"1"}}' % CUT_NAME, False), ("хвіст із двокрапки", ':"%s","x":"1"}}' % CUT_NAME, False),
    ("хвіст номера", '78763621486=2812","x":"1"}}', False),
    ("зайві лапки в імені", '{"params":{"cardHolderName":"IVAN "VANYA" TESTENKO","x":"1"}}', False))


def masks(kit, tmp):
    """Самі функції маски з комплекту, без термінала."""
    text = (HERE / ("%s-field-test" % kit) / ("%s-test.ps1" % kit)).read_text(encoding="utf-8-sig")
    body = text[text.index("# ---- Захист даних картки"):text.index("# ---- Кадр")]
    d = pathlib.Path(tmp) / "masks"; d.mkdir()
    (d / "in.json").write_text(json.dumps([{"s": s, "clean": c} for _, s, c, *_ in MASKS], ensure_ascii=False), encoding="utf-8")
    (d / "m.ps1").write_text("""$ErrorActionPreference = 'Stop'; $script:exposed = @{}; $script:maskHits = @()
%s
$all = [IO.File]::ReadAllText("$PSScriptRoot\\in.json") | ConvertFrom-Json
[IO.File]::WriteAllText("$PSScriptRoot\\out.txt", (@($all | ForEach-Object { Hide-Card $_.s $_.clean }) -join "`n"))
""" % body, encoding="utf-8-sig")
    p = subprocess.run(["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(d / "m.ps1")], capture_output=True)
    out = (d / "out.txt").read_text(encoding="utf-8").split("\n") if (d / "out.txt").exists() else []
    check("маску виконано", p.returncode == 0 and len(out) == len(MASKS), p.stderr.decode("utf-8", "replace"))
    for (name, src, clean, *keep), got in zip(MASKS, out):
        valid = True
        if clean:
            try:
                inner = json.loads(got)["params"].get("receipt", "")
                if inner.startswith("[{"): json.loads(inner)
            except ValueError: valid = False
        check("маска, %s" % name, valid and got != src and all(k in got for k in keep) and not re.search(MASK_BAD, got, re.I), got)


def cut_frames(kit, tmp):
    """Термінал-заглушка обриває відповідь посеред значення: на диску лишається кадр, але не дані картки."""
    ask, case = {"privat": ("GetReceiptInfo", "A4"), "ssi": ("GetLastResult", "A5")}[kit]
    cut = [None]

    def serve(c):
        buf = b""
        with c:
            while True:
                d = c.recv(65536)
                if not d: return
                buf += d
                if kit == "privat": buf = buf.lstrip(b"\0"); whole = b"\0" in buf
                else: whole = len(buf) >= 5 and len(buf) >= 6 + int.from_bytes(buf[3:5], "big")
                if not whole: continue
                q = json.loads(buf.rstrip(b"\0") if kit == "privat" else buf[5:-1]); buf = b""
                a = {"method": q["method"], "error": False, "errorDescription": "", "params": {"msgType": (q.get("params") or {}).get("msgType", "")}}
                if q["method"] == "GetStatus": a["status"] = "S00"
                body = json.dumps(a).encode()
                broken = cut[0] and q["method"] == ask
                if broken: body = ('{"method":"%s","error":false,"params":{"date":"01.01.2027",%s' % (ask, cut[0])).encode()
                if kit == "privat": c.sendall(body + (b"" if broken else b"\0"))
                else:
                    x = 0
                    for b in body: x ^= b
                    c.sendall(b"\x02\x66\x01" + (len(body) + 50 * bool(broken)).to_bytes(2, "big") + body + (b"" if broken else bytes([x])))
                if broken: return

    def loop():
        while True:
            try: c, _ = srv.accept()
            except OSError: return
            threading.Thread(target=serve, args=(c,), daemon=True).start()

    d = pathlib.Path(tmp) / "cut_frames"; d.mkdir()
    port, guard = free_port()
    with guard, socket.socket() as srv:
        srv.bind(("127.0.0.1", port)); srv.listen(20); threading.Thread(target=loop, daemon=True).start()
        b = Bench.__new__(Bench); b.ps1, b.dir = HERE / ("%s-field-test" % kit) / ("%s-test.ps1" % kit), d / "session"
        b.run("A1", "-Ip", "127.0.0.1", "-Port", port)
        for name, text in CUTS.items():
            cut[0] = text; b.run(case)
        rows = [json.loads(x) for f in sorted(b.dir.glob("[0-9]*-%s.jsonl" % case)) for x in f.read_text(encoding="utf-8").splitlines()]
        got = [x["partial"] for x in rows if x.get("partial")]
        for (name, _), line in zip(CUTS.items(), got): check("обірваний кадр посеред «%s»: дані картки сховано" % name, not re.search(
            r"IVAN|TESTE|2609|1188|%s|%s|%s" % (CUT_PAN[6:9], CUT_PAN[4:8], CUT_PAN[8:11]), re.sub(r'("pan":"\d{6})', '"pan":"', line)), line)
        check("обірваний кадр лишився в записі", len(got) == len(CUTS), rows)


# Частини незалежні: у кожної свій емулятор і своя тека, тож ідуть одночасно.
PARTS = {"privat": (privat_basic, privat_fate, privat_breaks, privat_rest),
         "ssi": (ssi_basic, ssi_nocard, ssi_money, ssi_breaks, ssi_rest)}


def run_part(part, kit, exe, tmp):
    d = pathlib.Path(tmp) / part.__name__; d.mkdir()
    b = Bench(kit, exe, d)
    try:
        part(b); b.refund_all()
        if part is privat_basic: b.step("чеки всіх операцій", "Refund", "C13")
        b.record()
    except Exception as e: check(part.__name__, False, repr(e))
    finally: b.close()


def pinned(kit):
    """Сценарій називає SHA-256 скрипта: агент на місці звіряє саме його."""
    d = HERE / ("%s-field-test" % kit)
    real = hashlib.sha256((d / ("%s-test.ps1" % kit)).read_bytes()).hexdigest().upper()
    check("SHA-256 скрипта в сценарії правильний", re.findall(r"`([0-9A-F]{64})`", (d / ("%s-test-agent.md" % kit)).read_text(encoding="utf-8")) == [real], real)


if __name__ == "__main__":
    for s in (sys.stdout, sys.stderr): s.reconfigure(encoding="utf-8")
    kit, exe = sys.argv[1], str(pathlib.Path(sys.argv[2]).resolve())
    pinned(kit)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        if "--keep" in sys.argv: tmp = tempfile.mkdtemp(); print("Запис прогону:", tmp, flush=True)
        with concurrent.futures.ThreadPoolExecutor() as pool:
            broken = [pool.submit(f, kit, tmp) for f in (cut_frames, masks)]
            list(pool.map(lambda part: run_part(part, kit, exe, tmp), PARTS[kit]))
            for x in broken: x.result()
        against_terminal(kit, tmp)
    print("ЗБОЇВ:", fails)
    sys.exit(bool(fails))
