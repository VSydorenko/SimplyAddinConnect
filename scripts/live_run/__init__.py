"""Живі прогони терміналів: очищення запису для git і порівняння з еталоном (issue #125)."""
import json
import pathlib

from . import core, rules_privat, rules_ssi

PROTOCOLS = {p.PROTOCOL.name: p.PROTOCOL for p in (rules_privat, rules_ssi)}
TOOLS = {"ssi-test/": "ssi", "privat-test/": "privat"}
FILE = "run.jsonl"


def load_raw(path, steps=None):
    """Сирий запис: тека комплекту, один його JSONL або старий текстовий журнал компоненти. Повертає (протокол, події)."""
    path = pathlib.Path(path)
    if path.is_dir():
        files = sorted(path.glob("[0-9][0-9][0-9]-*.jsonl"))
    elif path.suffix == ".jsonl": files = [path]
    elif path.is_file():
        if not steps: raise core.BadInput("для журналу компоненти потрібен перелік кроків (--steps)")
        return PROTOCOLS["privat"], core.read_component_log(path.read_bytes(), steps)
    else: raise core.BadInput("немає такого файла чи теки: %s" % path)
    events = [e for run, f in enumerate(files, 1) for e in core.read_jsonl(f, run)]
    tools = {v for e in events if e["ev"] == "meta" for k, v in TOOLS.items() if str(e.get("tool", "")).startswith(k)}
    if len(tools) != 1: raise core.BadInput("не впізнано протокол: у записі немає події meta з назвою комплекту")
    return PROTOCOLS[tools.pop()], events


def anonymize(path, steps=None, tokens=()):
    """Сирий запис -> (рядки очищеного JSONL, анонімайзер із попередженнями). Витік - виняток core.Leak."""
    proto, events = load_raw(path, steps)
    a = core.Anonymizer(proto)
    clean = a.run(events)
    dropped = {}
    for e in events:
        if e["ev"] not in ("connect", "close", "tx", "rx"): dropped[e["ev"]] = dropped.get(e["ev"], 0) + 1
    dropped = {k: v for k, v in dropped.items() if k in ("answer", "meta", "window", "window-answer", "ledger", "note", "end", "fatal")}
    head = {"ev": "meta", "clean": 1, "protocol": proto.name, "dropped": dropped, "steps": list(dict.fromkeys(e["step"] for e in clean))}
    lines = [core.dump(e) for e in [head] + clean]
    a.checked = a.check(lines, tokens)
    return lines, a


def load_clean(path):
    """Очищений прогін: файл або тека з run.jsonl. None - запис не очищено."""
    path = pathlib.Path(path)
    if path.is_dir(): path = path / FILE
    if not path.is_file() or path.suffix != ".jsonl": return None
    try:
        with open(path, encoding="utf-8") as f: events = [json.loads(x) for x in f if x.strip()]
    except ValueError: raise core.BadInput("%s: не JSONL" % path.name)
    if not events or not isinstance(events[0], dict) or events[0].get("clean") != 1: return None
    if events[0].get("protocol") not in PROTOCOLS: raise core.BadInput("невідомий протокол еталона")
    return PROTOCOLS[events[0]["protocol"]], events[1:]
