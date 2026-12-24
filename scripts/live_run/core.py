"""Ядро живих прогонів: читання запису, очищення за переліком дозволеного, перевірка витоку.

Правила полів - у rules_ssi.py і rules_privat.py; тут немає нічого про конкретний протокол.
Очищений запис - JSONL того самого формату, що й сирий (спека SSI §5.6): подія на рядок, `ev` = connect/close/tx/rx.
Значення - у `json`; те, якого правило не дозволяє, стає позначкою {"~": тип, "len": довжина}. `verbatim`: тіло байт у байт
те саме, що дав термінал чи надіслала каса. `hex` (протокол із кадром) - повний кадр, лише коли позначок у ньому немає:
за verbatim=true контрольну суму порахував термінал, інакше вона перерахована. `step` - стале ім'я виконання кроку.
"""
import collections
import datetime as dt
import json
import re

MARK = "~"
KEY_RX = re.compile(r"[a-z]{1,20}(?:[A-Z][a-z]{0,20}){0,5}")          # незнайома назва поля: лише camelCase без цифр
CASE_RX = re.compile(r"[ABC]\d{1,2}|Find|Cancel|Refund|Recover|Witness|Status|Pack|Link|Before")
NET_ERRORS = ("timeout TimedOut ConnectionRefused ConnectionReset ConnectionAborted HostUnreachable HostDown HostNotFound "
              "NetworkUnreachable NetworkDown Shutdown NotConnected AddressNotAvailable Interrupted").split()
BASE = dt.datetime(2001, 1, 1, 3, 0, 0)      # умовний початок кожного очищеного прогону
HOMOGLYPHS = str.maketrans("abceikmoptxyh", "авсеікмортхун")


class BadInput(Exception):
    """Вхід непридатний."""


class Leak(Exception):
    """Справжнє значення трапилось у результаті."""


def dump(o):
    return json.dumps(o, ensure_ascii=False, separators=(",", ":"))


def norm(s):
    """Регістр, розділники, переноси й латинські двійники кирилиці не ховають збігу."""
    return re.sub(r"[\W_]+", "", s.casefold()).translate(HOMOGLYPHS)


def words(s, least=5):
    return re.findall(r"[^\W\d_]{%d,}|\d{%d,}" % (least, least), re.sub(r"[’'`]", "", s))


# ---- Правила полів ------------------------------------------------------------------------------------------------
class Rule:
    """Правило поля: що лишити в очищеному записі. Порівняння того самого правила - в compare.py."""

    def __init__(self, kind, vocab=(), rx=None, templates=(), loose=False):
        self.kind, self.vocab, self.templates, self.loose = kind, tuple(vocab), tuple(re.compile(t) for t in templates), loose
        self.rx = re.compile(rx) if rx else None

    def allows(self, v):
        if isinstance(v, bool):
            return v in self.vocab
        return v in self.vocab or bool(self.rx and self.rx.fullmatch(str(v)))


def Keep(*vocab, rx=None): return Rule("keep", vocab, rx)                      # значення дозволене
def Text(*vocab, templates=()): return Rule("text", vocab, None, templates)    # відомий текст; групи шаблона замінюються
def Link(loose=False): return Rule("link", loose=loose)                        # номер: стала заміна, порівняння за зв'язками
def Amount(*vocab): return Rule("amount", vocab)                               # сума прогону дозволена, чужа - заміна


SECRET = Rule("secret")      # ім'я, картка, назва й адреса торговця: навіть довжина не пишеться
VARIES = Rule("varies", ("0", 0))      # змінне без зв'язків: лічильники, підсумки, час установлення
DATE, TIME, RECEIPT = Rule("date"), Rule("time"), Rule("receipt")
AD = Rule("ad")              # рекламне поле: рядок або JSON у рядку
CAUSE = Rule("cause")        # внутрішня діагностика термінала
BOOL = Keep(True, False)
UNKNOWN = Rule("unknown")


