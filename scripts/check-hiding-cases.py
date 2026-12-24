"""Приклади приховування tests/data/journal/hiding-cases.json: бік git (спека журналу §5.2.4).

python scripts/check-hiding-cases.py [файл]
Проходить expect.git правилами scripts/live_run і перевіряє, що приховане в журналі не відкрите в git, а кожен
номер картки у файлі - тестовий. expect.journal звіряє hiding_selftest. Код виходу 0 - усе збіглося.
"""
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
from live_run import core, rules_privat, rules_ssi  # noqa: E402

CASES = ROOT / "tests/data/journal/hiding-cases.json"
PROTOCOLS = {"privat": rules_privat.PROTOCOL, "ssi": rules_ssi.PROTOCOL}      # лише в них є правила git
TABLES = {"test", "empty", "text", "zpl"} | set(PROTOCOLS)
PLACES = {"args", "result", "out", "frame", "text"}
CARDS = {"4111111111111111", "5555555555554444"}      # загальновідомі тестові номери; інших у прикладах бути не сміє


def is_mark(v):
    """Позначка без полів усередині: розібраний рядок {"~":"json","json":...} нею не є."""
    return isinstance(v, dict) and core.MARK in v and v[core.MARK] not in v


def git_view(proto, text):
    """Те, що пише анонімайзер для одного кадру."""
    parsed = core._json(text)
    if parsed is None: return {core.MARK: "bytes", "len": len(text.encode())}
    a = core.Anonymizer(proto)
    a.now = core.BASE
    a._prime(parsed)
    a._merchants(parsed)
    return a.clean(parsed, "")


def opened(journal, git, source, whole, path=""):
    """Шляхи, які журнал сховав, а git показав. whole - увесь вихід git рядком."""
    if is_mark(journal):
        if journal[core.MARK] == "more" or source in (None, ""): return
        scalar = isinstance(source, (str, int, float)) and len(str(source)) > 3      # коротке трапиться й випадково
        if git == source or (scalar and str(source) in whole): yield path or "весь кадр"
        return
    if is_mark(git): return
    if isinstance(journal, dict) and journal.get(core.MARK) == "json" and isinstance(source, str):
        inner = core._json(git) if isinstance(git, str) else git.get("json", git) if isinstance(git, dict) else git
        yield from opened(journal["json"], inner, core._json(source), whole, path)
    elif isinstance(journal, dict) and isinstance(git, dict) and isinstance(source, dict):
        for (jk, jv), (gk, gv), (sk, sv) in zip(journal.items(), git.items(), source.items()):
            if jk != sk and gk == sk: yield "%s.%s (назва)" % (path, jk)
            yield from opened(jv, gv, sv, whole, "%s.%s" % (path, jk))
    elif isinstance(journal, list) and isinstance(git, list) and isinstance(source, list):
        for n, (j, g, s) in enumerate(zip(journal, git, source)): yield from opened(j, g, s, whole, "%s[%d]" % (path, n))


def luhn(digits):
    return sum(sum(divmod(int(c) * (1 + n % 2), 10)) for n, c in enumerate(reversed(digits))) % 10 == 0


def strangers(text):
    """Номери карток, цілі чи масковані, яких немає серед тестових. Групи - те саме правило, що в CleanDeviceText."""
    for chain in re.findall(r"[0-9]+(?:[\W_]+[0-9]+)*", text):
        groups = re.findall(r"[0-9]+", chain)
        for i in range(len(groups)):
            digits = ""
            for g in groups[i:]:
                digits += g
                if len(digits) > 19: break
                if len(digits) >= 13 and luhn(digits) and digits not in CARDS: yield digits
    for head, tail in re.findall(r"([0-9]{4,})[*xX•]{3,}([0-9]{4})", text):
        if not any(c.startswith(head) and c.endswith(tail) for c in CARDS): yield "%s***%s" % (head, tail)


def leaves(o):
    if isinstance(o, dict):
        for k, v in o.items(): yield k; yield from leaves(v)
    elif isinstance(o, list):
        for v in o: yield from leaves(v)
    elif not isinstance(o, bool) and o is not None: yield str(o)


def malformed(case):
    """Чому приклад не можна виконати; None - можна."""
    if not isinstance(case, dict) or not isinstance(case.get("name"), str) or "input" not in case: return "немає name чи input"
    if case.get("table") not in TABLES: return "невідома table: %s" % case.get("table")
    if case.get("at") not in PLACES: return "невідоме at: %s" % case.get("at")
    expect = case.get("expect")
    if not isinstance(expect, dict) or "journal" not in expect: return "немає expect.journal"
    if set(expect) - {"journal", "git"}: return "невідомий ключ expect"
    if "git" in expect and (case["table"] not in PROTOCOLS or case["at"] != "frame"):
        return "expect.git є лише в кадрів протоколів"
    return None


def problems(case):
    for text in leaves(case):
        for number in strangers(text): yield "номер картки не з переліку тестових: %s" % number
    if "git" not in case["expect"]: return
    git = git_view(PROTOCOLS[case["table"]], case["input"])
    if git != case["expect"]["git"]:
        yield "git\n    чекали: %s\n    маємо:  %s" % (core.dump(case["expect"]["git"]), core.dump(git))
    source = core._json(case["input"])
    for path in opened(case["expect"]["journal"], git, case["input"] if source is None else source, core.dump(git)):
        yield "приховане в журналі відкрите в git: " + path


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    path = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else CASES
    try: cases = json.loads(path.read_text(encoding="utf-8")).get("cases")
    except (OSError, ValueError, AttributeError) as e: cases = None; print("FAIL файл прикладів не прочитано: %s" % type(e).__name__)
    if not isinstance(cases, list) or not cases:
        print("FAIL прикладів немає: %s" % path)
        return 1
    failed = done = git = 0
    for n, case in enumerate(cases, 1):
        name = case.get("name", "№%d" % n) if isinstance(case, dict) else "№%d" % n
        reason = malformed(case)
        found = [reason] if reason else list(problems(case))
        done += reason is None
        git += reason is None and "git" in case["expect"]
        failed += bool(found)
        print("\n".join("FAIL %s: %s" % (name, x) for x in found) or "PASS %s" % name)
    print("виконано %d з %d" % (done, len(cases)))
    print("expect.git: %d з %d%s" % (git, len(cases), "" if git else " - прикладів немає, звірку з правилами git не виконано"))
    print("ЗБОЇВ: %d" % failed)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
