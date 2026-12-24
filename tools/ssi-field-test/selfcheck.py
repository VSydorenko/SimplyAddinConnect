"""Перевірка ssi-test.ps1 на заглушці. Клієнту НЕ передавати.
Заглушка - НЕ модель термінала: вміст і час відповідей вигадані. Доводить запобіжники й запис, а не протокол.
Запуск: python tools/ssi-field-test/selfcheck.py [-v]"""
import glob, json, os, shutil, socket, subprocess, sys, tempfile, threading, time, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
PS1 = os.path.join(HERE, "ssi-test.ps1")
PING_LIVE = b'\x02f\x01\x00V{"errorCode":"","errorDescription":"","error":false,"method":"PingDevice","params":{}}_'  # tests/data/ssi/live-20261218, крок A1
PAN, NAME, MER = "4111111111111111", "IVAN TESTENKO", "000000060007176"
V = "-v" in sys.argv


def lrc(d):
    x = 0
    for b in d:
        x ^= b
    return x


def frame(obj):
    d = json.dumps(obj, ensure_ascii=False).encode()
    return b"\x02\x66\x01" + len(d).to_bytes(2, "big") + d + bytes([lrc(d)])


def ok(m, **kw):
    return {"method": m, "error": False, "errorCode": "", "errorDescription": "", **kw}


def err(m, code):
    return {"method": m, "error": True, "errorCode": code, "errorDescription": "x"}