class Protocol:
    """name, poll(json) -> стан або None, rules, prime (поля мерчанта), labels чека, unframe(bytes) -> (дані, факти)."""

    def __init__(self, name, rules, overrides, methods, labels, prime, poll, unframe, version=None,
                 frame=None, receipt_items=None, containers=(), sealed=(), derived=None, short=None, money=(), recall=(),
                 lookup=None, uid=None, row_uid=None, refs=()):
        self.name, self.rules, self.overrides, self.methods, self.labels = name, rules, overrides, methods, labels
        self.prime, self.poll, self.unframe, self.version = prime, poll, unframe, version
        self.frame, self.receipt_items, self.derived = frame, receipt_items, derived
        self.money, self.recall, self.lookup, self.uid, self.row_uid, self.refs = money, recall, lookup, uid, row_uid, refs
        self.short = short or {}     # стан -> сусіди (до, після), між якими опитування може його не застати
        self.keys = set(rules) | {k for _, k in overrides} | set(containers)      # відомі назви полів
        self.containers, self.sealed = {"", "params"} | set(containers), set(sealed)
        const = [str(v) for r in list(rules.values()) + list(overrides.values()) for v in r.vocab if isinstance(v, str)]
        const += [t.pattern.replace("\\", "") for r in rules.values() for t in r.templates] + list(labels)
        if receipt_items: const += list(receipt_items[0].values()) + [v for vs in receipt_items[1].values() for v in vs] + receipt_items[2].split("|") + ["TextItem", "NewLinetItem"]
        const += list(methods) + list(self.keys)
        self.exempt = {norm(w) for c in const for w in [c] + words(c, 4)}          # цілі слова самого протоколу

    def rule(self, parent, key):
        return self.overrides.get((parent, key)) or self.overrides.get((parent, "*")) or self.rules.get(key) \
            or (self.rules.get("#") if key.isdigit() else None) or UNKNOWN


# ---- Заміни ---------------------------------------------------------------------------------------------------------
class Names:
    """Справжнє значення -> заміна того самого вигляду: довжина, цифри, літери, маска. Одна на весь прогін."""

    def __init__(self): self.map, self.used, self.count = {}, set(), {}

    def get(self, v):
        if not re.search(r"\w", v): return v
        if v not in self.map: self.map[v] = self._alike(v)
        return self.map[v]

    def _alike(self, v):
        form = shape(v)
        while True:
            n = self.count[form] = self.count.get(form, 0) + 1
            out = []
            for c in reversed(form):
                if c == "9": n, r = divmod(n, 10); out.append(str(r))
                elif c in "Aa": n, r = divmod(n, 26); out.append(chr(ord(c) + r))
                else: out.append(c)
            if n:
                raise OverflowError
            s = "".join(reversed(out))
            if s not in self.used and s != v:
                self.used.add(s)
                return s

    def ban(self, bad):
        """Почати заміни заново: ті, що з bad, більше не видаються."""
        self.used.difference_update(self.map.values()); self.used.update(bad)
        self.map.clear(); self.count.clear()


def shape(v):
    return re.sub(r"[^\W\d_]", lambda m: "A" if m[0].isupper() else "a", re.sub(r"\d", "9", v))


def find_tokens(tokens, text):
    """Приватні значення, що трапились у тексті: номери - лише окремим числом, решта - будь-де."""
    return [t for t in tokens if (re.search(r"(?<!\d)%s(?!\d)" % re.escape(t), text) if t.isdigit() else t in text)]


# ---- Читання запису ---------------------------------------------------------------------------------------------------
def parse_wall(s):
    m = re.match(r"(\d{4}-\d\d-\d\d)[T ](\d\d:\d\d:\d\d)(?:\.(\d{1,3}))?", s)
    if not m: raise BadInput("незрозумілий час запису")
    return dt.datetime.fromisoformat("%s %s.%s" % (m[1], m[2], (m[3] or "0").ljust(3, "0")))


