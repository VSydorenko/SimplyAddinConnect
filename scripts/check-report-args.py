"""Перелік переглянутих повідомлень: кожен нелітеральний фрагмент тексту, що йде в журнал чи 1С, має запис.

Приймачі: REPORT_*, NEUTRAL_REPORT_*, SetError, AddError, Fail, m_errorCallback і пересилачі ExceptionEnvelope та
logFailure. Пересилач, чиє тіло ставить Foreign на свій перший параметр, позначає сам: його викликачів не
перевіряють і what() у них дозволено. Інакше його виклик - приймач, як решта. Текст повідомлення ділиться
на доданки верхнього рівня; кожен доданок, що не є літералом, мусить мати в tests/data/journal/report-args.json
запис [файл, функція, вираз, кількість, причина]. Причини:
    число, сталий текст, робочий номер, системний текст Windows
    чуже                - доданок стоїть у Foreign(...)
    складено в <місце>  - змінна; Foreign ставлять там, де рядок складають
    пересилання         - параметр пересилача; перевіряються його викликачі
Крім того, кожен what() і description() (текст pugixml) у src/ мусить стояти у Foreign(...).

Ключ "waiting": {задача: [файл або "файл::функція"]} - місця, які перевірить пізніша задача; усе в них
пропущено. Щоб спорожнити свій рядок: видали його, запусти скрипт і для кожного "нема запису" прочитай вираз
у коді, постав Foreign де треба, перенеси рядок [...] у "entries" з причиною.
Перед Foreign простеж, куди рядок іде: якщо повз приймач (OUT-параметр, JSON результату), службові символи там
знімають SplitForeign(...).clean - скрипт цього не бачить.

Скрипт доводить, що виклик переглянуто, а не що вміст змінної безпечний.

Запуск: python scripts/check-report-args.py. Самоперевірка йде при кожному запуску. Код виходу 1 - є FAIL.
"""
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
REGISTRY = ROOT / "tests" / "data" / "journal" / "report-args.json"

REASONS = {"число", "сталий текст", "робочий номер", "системний текст Windows", "чуже", "пересилання"}
PLACE_REASON = "складено в "
WAITING_TASKS = {"4", "5", "7"}
# Fail не конверта: текст - перший аргумент.
MESSAGE_FIRST = {("src/platform/JournalFile.cpp", "Fail")}

LITERAL = r'(?:u8|u|U|L)?R"(?P<delim>[^()\\ \n]{0,16})\(.*?\)(?P=delim)"|(?:u8|u|U|L)?"(?:\\.|[^"\\\n])*"' \
          r"|(?<![0-9A-Fa-f])'(?:\\.|[^'\\\n])+'"
COMMENT = r"//(?:\\\n|[^\n])*|/\*.*?\*/"
MASKED = re.compile(f"(?P<comment>{COMMENT})|{LITERAL}", re.S)
TOKEN = re.compile(f"(?P<skip>{COMMENT}|\\s+)|(?P<literal>{LITERAL})|(?P<word>[A-Za-z_]\\w*|\\d[\\w.']*)"
                   r"|(?P<punct>::|->|\+\+|\+=|--|&&|\|\||<<|==|!=|<=|>=|.)", re.S)
FORWARDERS = ("ExceptionEnvelope", "logFailure")
RECEIVER = re.compile(r"(?<![A-Za-z0-9_])((?:NEUTRAL_)?REPORT_(?:TRACE|DEBUG|INFO|WARN|ERROR)"
                      r"|SetError|AddError|Fail|m_errorCallback|" + "|".join(FORWARDERS) + r")\s*\(")
FOREIGN_TEXT = re.compile(r"(?<![A-Za-z0-9_])(?:what|description)\s*\(\s*\)")
FOREIGN_CALL = re.compile(r"(?<![A-Za-z0-9_])Foreign\s*\(")
NOT_A_FUNCTION = {"if", "for", "while", "switch", "catch"}