class Term:
    """mode: approve | decline | weird | partial | nocard"""

    def __init__(self):
        self.mode, self.got, self.uids = "approve", [], {}
        self.merchants, self.early, self.hang = [MER], False, False
        self.op, self.t0, self.inv, self.voided, self.interrupted = None, 0, 10, set(), False
        self.last = self.result("Purchase", {"transAmount": "5000", "transactionUid": ""}, "00", "APPROVED_ONLINE", "000010")
        self.lk = threading.RLock()
        self.s = socket.socket(); self.s.bind(("127.0.0.1", 0)); self.s.listen(20); self.port = self.s.getsockname()[1]
        threading.Thread(target=self.loop, daemon=True).start()

    def result(self, name, p, rc, tr, inv):
        return {"originalTrnName": name, "transAmount": p.get("transAmount", "100"), "date": "17/12/2026", "time": time.strftime("%H:%M:%S"), "seq": str(time.time()),
                "pan": PAN, "track2": PAN + "=26092011881", "cardHolderName": NAME, "rrn": "9876123" + inv, "authCode": "A1B2C3", "invoiceNum": inv,
                "merchantId": MER, "responseCode": rc, "transactionResult": tr, "transactionUid": p.get("transactionUid", "")}

    def loop(self):
        while True:
            c, _ = self.s.accept()
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        buf = b""
        try:
            while True:
                d = c.recv(65536)
                if not d:
                    return
                buf += d
                while len(buf) >= 5 and len(buf) >= 6 + int.from_bytes(buf[3:5], "big"):
                    n = 6 + int.from_bytes(buf[3:5], "big"); f, buf = buf[:n], buf[n:]
                    with self.lk:
                        r = self.answer(f)
                    c.sendall(r)
        except OSError:
            pass
        finally:
            c.close()

    def status(self):
        if not self.op:
            return "S00"
        if self.hang:
            return "S01"
        dt = time.time() - self.t0
        nocard = self.mode == "nocard"
        if self.early and dt < 1.5:
            return "S00"
        if dt < 2.2:
            return "S02"
        if nocard and dt < 12:
            return "S02"
        if not nocard and dt < 4.5:
            return "S04"
        self.finish(); return "S00"

    def finish(self):
        m, p = self.op; self.op = None
        if self.mode == "nocard":
            self.last = self.result(m, p, "", "CANCELLED", ""); return
        if m == "Void" and (p["invoiceNum"] in self.voided or p["invoiceNum"] == "999999"):
            self.last = self.result(m, p, "12", "DECLINED_ONLINE", ""); return
        if self.mode == "decline":
            self.last = self.result(m, p, "51", "DECLINED_ONLINE", ""); return
        self.inv += 1; inv = "%06d" % self.inv
        if m == "Void":
            self.voided.add(p["invoiceNum"]); inv = p["invoiceNum"]
        self.last = self.result(m, p, "0000" if self.mode == "weird" else "00", {"weird": "SOMETHING_NEW"}.get(self.mode, "APPROVED-ONLINE"), inv)
        if self.mode == "partial":
            self.last["transAmount"] = "50"
        self.uids[p.get("transactionUid")] = self.last

    def answer(self, f):
        body = f[5:-1]
        if f[2] != 1: return frame(err("Unknown", "E01"))
        if lrc(body) != f[-1]: return frame(err("Unknown", "E02"))
        try: q = json.loads(body)
        except ValueError: return frame(err("Unknown", "E03"))
        m, p = q["method"], q.get("params") or {}
        self.got.append((m, p, q))
        if m == "PingDevice": return PING_LIVE
        st = self.status()
        if m == "GetStatus": return frame(ok(m, status=st))
        if m == "Interrupt":
            if st != "S02": return frame(err(m, "E08"))
            mode, self.mode = self.mode, "nocard"; self.finish(); self.mode = mode; return frame(ok(m))
        if m in ("Purchase", "Void", "Refund"):
            if st != "S00": return frame(err(m, "E06"))
            if "merchantId" not in p: return frame(err(m, "E04"))
            if p["merchantId"] != MER: return frame(err(m, "E07"))
            if not p.get("transAmount", "1").isdigit(): return frame(err(m, "E09"))
            if p.get("transactionUid") in self.uids: return frame(err(m, "E22"))
            self.op, self.t0 = (m, p), time.time(); return frame(ok(m, params={}))
        if m in ("XReport", "ZReport"): return frame(ok(m, params={}))
        if m == "Echo": self.last = self.result("Echo", {"transAmount": "0"}, "00", "OK", ""); return frame(ok(m, params={}))
        if m == "GetLastResult": return frame(ok(m, params=self.last))
        if m == "GetResultByUid": return frame(ok(m, params=self.uids.get(p.get("transactionUid"), {"transactionUid": "", "transAmount": ""})))
        if m == "GetLastReceipt": return frame(ok(m, params={"receipt": "<receipt><text>4111 1111 1111 1111</text>" + "<i/>" * 5000 + "</receipt>"}))
        if m == "GetMerchantList": return frame(ok(m, params={"merchantCount": len(self.merchants), "merchantList": self.merchants}))
        if m == "GetTerminalInfo": return frame(ok(m, params={"terminalModel": "STUB", "currentApp": {"name": "Stub", "versionName": "0"}}))
        if m.startswith("Get"): return frame(ok(m, params={}))
        return frame(err(m, "E05"))

    def count(self, *ms): return sum(1 for g in self.got if g[0] in ms)


class Kit:
    def __init__(self, t=None): self.t, self.dir = t, os.path.join(tempfile.mkdtemp(), "ssi-session")

    def cmd(self, case, *a, test="Yes"):
        r = ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", PS1, "-Case", case, "-Session", self.dir, "-ReplyTimeoutSec", "4", *map(str, a)]
        return r + (["-SelfTest", test] if test else [])

    def __call__(self, case, *a, test="Yes"):
        p = subprocess.run(self.cmd(case, *a, test=test), capture_output=True); out = p.stdout.decode("utf-8", "replace")
        if V: print(f"--- {case} {a} -> {p.returncode}\n{out}{p.stderr.decode('utf-8', 'replace')}")
        self.err = p.stderr
        return p.returncode, out

    def ledger(self):
        ops = {}
        for l in open(self.dir + "/ledger.jsonl", encoding="utf-8"):
            r = json.loads(l); ops.setdefault(r["op"], {}).update(r)
        return ops

    def a1(self): return self("A1", "-Ip", "127.0.0.1", "-Port", self.t.port)


