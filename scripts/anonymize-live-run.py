#!/usr/bin/env python3
"""Сирий запис живого прогону термінала -> очищений еталон для git.

    python scripts/anonymize-live-run.py <сирий запис> <тека еталона> [--steps <файл>] [--tokens <файл>]

Сирий запис: тека комплекту (NNN-<крок>.jsonl), один такий файл або старий текстовий журнал компоненти
з трасуванням ПриватБанк JSON (нинішній журнал JSONL ще не читається, issue #129).
--steps   для старого журналу компоненти: JSON [[крок сценарію, номер його першого запиту], ...] без опитувань стану.
--tokens  додатковий перелік приватних значень, по одному на рядок, складений незалежно від правил.
Результат - <тека>/run.jsonl. Дозволене лишається зі значенням, решта - іменем, типом і довжиною.
Справжнє значення у виході - нічого не записано.
Код: 0 записано, 1 витік, 2 вхід непридатний.
"""
import argparse
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import live_run
from live_run import core


def main():
    for s in (sys.stdout, sys.stderr): s.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser(description="Очищення запису живого прогону термінала")
    ap.add_argument("raw"); ap.add_argument("out"); ap.add_argument("--steps"); ap.add_argument("--tokens")
    a = ap.parse_args()
    try:
        steps = json.loads(pathlib.Path(a.steps).read_text(encoding="utf-8")) if a.steps else None
        tokens = [x for x in pathlib.Path(a.tokens).read_text(encoding="utf-8").splitlines() if x.strip()] if a.tokens else []
        if a.tokens and not tokens: raise core.BadInput("порожній перелік приватних значень")
        lines, anon = live_run.anonymize(a.raw, steps, tokens)
    except core.Leak as e:
        print("ВИТІК, нічого не записано: %s" % e, file=sys.stderr); return 1
    except (core.BadInput, OSError, ValueError, KeyError, TypeError) as e:
        # Текст винятку може нести дані запису, тому для несподіваних - лише тип.
        print("Вхід непридатний: %s" % (e if isinstance(e, (core.BadInput, OSError)) else type(e).__name__), file=sys.stderr); return 2
    out = pathlib.Path(a.out); out.mkdir(parents=True, exist_ok=True)
    (out / live_run.FILE).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    for (what, key), n in sorted(anon.warnings.items()):
        print("УВАГА: %s поза переліком дозволеного сховано: %s (%d)" % (what, key, n), file=sys.stderr)
    print("Записано подій: %d; перевірено справжніх значень: %d" % (len(lines) - 1, anon.checked))
    return 0


if __name__ == "__main__":
    sys.exit(main())