def read_jsonl(path, run):
    """Файл комплекту прогону. Обірваний останній рядок - непридатний вхід, а не мовчазний пропуск."""
    with open(path, encoding="utf-8-sig") as f:
        for n, line in enumerate(f, 1):
            if not line.strip(): continue
            try: e = json.loads(line)
            except ValueError: raise BadInput("%s, рядок %d: не JSON" % (path.name, n))
            e["run"] = run
            yield e


LOG_HEAD = re.compile(rb"^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3})\] \[([^\]]*)\] \[\w+\] ", re.M)


def read_component_log(data, steps):
    """Старий текстовий журнал компоненти з трасуванням ПриватБанк JSON -> події формату комплекту.

    Рядок RX - одне читання сокета, а не кадр. Кадр закінчується байтом 0x00; без нього він неповний."""
    heads = list(LOG_HEAD.finditer(data))
    out, buf, chunks, asked, start = [], b"", 0, 0, None
    begin = None
    for i, h in enumerate(heads):
        rec = data[h.end():heads[i + 1].start() if i + 1 < len(heads) else len(data)]
        rec = re.sub(rb"\r?\n\Z", b"", rec)
        wall = parse_wall(h[1].decode())
        m = re.match(rb"\[[^\]]*\] (TX|RX) ", rec) if b"ECRPrivatJSON" in rec[:40] else None
        text = rec if b"TransportTCP" in rec[:40] else b""
        port = re.search(rb":(\d{1,5})$", text)
        e = None
        if m:
            body = rec[m.end():]
            if m[1] == b"TX": e = {"ev": "tx", "hex": body.hex()}
            else:
                buf += body; chunks += 1
                while b"\0" in buf:
                    one, buf = buf.split(b"\0", 1)
                    out.append(_log_event({"ev": "rx", "state": "frame", "raw": one, "len": len(one), "chunks": chunks}, wall))
                    chunks = 1 if buf else 0
        elif "Подключение к".encode() in text: begin = wall
        elif "Успешно подключено".encode() in text and port:
            e = {"ev": "connect", "port": int(port[1]), "error": None, "ms": int((wall - (begin or wall)).total_seconds() * 1000)}
        elif "закрыто удаленной стороной".encode() in text: e = {"ev": "close", "by": "peer"}
        elif "Закрытие TCP-соединения".encode() in text: e = {"ev": "close", "by": "script"}
        if buf and e and e["ev"] in ("connect", "close"):       # залишок обірваного кадру не належить наступному з'єднанню
            out.append(_log_event({"ev": "rx", "state": "incomplete", "raw": buf, "len": len(buf), "chunks": chunks}, wall)); buf, chunks = b"", 0
        if e: out.append(_log_event(e, wall))
        last = wall
    if buf: out.append(_log_event({"ev": "rx", "state": "incomplete", "raw": buf, "len": len(buf), "chunks": chunks}, last))
    if not any(e["ev"] == "tx" for e in out): raise BadInput("у журналі немає трасування обміну (TX/RX)")
    return _assign_cases(out, steps)


def _log_event(e, wall):
    e["wall"] = wall
    return e


def _assign_cases(events, steps):
    """steps: [[крок сценарію, номер його першого запиту]], запити рахуються без опитувань стану."""
    from . import rules_privat
    n, case, first = 0, steps[0][0], events[0]["wall"]
    run = 1
    for e in events:
        if e["ev"] == "tx":
            data, _ = rules_privat.PROTOCOL.unframe(bytes.fromhex(e["hex"]))
            if rules_privat.PROTOCOL.poll(_json(data)) is None:
                n += 1
                for k, (name, at) in enumerate(steps, 1):
                    if n == at: case, run = name, k
        e["case"], e["run"] = case, run
        e["t"] = int((e["wall"] - first).total_seconds() * 1000)
    if n < steps[-1][1]: raise BadInput("запитів у журналі менше, ніж у переліку кроків")
    return events