fails = 0


def check(name, cond, info=""):
    global fails
    fails += not cond
    print(("PASS " if cond else "FAIL ") + name + ("" if cond else "  <<< " + str(info)[-900:]), flush=True)


# 1. Повний прохід
t = Term(); k = Kit(t)
rc, o = k("C1"); check("без A1 грошовий крок не стартує", rc == 7, o)
rc, o = k.a1(); check("A1", rc == 0 and MER in o and "ТАК: pan, track2" in o and "STUB" in o, o)
for c, want in [("A2", "збоїв 0"), ("A4", "E02"), ("A5", "НЕ змінився"), ("A6", "status=S00"), ("A8", "status=S00")]:
    rc, o = k(c); check(c, rc == 0 and want in o, o)
rc, o = k("A3", "-MaxIdleSec", 2); check("A3", rc == 0 and "розриву немає" in o, o)
rc, o = k("B1"); check("B1: E07, E09, E04; буфер незмінний", rc == 0 and all(x in o for x in ("E07", "E09", "E04")) and o.count("не змінився") == 3, o)
t.mode = "nocard"
for c in ("B2", "B4"): rc, o = k(c); check(c, rc == 0 and "НЕ проведена" in o and "S02 -> S00" in o, o)
for c in ("B3", "B6", "B7"): rc, o = k(c); check(c + ": перервано", rc == 0 and "Interrupt у S02: error=False" in o and "НЕ проведена" in o, o)
rc, o = k("B5"); check("B5: зайві оплати відхилено, старий результат названо", rc == 0 and o.count("E06") >= 2 and "СТАРИЙ результат" in o and "НЕ проведена" in o, o)
check("у блоці B жодної проведеної оплати", not t.uids, t.uids); t.mode = "approve"
rc, o = k("C1"); check("C1: успіх", rc == 0 and "УСПІШНА" in o and "S04" in o, o)
rc, o = k("C2"); check("C2: E22, стару оплату не видано за нову", rc == 0 and "E22" in o and "rejected" in o and "УСПІШНА" not in o, o)
rc, o = k("C3"); check("C3: скасовано; обидва повтори не проведені", rc == 0 and o.count("УСПІШНА") == 1 and o.count("НЕ проведена") == 2, o)
rc, o = k("C4"); check("C4: uid 36 символів", rc == 0 and "УСПІШНА" in o and len(t.got[-1][1].get("transactionUid", "")) in (0, 36), o)
rc, o = k("C5"); check("C5: повернення за RRN", rc == 0 and "УСПІШНА" in o and [g for g in t.got if g[0] == "Refund"][-1][1]["rrn"].startswith("9876123"), o)
t.mode = "decline"; rc, o = k("C6"); check("C6: відмова", rc == 0 and "НЕ проведена" in o, o); t.mode = "approve"
t.early = True; rc, o = k("C7"); check("C7: розрив одразу, ранній S00 не збив", rc == 0 and "підтвердження не прочитано" in o and "S00 до початку" in o and "УСПІШНА" in o, o); t.early = False
rc, o = k("C8"); check("C8: розрив після картки", rc == 0 and "закрив з'єднання у S04" in o and "УСПІШНА" in o, o)
rc, o = k("C9"); check("C9: аварія з кодом 9", rc == 9, (rc, o))
n = t.count("Purchase"); rc, o = k("C11"); check("після аварії нова оплата заблокована й не надіслана", rc == 5 and t.count("Purchase") == n, o)
rc, o = k("Recover"); check("Recover знайшов успіх", rc == 0 and "УСПІШНА" in o, o)
rc, o = k("C10"); check("C10", rc == 0 and "УСПІШНА" in o, o)
rc, o = k("C11"); check("C11", rc == 0 and "УСПІШНА" in o, o)
rc, o = k("C12"); check("C12", rc == 0 and o.count("uid операції") >= 8, o)
rc, o = k("C13"); check("C13: перезапис помічено", rc == 0 and "ПЕРЕЗАПИСАНО" in o, o)
rc, o = k("C14"); check("C14", rc == 0 and "XReport" in o, o)
rc, o = k("C16"); check("C16", rc == 0 and t.count("ZReport") == 1, o)
rc, o = k("Status"); left = [x.strip(" №") for x in o.split("треба скасувати:")[1].splitlines()[0].split(",")]
check("Status: лишились C7-C11", len(left) == 5, o)
for x in left: rc, o = k("Cancel", "-Op", x); check("Cancel №" + x, rc == 0 and "УСПІШНА" in o, o)
rc, o = k("Status"); check("усе повернуто", "треба скасувати: немає" in o, o)
paid = [g for g in t.uids.values() if g["originalTrnName"] == "Purchase"]; back = [g for g in t.uids.values() if g["originalTrnName"] != "Purchase"]
check("термінал: оплат стільки ж, скільки повернень", len(paid) == len(back) == 7, (len(paid), len(back)))
check("жодного step, чужої суми чи забороненого методу", all("step" not in q and p.get("transAmount", "100") in ("100", "1.00") for m, p, q in t.got) and not t.count("Cash", "CashBack", "Deposit", "P2pCredit", "Restart", "RestartPaymentApp"))
rc, o = k("Pack"); check("Pack без звіту відмовляє", rc == 7, o)
open(k.dir + "/agent-report.md", "w", encoding="utf-8").write("картка " + PAN + " мерчант " + MER)
rc, o = k("Pack"); check("Pack: номер картки у звіті зупинено", rc == 7 and "схоже на номер" in o, o)
open(k.dir + "/agent-report.md", "w", encoding="utf-8").write("ок, мерчант " + MER)
rc, o = k("Pack"); z = glob.glob(k.dir + "-*.zip"); check("Pack: zip є", rc == 0 and len(z) == 1, o)
blob = "".join(zipfile.ZipFile(z[0]).read(n).decode("utf-8", "replace") for n in zipfile.ZipFile(z[0]).namelist())
check("у zip немає номера, track2, імені", not any(x in blob for x in (PAN, "4111 1111 1111 1111", NAME, "26092011881")))
check("у zip є мерчант, стани й байти запитів", MER in blob and "S04" in blob and b'{"method":"GetStatus"}'.hex() in blob)
check("збоїв скрипта за прохід не було", '"ev":"fatal"' not in blob)

