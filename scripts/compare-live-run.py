#!/usr/bin/env python3
"""Порівняння нового живого прогону термінала з еталоном.

    python scripts/compare-live-run.py <еталон> <новий запис> [--steps <файл>]

Еталон - очищений прогін (тека з run.jsonl). Новий запис - очищений або сирий; сирий очищується в пам'яті,
тож справжніх значень у звіті немає. --steps - лише для старого журналу компоненти (див. anonymize-live-run.py).
Код: 0 різниць немає, 1 є, 2 вхід непридатний, 3 частину кроків порівняти нема з чим.
"""
import argparse
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import live_run
from live_run import compare, core


def main():
    for s in (sys.stdout, sys.stderr): s.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser(description="Порівняння живого прогону з еталоном")
    ap.add_argument("etalon"); ap.add_argument("new"); ap.add_argument("--steps")
    a = ap.parse_args()
    try:
        old = live_run.load_clean(a.etalon)
        if old is None: raise core.BadInput("еталон має бути очищеним прогоном (run.jsonl від anonymize-live-run.py)")
        new = live_run.load_clean(a.new)
        if new is None:
            steps = json.loads(pathlib.Path(a.steps).read_text(encoding="utf-8")) if a.steps else None
            lines, _ = live_run.anonymize(a.new, steps)
            new = live_run.PROTOCOLS[json.loads(lines[0])["protocol"]], [json.loads(x) for x in lines[1:]]
        if old[0] is not new[0]: raise core.BadInput("протокол запису інший, ніж в еталона")
        r = compare.compare(old[0], old[1], new[1])
    except (core.BadInput, core.Leak, OSError, ValueError, KeyError, TypeError) as e:
        print("Вхід непридатний: %s" % (e if isinstance(e, (core.BadInput, core.Leak, OSError)) else type(e).__name__), file=sys.stderr); return 2
    print(compare.render(r, pathlib.Path(a.etalon).name))
    return r.code


if __name__ == "__main__":
    sys.exit(main())