def _json(data):
    try: return json.loads(data)
    except (ValueError, UnicodeDecodeError): return None


# ---- Очищення ---------------------------------------------------------------------------------------------------------
class Anonymizer:
    def __init__(self, proto):
        self.p, self.names, self.warnings = proto, Names(), {}
        self.secrets, self.plain = set(), set()     # plain - дати й час: порівнюються як є, без нормалізації
        self.kinds = {}                             # справжнє значення -> його рід: повідомлення про витік значень не називає
        self.sealed, self.known = 0, set()          # known - числа, які й так випливають з еталона
        self.shift, self.real_times, self.new_times, self.now = dt.timedelta(0), set(), set(), None

    # -- вхід --
    def run(self, events):
        """Сирі події -> очищені. Двічі: спершу зібрати всі заміни, потім записати.

        Заміна, у якій check побачив би справжнє значення того самого прогону, - випадковий збіг: власного змісту вона не
        має (лише вигляд і лічильник). Така відкидається, і прохід повторюється. Кількість спроб обмежена: далі вирішує check."""
        events = [self._decode(e) for e in events if e["ev"] in ("connect", "close", "tx", "rx")]
        if not any(e["ev"] == "rx" for e in events): raise BadInput("у записі немає жодної відповіді термінала")
        for e in events: self._prime(e.get("json"))
        first = events[0]["wall"].replace(second=0, microsecond=0)     # цілі хвилини: на чеку час без секунд
        for _ in range(100):
            for e in events: self._merchants(e.get("json"))
            for hour in range(24):
                self.shift, self.real_times, self.new_times = BASE + dt.timedelta(hours=hour) - first, set(), set()
                for e in events: self._event(e)
                if not self.real_times & self.new_times: break
            self.warnings.clear()
            steps = {}
            for e in events:
                names = steps.setdefault(e["case"], {})
                n = names.setdefault(e["run"], len(names) + 1)
                e["step"] = e["case"] if n == 1 else "%s#%d" % (e["case"], n)
            out = [self._event(e) for e in events]
            wanted = list(self._wanted())
            clash = {r for r in self.names.map.values() if any(self._hit(s, r, norm(r)) for s in wanted)}
            if not clash: break
            self.names.ban(clash)
        return squash(out, self.p)

    def _decode(self, e):
        e = dict(e)
        if not isinstance(e["wall"], dt.datetime): e["wall"] = parse_wall(e["wall"])
        if e["ev"] == "tx":
            data, e["facts"] = self.p.unframe(bytes.fromhex(e["hex"]))
            e["json"], e["size"], e["data"] = _json(data), len(data), data
        elif e["ev"] == "rx" and e.get("state") == "frame":
            raw = e["raw"] if "raw" in e else e["body"].encode()
            e["json"], e["size"], e["data"] = _json(raw), len(raw), raw
        return e

    def _prime(self, o, key=None):
        if isinstance(o, dict):
            for k, v in o.items(): self._prime(v, k)
        elif isinstance(o, list):
            for v in o: self._prime(v, key)
        elif isinstance(o, str):
            self.names.used.add(o)                   # заміна не сміє збігтися зі справжнім значенням цього ж прогону

    def _merchants(self, o, key=None):
        """Номери мерчанта - першими: за ними впізнається маска, злита з серійним номером у version."""
        if isinstance(o, dict):
            for k, v in o.items(): self._merchants(v, k)
        elif isinstance(o, list):
            for v in o: self._merchants(v, key)
        elif isinstance(o, str) and key in self.p.prime and len(o) > 3: self._link(o)

    def _event(self, e):
        self.now = e["wall"]
        r = {"ev": e["ev"], "run": e["run"], "case": self._case(e["case"]), "step": self._case(e.get("step", e["case"])), "t": int(e["t"]),
             "wall": (e["wall"] + self.shift).isoformat(timespec="milliseconds")}
        if isinstance(e.get("link"), int): r["link"] = e["link"]        # котрий хендшейк у цьому запуску комплекту
        if e["ev"] == "connect":
            for k in ("port", "ms"): r[k] = e.get(k) if type(e.get(k)) is int else None
            r["error"] = e.get("error") if e.get("error") is None or e["error"] in NET_ERRORS else self._hide(e["error"], "error")
        elif e["ev"] == "close":
            r["by"] = e.get("by") if e.get("by") in ("script", "peer") else "script"
        elif e["ev"] == "tx":
            r.update(e["facts"])
            r["len"] = e["size"]
            self._body(r, e)
        else:
            r["state"] = e["state"] if e["state"].replace("error:", "") in ["frame", "incomplete", "closed"] + NET_ERRORS else "error"
            for k in ("len", "bytes"):
                if isinstance(e.get(k), int): r[k] = e[k]
            for k in ("lrcOk", "jsonOk"):
                if isinstance(e.get(k), bool): r[k] = e[k]
            for k in ("extra", "skipped"):
                if e.get(k): r[k] = int(e[k])
            if e["state"] == "frame":
                self._body(r, e)
            else:
                head = (e.get("raw") or b"").decode("utf-8", "replace")
                m = re.match(r'\{"method":"(\w+)"', head)
                label = m[1] if m else e.get("label")
                if label in self.p.methods: r["label"] = label
                for k, v in re.findall(r'"(\w+)":"((?:[^"\\]|\\.)*)"?', head): self.value(self.p.rule("params", k), v, k)
        return r

    @staticmethod
    def _case(name):
        case, _, n = str(name).partition("#")
        return name if CASE_RX.fullmatch(case) and (not n or n.isdigit()) else "?"

    def _body(self, r, e):
        text = e["data"].decode("utf-8", "replace")
        if e["json"] is None:
            r["raw"] = {MARK: "bytes", "len": e["size"]}
            m = re.fullmatch(r'\{"method":"(\w+)"\}?', text)          # навмисно битий запит комплекту: дані відомі
            if not (m and m[1] in self.p.methods): return
        else:
            r["json"] = self.clean(e["json"], "")
            data = dump(r["json"])
            r["verbatim"] = data == text
            if '"empty":false' in data: r.pop("len", None)       # різниця довжин видала б довжину схованого імені
            if '"%s":' % MARK in data: return
        if not self.p.frame: return
        if "json" not in r or r["verbatim"]: r["hex"] = e["hex"] if e["ev"] == "tx" else self.p.frame(e["data"]).hex()
        else: r["hex"] = self.p.frame(data.encode()).hex()
        if e["ev"] == "rx" and r["verbatim"] and e.get("lrc") and r["hex"][-2:] != e["lrc"]: raise BadInput("LRC кадру не збігається із записом")

    # -- значення --
    def clean(self, o, parent):
        if isinstance(o, dict):
            r = {}
            for i, (k, v) in enumerate(o.items(), 1):
                # Незнайому назву лишаємо, лише де назви дає протокол; у незнайомому об'єкті ключем може бути й ім'я чи номер.
                known = k in self.p.keys or (re.fullmatch(r"\d{1,2}", k) and "#" in self.p.keys)
                if not known and (parent not in self.p.containers or self.sealed or not KEY_RX.fullmatch(k)
                                  or (norm(k) in self.secrets and norm(k) not in self.p.exempt)):
                    self._secret(k, "назва поля"); self._warn("назва поля", parent); k = "~key%d" % i
                    r[k] = self.value(UNKNOWN, v, k)
                else: r[k] = self.value(UNKNOWN if self.sealed else self.p.rule(parent, k), v, k)
            if self.p.derived and not self.sealed: self._derived(o, r)
            return r
        return self.value(UNKNOWN, o, parent)

    def _derived(self, o, r):
        """Підсумок, що дорівнює сумі рядків журналу того самого звіту, нового не каже, якщо самі рядки лишились як є.
        Хоч одну суму рядка замінено - підсумок видав би її відніманням, тож лишається схованим."""
        totals = self.p.derived(o)
        whole = totals == self.p.derived(r)
        for k, v in totals.items():
            if not isinstance(r.get(k), dict): continue
            if whole and o[k] == v: r[k] = v; self.known.add(norm(v))
            else: self._warn("підсумок, що не випливає з рядків,", k)

    def value(self, rule, v, key):
        """Значення за правилом. Піддерево sealed ховається цілком: чужі програми на терміналі - справа клієнта."""
        inside = key in self.p.sealed and isinstance(v, (dict, list))
        self.sealed += inside
        try: return self._value(rule, v, key)
        except OverflowError: return self._hide(v, key)
        finally: self.sealed -= inside

    def _value(self, rule, v, key):
        if isinstance(v, dict): return self.clean(v, key)
        if isinstance(v, list): return [self.value(rule, x, key) for x in v]
        if v is None or v == "": return v
        k = rule.kind
        if k in ("keep", "text", "amount", "varies") and rule.allows(v): return v
        if k == "text" and isinstance(v, str):
            for t in rule.templates:
                m = t.fullmatch(v)
                if m: return self._groups(v, m)
        if k in ("link", "amount") and isinstance(v, str): return self._link(v)
        if k == "secret": self._secret(str(v)); return self._secret_mark(v)
        if k == "varies": self._secret(str(v)); return {MARK: _type(v)}
        if k == "cause" and re.fullmatch(r"(Task\[[A-Za-z]{1,40}\]|[A-Za-z]{1,40})@[0-9a-f]+", str(v)): return v.split("@")[0] + "@0"
        if k in ("date", "time") and isinstance(v, str):
            s = self._moment(k, v)
            if s: return s
        if k == "receipt" and isinstance(v, str): return self._receipt(v)
        if k == "ad" and isinstance(v, str):
            if rule.allows(v): return v
            inner = _json(v)
            if isinstance(inner, dict): return {MARK: "json", "json": self.clean(inner, key)}
        if k == "version" and isinstance(v, str):
            m = self.p.version.fullmatch(v)
            if m: return v[:m.start(1)] + self._glued(m[1])
        return self._hide(v, key)

    def _secret_mark(self, v):
        r = {MARK: _type(v), "empty": False}
        if isinstance(v, str) and not v.strip(): r["blank"] = True
        return r

    def _hide(self, v, key):
        """Поле без правила або значення поза переліком: тип і довжина, плюс попередження."""
        if not isinstance(v, bool): self._secret(str(v))
        self._warn("значення", key)
        r = {MARK: _type(v)}
        if not isinstance(v, bool): r["len"] = len(str(v))
        return r

    def _warn(self, what, key):
        key = key if key in self.p.keys or KEY_RX.fullmatch(key or "") else "?"
        self.warnings[(what, key)] = self.warnings.get((what, key), 0) + 1

    def _note(self, found, kind, *values):
        """Значення на перевірку витоку: found - self.secrets або self.plain."""
        for v in values:
            if v: found.add(v); self.kinds.setdefault(v, kind)

    def _secret(self, s, kind="значення"):
        self._note(self.secrets, kind, norm(s))
        for w in words(s): self._note(self.secrets, "число" if w.isdigit() else "слово", norm(w))

    def _link(self, v):
        s = self.names.get(v)
        if s != v:
            self._note(self.secrets, "номер", norm(v))
            if re.search(r"[*xX•]{3,}", v): self._note(self.secrets, "цифри картки", *re.findall(r"\d{4,}", v))      # відкриті цифри маски картки
        return s

    def _groups(self, v, m):
        out, at = "", 0
        for i in range(1, m.re.groups + 1):
            out += v[at:m.start(i)] + self._link(m[i]); at = m.end(i)
        return out + v[at:]

    def _glued(self, s):
        """«Маска мерчанта + серійний номер» без розділювача: маску впізнаємо за відомим номером мерчанта."""
        for known in sorted(self.names.map, key=len, reverse=True):
            if len(known) > 3 and s.startswith(known) and s != known: return self._link(known) + self._link(s[len(known):])
        return self._link(s)

    def _moment(self, kind, v):
        """Дата й час зсуваються на ту саму величину, що й час запису: інтервали й розбіжність годинників лишаються."""
        try:
            if kind == "date":
                f = "%d.%m.%Y" if "." in v else "%d/%m/%Y"
                d = dt.datetime.strptime(v, f)
                self._note(self.plain, "дата", v, d.strftime("%Y%m%d"), d.strftime("%Y-%m-%d"))
                return (dt.datetime.combine(d, self.now.time()) + self.shift).strftime(f)
            t = dt.datetime.strptime(v, "%H:%M:%S")
        except ValueError: return None
        s = (t + self.shift).strftime("%H:%M:%S")
        self.real_times.add(v); self.new_times.add(s); self._note(self.plain, "час", v)
        return s

    def _receipt(self, v):
        """Чек у git не йде: довжина, вигляд і перелік рядків-міток з відомого переліку."""
        items = _json(v)
        if isinstance(items, list):
            form, parts = "json", [str(i.get("text", "")) for i in items if isinstance(i, dict) and i.get("type") == "TextItem"]
        elif v.lstrip().startswith("<"):
            form, parts = "markup", re.split(r"<[^>]*>", v)
        else: form, parts = "text", re.split(r"\n|\.{4,}", v)
        labels, other = [], 0
        rx = re.compile("|".join(re.escape(x) for x in sorted(self.p.labels, key=len, reverse=True)))
        for part in parts:
            found = rx.findall(part)
            labels += found
            rest = rx.sub(" ", part)
            for w in words(re.sub(r"(?<=\w)-\s*(?=\w)", "", rest)):      # слово, перенесене дефісом
                self._note(self.secrets, "число з чека" if w.isdigit() else "слово з чека", norm(w))
            if part.strip() and not found: other += 1
        r = {MARK: "receipt", "form": form, "len": len(v), "labels": labels, "other": other}
        if form == "json" and self.p.receipt_items: r["text"] = dump([self._receipt_item(i) for i in items if isinstance(i, dict)])
        return r

    def _receipt_item(self, item):
        """Рядок чека за переліком дозволеного: мітки, замінені номери, зсунутий час. Решта - стала заглушка."""
        names, keep, safe = self.p.receipt_items
        out = {k: v if v in keep[k] else "?" for k, v in item.items() if k in keep and isinstance(v, str)}
        if "?" in out.values(): self._warn("атрибут рядка чека", "receipt")
        if item.get("type") == "DynamicImageItem": out["data"] = "89504e47"         # логотип прибрано, елемент лишено
        if item.get("type") == "NewLinetItem" and item.get("data") == "\n": out["data"] = "\n"
        for f in ("text", "data"):
            if item.get("type") != "TextItem" or not isinstance(item.get(f), str): continue
            s, info = item[f], str(item.get("infoType", ""))
            if info in names: out[f] = names[info]; continue
            slots, rest = [], s
            def hold(new): slots.append(new); return "\0"
            for real, new in sorted(self.names.map.items(), key=lambda x: -len(x[0])): rest = rest.replace(real, "\1%s\1" % new)
            rest = re.sub("\1([^\1]*)\1", lambda m: hold(m[1]), rest)
            m = re.search(r"(\d\d/\d\d/\d{4}) (\d\d:\d\d)", rest)
            if m:
                moved = dt.datetime.strptime(m[0], "%d/%m/%Y %H:%M") + self.shift
                self._note(self.plain, "дата", m[1])
                at = rest[:m.start()].count("\0"); slots.insert(at, moved.strftime("%d/%m/%Y %H:%M")); rest = rest[:m.start()] + "\0" + rest[m.end():]
            bare = re.sub("|".join([re.escape(x) for x in sorted(self.p.labels, key=len, reverse=True)] + [safe, "\0"]), "", rest)
            if re.search(r"\w", bare): out[f] = "ТЕКСТ"; self._warn("рядок чека", "receipt"); continue
            for x in slots: rest = rest.replace("\0", x, 1)
            out[f] = rest
        return out

    # -- вихід --
    def _wanted(self):
        """Справжні значення, які має сенс шукати в результаті."""
        for s in self.secrets | self.plain:
            if s in self.p.exempt or s in self.known or len(s) < 4 or len(set(s)) == 1: continue
            if s.isdigit() and int(s) < 10: continue         # 0001 нічого не розкриває, а перша заміна має саме такий кінець
            yield s

    def _hit(self, s, raw, flat, walls=""):
        """Чи трапилось значення: raw - рядки як є, flat - нормалізовані, walls - часи запису."""
        if s in self.plain: return s in raw or (":" not in s and s in walls)
        if s.isdigit() and len(s) < 6: return bool(re.search(r"(?<![^\W_])%s(?![^\W_])" % s, raw))
        return s in flat

    def check(self, lines, tokens=()):
        """Жодне справжнє значення з замінених полів не трапляється в результаті ніде. Повертає кількість перевірених."""
        out, walls = [], []
        for line in lines:
            e = json.loads(line)
            walls.append(e.pop("wall", ""))         # час запису збираємо самі; у ньому шукаємо лише справжню дату
            if "hex" in e: out.append(bytes.fromhex(e.pop("hex")).decode("utf-8", "replace"))      # у кадрі шукаємо текст, не цифри hex
            _strings(e.pop("json", None), out)
            _strings(e, out, ints=False)                    # довжини, порт і час від старту збираємо самі
        raw, flat, walls = "\n".join(out), "\n".join(map(norm, out)), "\n".join(walls)
        bad, seen = collections.Counter(), 0
        for s in self._wanted():
            seen += 1
            if self._hit(s, raw, flat, walls): bad[self.kinds.get(s, "значення")] += 1
        listed = len(find_tokens(tokens, raw)) + sum(1 for t in tokens if norm(t) in flat and
                                                     (len(norm(t)) >= 6 or re.search(r"(?<![^\W_])%s(?![^\W_])" % re.escape(t), raw, re.I)))
        if listed: bad["з переліку --tokens"] = listed
        if bad:
            kinds = ", ".join("%s - %d" % x for x in sorted(bad.items()))
            raise Leak("справжніх значень у результаті: %d (%s)" % (sum(bad.values()), kinds))
        return seen + len(tokens)