# 2. Запобіжники
t = Term(); k = Kit(t); k.a1()
rc, o = k("C1", test="No"); check("людина натиснула Ні: нічого не надіслано", rc == 4 and not t.count("Purchase") and not os.path.exists(k.dir + "/ledger.jsonl"), o)
rc, o = k("C16", test="No"); check("Ні на Z-звіт", rc == 4 and not t.count("ZReport"), o)
t.mode = "weird"; rc, o = k("C1"); check("незнайомий результат = невідомо, код 5", rc == 5 and "НЕВІДОМА" in o, o)
n = t.count("Purchase"); t.mode = "approve"; rc, o = k("B2"); check("невідома доля блокує далі", rc == 5 and t.count("Purchase") == n, o)
rc, o = k("Witness", "-Op", 1, "-Fate", "paid", "-Invoice", "000011", "-Note", "чек " + PAN); check("Witness знімає блок", rc == 0 and PAN not in open(k.dir + "/ledger.jsonl", encoding="utf-8").read(), o)
rc, o = k("Cancel", "-Op", 1); check("Cancel за номером із чека", rc == 0 and "УСПІШНА" in o, o)
t.mode = "partial"; rc, o = k("C1"); check("часткова сума = невідомо, код 5", rc == 5 and "НЕВІДОМА" in o, o)
rc, o = k("Witness", "-Op", 3, "-Fate", "notpaid"); t.mode = "approve"; k("C1")
rc, o = k("Witness", "-Op", 4, "-Fate", "notpaid"); check("розбіжність людини й термінала названо", "РОЗБІЖНІСТЬ" in o and k.ledger()[4]["fate"] == "paid", o)
t.hang = True; rc, o = k("C1", "-WaitSec", 4); check("зависла операція: код 5, доля невідома", rc == 5 and k.ledger()[5]["fate"] == "unknown", o)
t.hang = False; t.op = None
rc, o = k("A1", "-Ip", "192.0.2.1"); check("-SelfTest поза 127.0.0.1 заборонено", rc == 7, o)
t2 = Term(); t2.merchants = [MER, "M2"]; k2 = Kit(t2); rc, o = k2.a1(); rc2, o2 = k2("B2")
check("кілька мерчантів: потрібен вибір", "ПОТРІБЕН ВИБІР" in o and rc2 == 7 and not t2.count("Purchase"), o + o2)
rc, o = k2("A1", "-Ip", "127.0.0.1", "-Port", t2.port, "-Merchant", "M2"); check("мерчанта вибрано", rc == 0 and "Мерчант: M2" in o, o)
p = subprocess.Popen(k2.cmd("A3", "-MaxIdleSec", 8), stdout=subprocess.DEVNULL); time.sleep(4); rc, o = k2("A2"); check("другий запуск одночасно: код 6", rc == 6, o); p.wait()
s = socket.socket(); s.bind(("127.0.0.1", 0)); free = s.getsockname()[1]; s.close()
rc, o = Kit(t)("A1", "-Ip", "127.0.0.1", "-Port", free); check("термінала немає: код 2", rc == 2, o)
# Термінал скасував, людина каже «ні»: оплата знову в переліку боргів, доки обидва не згодні.
t4 = Term(); k4 = Kit(t4); k4.a1(); k4("C1"); rc, o = k4("Cancel", "-Op", 1); rc, o = k4("Status"); check("скасовано: боргів немає", "треба скасувати: немає" in o, o)
rc, o = k4("Witness", "-Op", 2, "-Fate", "notpaid"); rc2, o2 = k4("Status"); check("розбіжність: борг повернувся", "РОЗБІЖНІСТЬ" in o and "треба скасувати: №1" in o2, o + o2)
rc, o = k4("Witness", "-Op", 2, "-Fate", "paid"); rc2, o2 = k4("Status"); check("згодні обидва: борг закрито", "РОЗБІЖНІСТЬ" not in o + o2 and "треба скасувати: немає" in o2, o + o2)
k4("C1"); t4.mode = "decline"; rc, o = k4("Cancel", "-Op", 3); t4.mode = "approve"
rc, o = k4("Witness", "-Op", 4, "-Fate", "paid"); rc2, o2 = k4("Status"); check("людина каже «скасовано», термінал - ні: борг лишився", "РОЗБІЖНІСТЬ" in o and "треба скасувати: №3" in o2, o + o2)
rc, o = k4("Witness", "-Op", 4, "-Fate", "notpaid"); rc, o = k4("Cancel", "-Op", 3); rc, o = k4("Witness", "-Op", 4, "-Fate", "notpaid"); rc2, o2 = k4("Status")
check("оплату скасовано з другої спроби: свідчення про першу боргу не повертає", "треба скасувати: немає" in o2, o + o2)
t3 = Term(); k3 = Kit(t3); k3.a1(); k3("C1")
with open(k3.dir + "/ledger.jsonl", "a", encoding="utf-8") as f:
    for i in range(2, 31): f.write(json.dumps({"op": i, "case": "B2", "method": "Purchase", "uid": "u%d" % i, "fate": "notpaid"}) + "\n")
n = t3.count("Purchase"); rc, o = k3("C1"); rc2, o2 = k3("Cancel", "-Op", 1)
check("межа оплат зупиняє оплату, але не скасування", rc == 5 and t3.count("Purchase") == n and rc2 == 0 and "УСПІШНА" in o2, o + o2)
print("УСЬОГО ЗБОЇВ:", fails); sys.exit(bool(fails))
