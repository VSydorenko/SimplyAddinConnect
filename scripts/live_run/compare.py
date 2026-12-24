"""Порівняння очищеного прогону з еталоном. Одне ядро для обох протоколів: протокол дає лише таблицю правил.

Кожне правило поля з core.py має тут спосіб порівняння; поле без правила порівнюється точно. Змінні значення
(номери) порівнюються за виглядом і за зв'язками: де в еталоні те саме значення, там і в новому записі те саме.
"""
import difflib
import re
from collections import Counter

from .core import MARK, dump, shape


class Report:
    def __init__(self):
        self.diffs, self.skipped, self.missing = [], {}, []

    def diff(self, where, text): self.diffs.append("%s: %s" % (where, text))
    def skip(self, what, n=1): self.skipped[what] = self.skipped.get(what, 0) + n

    @property
    def code(self): return 1 if self.diffs else 3 if self.missing else 0


def compare(proto, etalon, new):
    r = Report()
    old_steps, new_steps = split_steps(etalon, proto), split_steps(new, proto)
    links, blind = Links(), unwritten(etalon)
    states = {}                # усі відповіді на опитування в еталоні: стан, якого крок не має, звіряється з іншим кроком
    for i in (i for xs in old_steps.values() for x in xs for i in x.items if i["kind"] == "states"):
        for s, answers in i["answers"].items(): states.setdefault(s, []).extend(answers)
    names = [{x.name for xs in side.values() for x in xs} for side in (old_steps, new_steps)]
    for case in list(dict.fromkeys(list(old_steps) + list(new_steps))):
        a, b = old_steps.get(case, []), new_steps.get(case, [])
        if not a: r.missing.append("крок %s: немає в еталоні (у записі %d)" % (case, len(b))); continue
        if not b: r.missing.append("крок %s: є в еталоні, немає в записі" % case); continue
        used = [0] * len(a)
        for i, y in enumerate(b):
            # Скасування різних оплат - різні виконання: пара та, що стосується тієї самої оплати, інакше за порядком.
            j = next((k for k, x in enumerate(a) if y.about and x.about == y.about), min(i, len(a) - 1))
            where = case if len(b) == 1 else "%s №%d" % (case, i + 1)
            Step(proto, r, links, where, used[j], blind, names, states).run(*recalled(proto, r, where, a[j], y))
            used[j] += 1
        if 0 in used: r.skip("крок %s: зайві виконання в еталоні" % case, used.count(0))
    links.report(r)
    return r


class Run:
    """Одне виконання кроку. about - крок, чиєї операції воно стосується (для скасування й повернення); before - остання
    проведена перед ним операція: саме її показує GetLastResult, доки крок не провів власної."""

    def __init__(self, case, items): self.case, self.items, self.about, self.before, self.name = case, items, None, None, case


def split_steps(events, proto):
    """Крок сценарію -> його виконання; елементи виконання - tx / rx / states."""
    runs = {}
    for e in events:
        if e["ev"] in ("connect", "close", "tx", "rx"): runs.setdefault((e["run"], e["case"], e.get("link", 0)), []).append(e)
    out, owner, refs, last = {}, {}, {}, None
    for (_, case, _), es in runs.items():
        x = Run(case, to_items(es, proto))
        x.before = last
        for i, e in enumerate(es):
            p, method = _params(e), _method(e)
            if e["ev"] == "tx" and method in proto.money:
                x.about = x.about or next((refs[p[k]] for k in proto.refs if p.get(k) in refs), None)
                if x.about: x.name = "%s(%s)" % (case, x.about)
                if p.get(proto.uid): owner.setdefault(p[proto.uid], x.name)
                reply = next((z for z in es[i + 1:] if z["ev"] == "rx" and _method(z) == method), None)
                if reply is None or not reply["json"].get("error"): last = x.name
            elif e["ev"] == "rx" and p.get(proto.uid) in owner:
                for k in proto.refs:
                    if p.get(k): refs.setdefault(p[k], owner[p[proto.uid]])
        if any(i["kind"] == "rx" for i in x.items): out.setdefault(case, []).append(x)
    for x in (x for xs in out.values() for x in xs):
        for i in x.items: i["owner"] = owner
    return out