def mask(text):
    """Коментарі, літерали й препроцесор - пробілами тієї самої довжини: дужки й імена в них не рахуються."""
    def spaces(m):
        return re.sub(r"[^\n]", " ", m.group(0))
    return re.sub(r"(?m)^[ \t]*#(?:\\\r?\n|[^\n])*", spaces, MASKED.sub(spaces, text))


def functions(code):
    """[(позиція дужки, функція, що діє від неї)]."""
    code = re.sub(r"=\s*\{\}", lambda m: " " * len(m.group(0)), code)   # "= {}" у параметрах - не тіло
    stack, marks, start, parens = [""], [(-1, "")], 0, 0
    for i, ch in enumerate(code):
        if ch in "()":
            parens += 1 if ch == "(" else -1
        elif ch == "{":
            head, name = code[start:i], stack[-1]
            scope = re.search(r"\b(namespace|class|struct|union|enum)\b[^()]*$", head)
            m = re.search(r"([~A-Za-z_][\w:~]*)\s*\(", head)
            if not name and not scope and m and m.group(1) not in NOT_A_FUNCTION:
                name = m.group(1)
            stack.append(name)
            marks.append((i, name))
            if not parens:   # лямбда в списку ініціалізації не обрізає заголовок конструктора
                start = i + 1
        elif ch == "}":
            if len(stack) > 1:
                stack.pop()
            marks.append((i, stack[-1]))
            if not parens:
                start = i + 1
        elif ch == ";" and not parens:
            start = i + 1
    return marks


def closing(code, opened):
    """Позиція дужки, що закриває code[opened]."""
    depth = 0
    for i in range(opened, len(code)):
        depth += {"(": 1, ")": -1}.get(code[i], 0)
        if not depth:
            return i
    return len(code)