def _type(v):
    return {bool: "bool", int: "int", float: "float", str: "str"}[type(v)]


def _strings(o, out, ints=True):
    if isinstance(o, dict):
        for k, v in o.items(): out.append(k); _strings(v, out, ints and not (MARK in o and k in ("len", "other")))
    elif isinstance(o, list):
        for v in o: _strings(v, out, ints)
    elif isinstance(o, str): out.append(o)
    elif ints and isinstance(o, (int, float)) and not isinstance(o, bool): out.append(str(o))


def squash(events, proto):
    """Однакові опитування стану поспіль - один запис із `repeat`: порядок станів лишається, обсяг ні."""
    out, held, last = [], None, None
    for e in events:
        state = proto.poll(e.get("json")) if e["ev"] in ("tx", "rx") else None
        if last is not None and (e["run"] != last["run"] or state is None): last = None
        if state is None:
            if held: out.append(held); held = None
            out.append(e)
        elif e["ev"] == "tx":
            if held: out.append(held)
            held = e
        elif last is not None and all(last.get(k) == e.get(k) for k in ("json", "state", "lrcOk", "jsonOk", "extra", "skipped")):
            last["repeat"] = last.get("repeat", 1) + 1; last["tLast"] = e["t"]; held = None
        else:
            if held: out.append(held); held = None
            out.append(e); last = e
    if held: out.append(held)
    return out