def _params(e):
    p = e["json"].get("params") if isinstance(e.get("json"), dict) else None
    return p if isinstance(p, dict) else {}


def _method(e): return e["json"].get("method") if isinstance(e.get("json"), dict) else None


def recalled(proto, r, where, x, y):
    """Результат попередньої операції порівнюється, лише коли попередня та сама: інакше різний хід прогону, а не термінал."""
    if x.before == y.before: return x.items, y.items
    def rest(items):
        out, own = [], False
        for i, it in enumerate(items):
            if it["kind"] == "tx" and _method(it["e"]) in proto.money:
                reply = next((z["e"] for z in items[i + 1:] if z["kind"] == "rx" and _method(z["e"]) == _method(it["e"])), None)
                own = own or reply is None or not reply["json"].get("error")
            if own or it["kind"] not in ("tx", "rx") or _method(it["e"]) not in proto.recall: out.append(it)
        return out
    r.skip("%s: результат попередньої операції - в еталоні %s, у записі %s" % (where, x.before or "немає", y.before or "немає"))
    return rest(x.items), rest(y.items)


def to_items(events, proto):
    """Опитування стану поспіль - один елемент: порядок РІЗНИХ станів. Скільки разів опитували, залежить від людини."""
    items, polls = [], None
    for e in events:
        if e["ev"] in ("connect", "close"):
            if e["ev"] == "close" and e.get("by") == "peer": items.append({"kind": "peer-close"})
            elif e.get("error"): items.append({"kind": "refused"})
            continue
        state = proto.poll(e.get("json"))
        if state is None:
            polls = None
            items.append({"kind": e["ev"], "e": e, "key": key_of(e)})
            continue
        if polls is None:
            polls = {"kind": "states", "seq": [], "answers": {}, "polls": 0, "key": "стани"}
            items.append(polls)
        if e["ev"] == "tx": continue
        polls["polls"] += e.get("repeat", 1)
        if not polls["seq"] or polls["seq"][-1] != state: polls["seq"].append(state)
        same = polls["answers"].setdefault(state, [])
        if not any(x["json"] == e["json"] and facts_of(x) == facts_of(e) for x in same): same.append(e)
    # Опитування без жодної відповіді станів не має.
    return [i for i in items if i["kind"] != "states" or i["seq"]]


# Службові поля пише комплект, а не термінал; журнал компоненти їх не має. Значення - те, що каже «кадр цілий».
RECORDER = {"lrcOk": True, "jsonOk": True, "extra": 0, "skipped": 0}


def facts_of(e):
    """Факти кадру. Очищення пише extra і skipped лише ненульовими, тож немає поля - нуль."""
    f = {k: e.get(k) for k in ("state", "lead0", "term0", "ver", "lrcOk", "jsonOk")}
    return dict(f, extra=e.get("extra", 0), skipped=e.get("skipped", 0))


def unwritten(events):
    """Службові поля, яких джерело не пише взагалі: (подія, поле)."""
    seen = {(e["ev"], k) for e in events for k in RECORDER if k in e}
    return {(ev, k) for ev in ("tx", "rx") for k in ("lrcOk", "jsonOk") if (ev, k) not in seen}


def key_of(e):
    j = e.get("json")
    if not isinstance(j, dict): return "%s %s" % (e["ev"], e.get("label") or e.get("state") or "не JSON")
    p = j.get("params")
    kind = p.get("msgType") if isinstance(p, dict) else None
    return " ".join(str(x) for x in (e["ev"], j.get("method"), kind) if x)


class Links:
    """Зв'язки: те саме значення в еталоні <-> те саме значення в записі. ns розводить зайві виконання кроку."""

    def __init__(self): self.fwd, self.back, self.bad = {}, {}, {}

    def add(self, ns, where, a, b):
        if len(a) < 4 or len(b) < 4: return
        for side, x, y in ((self.fwd, a, b), (self.back, b, a)):
            first = side.setdefault((ns, x), (y, where))
            if first[0] != y:
                text = "в еталоні те саме значення, що в «%s», тут інше" if side is self.fwd else \
                       "тут те саме значення, що в «%s», в еталоні різні"
                self.bad.setdefault((where, first[1]), text % first[1])

    def report(self, r):
        for (where, _), text in self.bad.items(): r.diff(where, "зв'язок порушено: " + text)