def split_top(code, start, end, separator):
    """Відрізки [start, end), розділені separator поза дужками."""
    depth, parts, last = 0, [], start
    for i in range(start, end):
        ch = code[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == separator and not depth:
            if separator == "+" and (code[i - 1] == "+" or code[i + 1:i + 2] in ("+", "=")):
                continue
            parts.append((last, i))
            last = i + 1
    parts.append((last, end))
    return parts


def normalize(text):
    """Вираз без коментарів, із пробілами лише там, де вони значущі: переформатування запису не міняє."""
    out, word = "", False
    for m in TOKEN.finditer(text):
        if m.group("skip"):
            continue
        token = m.group(0)
        is_word = bool(m.group("word") or m.group("literal"))
        if token == "+":
            token = " + "
        elif token == ",":
            token = ", "
        elif word and is_word:
            token = " " + token
        out, word = out + token, is_word
    return out


def is_literal(expr):
    tokens = [m for m in TOKEN.finditer(expr) if not m.group("skip")]
    return all(m.group("literal") or re.match(r"\d|(true|false|nullptr)$", m.group(0)) for m in tokens)


def operands(text, code, start, end):
    """Нелітеральні доданки виразу code[start:end] як (вираз, чи стоїть цілком у Foreign)."""
    while start < end and text[start].isspace():
        start += 1
    while end > start and text[end - 1].isspace():
        end -= 1
    parts = split_top(code, start, end, "+")
    if len(parts) > 1 and len(split_top(code, start, end, "?")) == 1:
        return [op for a, b in parts for op in operands(text, code, a, b)]
    wrapper = re.compile(r"(?:std::(?:u16|w)?string\s*)?\(").match(code, start, end)
    if wrapper and closing(code, wrapper.end() - 1) == end - 1 \
            and len(split_top(code, wrapper.end(), end - 1, ",")) == 1:
        return operands(text, code, wrapper.end(), end - 1)
    expr = normalize(text[start:end])
    if is_literal(expr):
        return []
    foreign = re.compile(r"(?:ServiceTools::)?Foreign\s*\(").match(code, start, end)
    return [(expr, bool(foreign) and closing(code, foreign.end() - 1) == end - 1)]


def message_spans(path, name, spans, text):
    """Аргументи приймача, що є текстом повідомлення."""
    if name.startswith("NEUTRAL_"):
        if len(spans) == 1:
            return spans
        tag = normalize(text[slice(*spans[0])])
        return spans[1:] if is_literal(tag) or re.fullmatch(r"k[A-Z]\w*", tag) else spans
    if name.startswith("REPORT_"):
        return spans
    index = 0
    if name == "AddError" and len(spans) == 4:   # IAddInDefBase::AddError(wcode, джерело, текст, scode)
        index = 2
    elif name == "SetError":   # SetError(код, текст, ...) фасаду; SetError(byFacade, код, текст, ...) ядра
        index = 2 if normalize(text[slice(*spans[0])]) in ("true", "false") else 1
    elif name == "Fail" and (path, name) not in MESSAGE_FIRST:
        index = 1
    return [spans[min(index, len(spans) - 1)]]


def is_declaration(code, at):
    """Перед іменем стоїть тип: це оголошення чи визначення приймача, а не виклик."""
    line = code[max(code.rfind(ch, 0, at) for ch in ";{}\n") + 1:at]
    line = re.sub(r"(?:[A-Za-z_]\w*::)+$", "", line)
    return bool(re.search(r"\b(?!(?:return|else|do|co_return|throw)\b)[A-Za-z_]\w*(?:<[^()]*>)?\s+$", line))


def marks_itself(name, code):
    """Тіло пересилача (функції чи лямбди з цього файла) ставить Foreign на свій перший параметр."""
    m = re.search(rf"\b{name}\s*(?:=\s*\[[^\]]*\]\s*)?\(([^()]*)\)\s*\{{", code)
    param = m and re.search(r"(\w+)\s*(?:=[^,]*)?(?:,|$)", m.group(1))
    if not param:
        return False
    depth, end = 0, m.end() - 1
    for end in range(m.end() - 1, len(code)):
        depth += {"{": 1, "}": -1}.get(code[end], 0)
        if not depth:
            break
    return bool(re.search(rf"\bForeign\s*\(\s*{param.group(1)}\b", code[m.end():end]))


def scan(path, text):
    """Нелітеральні доданки [(функція, вираз, у Foreign)], голі what()/description() [(функція, рядок)],
    кількість викликів приймачів."""
    code = mask(text)
    marks = functions(code)

    def function_at(at):
        return [name for i, name in marks if i < at][-1] or "-"

    found, calls, marking = [], 0, {name for name in FORWARDERS if marks_itself(name, code)}
    covered = [(m.end() - 1, closing(code, m.end() - 1)) for m in FOREIGN_CALL.finditer(code)]
    for m in RECEIVER.finditer(code):
        if is_declaration(code, m.start()):
            continue
        calls += 1
        end = closing(code, m.end() - 1)
        if m.group(1) in marking:
            covered.append((m.end() - 1, end))
            continue
        spans = split_top(code, m.end(), end, ",")
        for span in message_spans(path, m.group(1), spans, text):
            found += [(function_at(m.start()), expr, foreign) for expr, foreign in operands(text, code, *span)]
    bare = [(function_at(m.start()), text.count("\n", 0, m.start()) + 1) for m in FOREIGN_TEXT.finditer(code)
            if not any(a < m.start() < b for a, b in covered)]
    return found, bare, calls


def row(values):
    return json.dumps(values, ensure_ascii=False)


def check(sources, registry):
    """sources: {шлях: текст}. Повертає (помилки, кількість викликів, кількість переглянутих виразів)."""
    errors, calls, found, bare = [], 0, {}, []
    waiting = {}
    for task, places in registry.get("waiting", {}).items():
        if task not in WAITING_TASKS:
            errors.append(f"waiting: невідома задача {task}")
        waiting.update({place: task for place in places})
    used = set()

    def waits(path, function):
        hits = [p for p in (path, f"{path}::{function}") if p in waiting]
        used.update(hits)
        return bool(hits)

    for path in sorted(sources):
        operand_list, bare_list, count = scan(path, sources[path])
        calls += count
        for function, expr, foreign in operand_list:
            if not waits(path, function):
                found.setdefault((path, function, expr), []).append(foreign)
        bare += [f"{path}:{line} ({function})" for function, line in bare_list if not waits(path, function)]
    if not sources or not calls:
        errors.append("порожній набір: жодного файла чи виклику приймача")
    errors += [f"what()/description() поза Foreign: {place}" for place in bare]
    errors += [f"waiting {task}: тут нема чого чекати, прибери {place}"
               for place, task in waiting.items() if place not in used]

    entries = {}
    for entry in registry.get("entries", []):
        if len(entry) != 5:
            errors.append(f"запис не з п'яти полів: {row(entry)}")
            continue
        key = tuple(entry[:3])
        if key in entries:
            errors.append(f"запис повторено: {row(entry)}")
        entries[key] = entry
    for key, flags in sorted(found.items()):
        if key not in entries:
            errors.append(f"нема запису: {row([*key, len(flags), ''])}")
            continue
        count, reason = entries[key][3:]
        if count != len(flags):
            errors.append(f"входжень {len(flags)}, у записі {count}: {row(entries[key])}")
        if reason not in REASONS and not (reason.startswith(PLACE_REASON) and reason[len(PLACE_REASON):].strip()):
            errors.append(f"невідома причина: {row(entries[key])}")
        elif any((reason == "чуже") != foreign for foreign in flags):
            errors.append(f"причина \"чуже\" й Foreign(...) ідуть лише разом: {row(entries[key])}")
    errors += [f"зайвий запис: {row(entries[key])}" for key in sorted(entries) if key not in found]
    return errors, calls, sum(len(flags) for flags in found.values())


# ----------------------------------------------------------------------------------------------- самоперевірка

SAMPLE = r'''
#define REPORT_ERROR(msg) Report(msg)
ResultEnvelope ResultEnvelope::Fail(std::string code, const std::string& description) { return {}; }
namespace {
void Driver::Print(const std::string& id) {
    // REPORT_ERROR("коментар " + secret);
    const char* example = "REPORT_ERROR(secret)";
    REPORT_ERROR("Пристрій: " + id);
    NEUTRAL_REPORT_WARN(kTag, std::string("Виняток: ") + Foreign(e.what()));
    SetError(CodeToInt("BAD_INPUT"), "Сталий" " текст");
    NEUTRAL_REPORT_INFO(kTag, R"x(сирий)" REPORT_ERROR(secret) + ()x" + std::to_string(Size(Pick(1, 2), ")")));
}
}
'''
SAMPLE_PATH = "src/sample.cpp"
SAMPLE_ENTRIES = [[SAMPLE_PATH, "Driver::Print", "Foreign(e.what())", 1, "чуже"],
                  [SAMPLE_PATH, "Driver::Print", "id", 1, "робочий номер"],
                  [SAMPLE_PATH, "Driver::Print", 'std::to_string(Size(Pick(1, 2), ")"))', 1, "число"]]


def self_test():
    """Кожен дефект мусить дати помилку з названим шматком, а чистий зразок - жодної."""
    def with_line(line):
        return {SAMPLE_PATH: SAMPLE.replace("    SetError(", f"    {line}\n    SetError(")}

    clean = {SAMPLE_PATH: SAMPLE}
    good = {"entries": SAMPLE_ENTRIES}
    reason = [*SAMPLE_ENTRIES[1][:4]]
    cases = [
        ("чистий зразок", clean, good, None),
        ("підкладений виклик", with_line("ok = ok && AddError(secret);"), good,
         'нема запису: ["src/sample.cpp", "Driver::Print", "secret", 1, ""]'),
        ("другий той самий вираз", with_line("REPORT_INFO(id);"), good, "входжень 2, у записі 1"),
        ("багаторядковий виклик", with_line('AddError(u"Текст: "\n        + name  // хвіст\n        + u")");'),
         good, '"name", 1'),
        ("порожній набір файлів", {}, {"entries": []}, "порожній набір"),
        ("зайвий запис", clean, {"entries": SAMPLE_ENTRIES + [[SAMPLE_PATH, "Driver::Print", "gone", 1, "число"]]},
         "зайвий запис"),
        ("what() без Foreign у присвоєнні", with_line('err = std::string("Збій: ") + e.what();'), good,
         "поза Foreign"),
        ("чуже без Foreign", clean, {"entries": [SAMPLE_ENTRIES[0], reason + ["чуже"]]}, "лише разом"),
        ("Foreign з іншою причиною", clean, {"entries": [[*SAMPLE_ENTRIES[0][:4], "число"], SAMPLE_ENTRIES[1]]},
         "лише разом"),
        ("порожня причина", clean, {"entries": [SAMPLE_ENTRIES[0], reason + [""]]}, "невідома причина"),
        ("складено в без місця", clean, {"entries": [SAMPLE_ENTRIES[0], reason + ["складено в "]]},
         "невідома причина"),
        ("транспортний callback", with_line("m_errorCallback(errorMsg, -1);"), good, '"errorMsg", 1'),
        ("пересилач без Foreign", with_line("return ExceptionEnvelope(e.what());"), good, "поза Foreign"),
        ("пересилач ставить Foreign сам",
         {SAMPLE_PATH: "R ExceptionEnvelope(const S& what) { return ResultEnvelope::Fail(\"X\", Foreign(what)); }\n"
                       + with_line("return ExceptionEnvelope(e.what());")[SAMPLE_PATH]},
         {"entries": SAMPLE_ENTRIES + [[SAMPLE_PATH, "ExceptionEnvelope", "Foreign(what)", 1, "чуже"]]}, None),
        ("рядок чекає без викликів", clean, {"waiting": {"5": ["src/gone.cpp"]}, "entries": SAMPLE_ENTRIES},
         "нема чого чекати"),
        ("файл чекає задачі", clean, {"waiting": {"5": [SAMPLE_PATH]}, "entries": []}, None),
        ("функція чекає задачі", clean, {"waiting": {"5": [f"{SAMPLE_PATH}::Driver::Print"]}, "entries": []}, None),
        ("спорожнений рядок чекає", clean, {"waiting": {"5": []}, "entries": []}, "нема запису"),
    ]
    failed = []
    for name, sources, registry, expected in cases:
        errors = check(sources, registry)[0]
        ok = not errors if expected is None else any(expected in error for error in errors)
        if not ok:
            failed.append(f"самоперевірка «{name}»: очікувано {expected or 'чисто'}, отримано {errors}")
    return failed, len(cases)


def main():
    sys.stdout.reconfigure(encoding="utf-8", newline="\n")
    failed, cases = self_test()
    sources = {p.relative_to(ROOT).as_posix(): p.read_text(encoding="utf-8-sig")
               for p in (ROOT / "src").rglob("*") if p.suffix in (".cpp", ".h")}
    registry = json.loads(REGISTRY.read_text(encoding="utf-8")) if REGISTRY.is_file() else {}
    errors, calls, reviewed = check(sources, registry)
    for error in failed + errors:
        print(f"FAIL {error}")
    waiting = ", ".join(f"задачі {task}: {len(places)}" for task, places in registry.get("waiting", {}).items())
    print(f"виконано самоперевірку {cases - len(failed)} з {cases}; викликів {calls}, переглянутих виразів "
          f"{reviewed}; чекає {waiting or 'нічого'}; помилок {len(failed) + len(errors)}")
    return 1 if failed or errors else 0


if __name__ == "__main__":
    sys.exit(main())