class Step:
    def __init__(self, proto, r, links, where, ns, blind, names, known):
        self.p, self.r, self.links, self.where, self.ns, self.blind, self.names, self.known = proto, r, links, where, ns, blind, names, known

    def run(self, a, b):
        for kind, text in (("peer-close", "з'єднання закрив термінал"), ("refused", "невдалі спроби з'єднання")):
            n, m = sum(i["kind"] == kind for i in a), sum(i["kind"] == kind for i in b)
            if n != m: self.r.skip("%s: %s, в еталоні %d, у записі %d" % (self.where, text, n, m))
        self.owners = [next((i["owner"] for i in side), {}) for side in (a, b)]
        a, b = self._asked(self._settled(a, False), 0), self._asked(self._settled(b, True), 1)
        ka, kb = [i["key"] for i in a], [i["key"] for i in b]
        for op, i1, i2, j1, j2 in difflib.SequenceMatcher(None, ka, kb, autojunk=False).get_opcodes():
            if op == "equal":
                for x, y in zip(a[i1:i2], b[j1:j2]): self._item(x, y)
                continue
            if any("incomplete" in str(x.get("e", {}).get("state")) for x in a[i1:i2]):
                self._uncovered(a[i1:i2])
                for k in kb[j1:j2]: self.r.missing.append("%s: немає з чим порівняти %s" % (self.where, k))
                continue
            if self.p.name == "privat" and set(ka[i1:i2] + kb[j1:j2]) == {"стани"}:
                one = (a[i1:i2] + b[j1:j2])[0]["seq"]
                # Один стан: відповідь могла випередити опитування. Кілька станів - це хід операції, якого інший бік не має.
                if len(one) == 1:
                    self.r.skip("%s: стани опитано лише з одного боку" % self.where)
                    for y in b[j1:j2]: self._answers({}, y["answers"])
                else: self.r.diff(self.where, "стани операції лише %s: %s" % ("в еталоні" if i1 < i2 else "у записі", ">".join(one)))
                continue
            for k in ka[i1:i2]: self.r.diff(self.where, "немає на своєму місці: " + k)
            for k in kb[j1:j2]: self.r.diff(self.where, "зайве на цьому місці: " + k)

    def _asked(self, items, side):
        """Крок, що лише перепитує старі операції за номером: запит називається за операцією, а не за порядком."""
        if not self.p.lookup or any(i["kind"] == "tx" and _method(i["e"]) in self.p.money for i in items): return items
        out, name, skip = [], None, False
        for i in items:
            if i["kind"] in ("tx", "rx") and _method(i["e"]) == self.p.lookup:
                if i["kind"] == "tx": name, skip = self._origin(_params(i["e"]).get(self.p.uid), side)
                if skip: continue
                if name: i = dict(i, key="%s (%s)" % (i["key"], name))
            out.append(i)
        return out

    def _origin(self, uid, side):
        """Операція, якій належить номер, і чи пропустити її: в іншому записі такої операції немає."""
        name = self.owners[side].get(uid)
        skip = bool(name) and name not in self.names[1 - side]
        if skip: self.r.skip("%s: операція %s, %s" % (self.where, name, ("у записі її немає", "в еталоні її немає")[side]))
        return name, skip

    def _uncovered(self, items):
        for x in items:
            self.r.missing.append("%s: в еталоні кадр неповний (%s)" % (self.where, x["e"].get("label", "?")))

    def _settled(self, items, new):
        """ПриватБанк: стан після відповіді операції залежить від миті опитування, тож у порівняння не йде."""
        items = [i for i in items if i["kind"] in ("tx", "rx", "states")]
        if self.p.name != "privat": return items
        out, busy = [], 0
        for i in items:
            if i["kind"] in ("tx", "rx") and "ServiceMessage" not in i["key"]: busy = 1 if i["kind"] == "tx" else 0
            if i["kind"] == "states" and not busy:
                self.r.skip("%s: стани після відповіді" % self.where, len(i["seq"]))
                if new: self._answers({}, i["answers"])
                continue
            out.append(i)
        return out

    def _item(self, x, y):
        if x["kind"] == "states": return self._states(x, y)
        ex, ey = x["e"], y["e"]
        where = "%s / %s" % (self.where, x["key"])
        if ex.get("state") == "incomplete" or ey.get("state") == "incomplete":
            self.r.skip("%s: неповний кадр" % where)
            if ey.get("state") != "incomplete": self._uncovered([x])
            elif ex.get("state") != "incomplete": self.r.missing.append("%s: у записі кадр неповний" % where)
            return
        self._facts(where, ex, ey)
        self._value(where, "", "", ex.get("json"), ey.get("json"))

    def _facts(self, where, ex, ey):
        a, b = facts_of(ex), facts_of(ey)
        for k in a:
            if a[k] is None and (ex["ev"], k) in self.blind and b[k] in (None, RECORDER[k]):
                if b[k] is not None: self.r.skip("%s: службове поле запису, джерело еталона його не пише" % k)
            elif a[k] != b[k]: self.r.diff(where, "%s кадру: %s -> %s" % (k, a[k], b[k]))

    def _states(self, x, y):
        a, b = x["seq"], y["seq"]
        if a != b:
            if self._firm(a) == self._firm(b): self.r.skip("%s: короткий стан застало не кожне опитування" % self.where)
            else: self.r.diff(self.where, "порядок станів: %s -> %s" % (">".join(a), ">".join(b)))
        if x["polls"] != y["polls"]: self.r.skip("%s: кількість опитувань стану %d і %d" % (self.where, x["polls"], y["polls"]))
        self._answers(x["answers"], y["answers"])

    def _answers(self, own, new):
        """Вміст відповідей на опитування: проти того самого кроку, а якщо він стану не має - проти іншого кроку еталона."""
        for s, answers in new.items():
            known = own.get(s) or self.known.get(s)
            if not known: self.r.diff(self.where, "стан %s, якого в еталоні немає" % s); continue
            for e in answers:
                twin = next((k for k in known if k["json"] == e["json"]), known[0])      # та сама відповідь, інакше перша
                where = "%s / стан %s" % (self.where, s)
                self._facts(where, twin, e); self._value(where, "", "", twin["json"], e["json"])

    def _firm(self, seq):
        """Порядок станів без коротких на їхніх місцях (таблиця short протоколу). Короткий стан деінде лишається."""
        out = []
        for i, s in enumerate(seq):
            around = (seq[i - 1] if i else None, seq[i + 1] if i + 1 < len(seq) else None)
            if around not in self.p.short.get(s, ()) and (not out or out[-1] != s): out.append(s)
        return out

    # -- значення --
    def _value(self, where, parent, key, a, b):
        at = "%s / %s" % (where, key) if key else where
        marks = isinstance(a, dict) and MARK in a, isinstance(b, dict) and MARK in b
        if isinstance(a, dict) and isinstance(b, dict) and not any(marks):
            for k in a:
                if k not in b: self.r.diff(where, "зникло поле %s" % k)
                else: self._value(where, key, k, a[k], b[k])
            for k in b:
                if k not in a: self.r.diff(where, "нове поле %s" % k)
            return
        rule = self.p.rule(parent, key)
        if isinstance(a, list) and isinstance(b, list):
            if key == "transactions":       # журнал зміни: рядок впізнаємо за операцією, а не за порядком
                rows = [[(n, x) for x in side for n, skip in [self._origin(x.get(self.p.row_uid), k)] if not skip] for k, side in enumerate((a, b))]
                if [n for n, _ in rows[0]] != [n for n, _ in rows[1]]:
                    self.r.diff(at, "операції журналу: %s -> %s" % tuple(", ".join(map(str, (n for n, _ in x))) for x in rows))
                for (_, x), (_, y) in zip(*rows): self._value(where, parent, key, x, y)
                return
            elif len(a) != len(b): self.r.diff(at, "елементів %d -> %d" % (len(a), len(b)))
            for x, y in zip(a, b): self._value(where, parent, key, x, y)
            return
        if a == "" or b == "" or a is None or b is None:
            if a != b or type(a) is not type(b): self.r.diff(at, "%s -> %s" % (self._show(a), self._show(b)))
            return
        ta, tb = _kind(a), _kind(b)
        if ta != tb: self.r.diff(at, "інший тип: %s -> %s" % (ta, tb)); return
        getattr(self, "_" + rule.kind)(at, rule, a, b)

    @staticmethod
    def _show(v): return dump(v) if len(dump(v)) <= 120 else dump(v)[:117] + "..."

    def _exact(self, at, a, b):
        if a != b: self.r.diff(at, "%s -> %s" % (self._show(a), self._show(b)))
        elif isinstance(a, dict): self.r.skip("%s: значення сховано, звірено лише тип і довжину" % at.split(" / ")[-1])

    def _keep(self, at, rule, a, b): self._exact(at, a, b)

    def _unknown(self, at, rule, a, b): self._exact(at, a, b)

    def _text(self, at, rule, a, b):
        if isinstance(a, str) and isinstance(b, str):
            for t in rule.templates:
                m, n = t.fullmatch(a), t.fullmatch(b)
                if m and n:
                    for i, (x, y) in enumerate(zip(m.groups(), n.groups()), 1): self._link("%s [%d]" % (at, i), rule, x, y)
                    return
        self._exact(at, a, b)

    def _link(self, at, rule, a, b):
        if isinstance(a, dict) or isinstance(b, dict): return self._exact(at, a, b)
        same = len(a) == len(b) if rule.loose else shape(a) == shape(b)
        if not same: self.r.diff(at, "інший вигляд: %s -> %s" % (shape(a), shape(b)))
        self.r.skip("%s: номер, звірено вигляд і зв'язки" % at.split(" / ")[-1])
        self.links.add(self.ns, at, a, b)

    def _amount(self, at, rule, a, b):
        if a == b: return
        if a in rule.vocab or b in rule.vocab or shape(str(a)) != shape(str(b)): self._exact(at, a, b)
        else: self.r.skip("%s: чужа сума" % at.split(" / ")[-1])

    def _date(self, at, rule, a, b):
        if isinstance(a, dict) or isinstance(b, dict): return self._exact(at, a, b)
        if shape(a) != shape(b): self.r.diff(at, "інший запис: %s -> %s" % (shape(a), shape(b)))
        self.r.skip("%s: звірено лише запис" % at.split(" / ")[-1])

    _time = _date

    def _hidden(self, at, rule, a, b):
        self.r.skip("%s: звірено лише тип і порожність" % at.split(" / ")[-1])

    _varies = _hidden

    def _secret(self, at, rule, a, b):
        if a.get("blank") != b.get("blank"): self.r.diff(at, "%s -> %s" % (self._show(a), self._show(b)))
        self._hidden(at, rule, a, b)

    def _cause(self, at, rule, a, b): self.r.skip("%s: внутрішня діагностика" % at.split(" / ")[-1])

    def _version(self, at, rule, a, b):
        if isinstance(a, dict) or isinstance(b, dict): return self._exact(at, a, b)
        (x, m), (y, n) = a.split(" ", 1), b.split(" ", 1)
        if x != y: self.r.diff(at, "версія ПЗ: %s -> %s" % (x, y))
        self._link(at, rule, m, n)

    def _ad(self, at, rule, a, b):
        if isinstance(a, dict) and isinstance(b, dict) and "json" in a and "json" in b: self._value(at, "", "", a["json"], b["json"])
        else: self._exact(at, a, b)

    def _receipt(self, at, rule, a, b):
        if not (isinstance(a, dict) and isinstance(b, dict)): return self._exact(at, a, b)
        for k in ("form", "labels"):
            if a[k] != b[k]: self.r.diff(at, "чек, %s: %s -> %s" % (k, a[k], b[k]))
        self.r.skip("%s: звірено рядки-мітки, текст і довжину - ні" % at.split(" / ")[-1])


def _kind(v):
    if isinstance(v, dict): v = v.get(MARK, "dict"); return {"receipt": "str", "json": "str"}.get(v, v)
    return type(v).__name__


def render(r, etalon_name):
    out = ["Еталон: " + etalon_name, "", "Різниці: %d" % len(r.diffs)]
    out += ["  - %s%s" % (x, " (%d)" % n if n > 1 else "") for x, n in Counter(r.diffs).items()]
    out += ["", "Немає з чим порівняти: %d" % len(r.missing)] + ["  - " + x for x in r.missing]
    out += ["", "Не порівнювалось:"] + ["  - %s%s" % (k, " (%d)" % n if n > 1 else "") for k, n in sorted(r.skipped.items())]
    return "\n".join(out)
