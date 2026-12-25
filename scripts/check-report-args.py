"""Перелік переглянутих повідомлень: кожен нелітеральний фрагмент тексту, що йде в журнал чи 1С, має запис.

Приймачі: REPORT_*, NEUTRAL_REPORT_*, прямі ReportComponentEvent і NeutralReportImpl, SetError, CallErrorSet,
AddError, Fail, m_errorCallback і пересилачі ExceptionEnvelope та logFailure. Пересилач, чиє тіло ставить Foreign на
КОЖНЕ вживання свого першого параметра, позначає сам: перший аргумент його викликів не перевіряють і what() у ньому
дозволено. Решта аргументів, а в інших пересилачів усі, - текст повідомлення. Приймач у тілі #define поза ServiceTools.h - FAIL: такий виклик скрипт не
бачить. Текст повідомлення ділиться
на доданки верхнього рівня; кожен доданок, що не є літералом, мусить мати в tests/data/journal/report-args.json
запис [файл, функція, вираз, кількість, причина]. Причини:
    число, сталий текст, системний текст Windows
    чуже                - доданок стоїть у Foreign(...)
    робочий номер       - доданок стоїть у WorkPort, WorkAddress чи WorkQueue (ServiceTools): те саме правило вигляду,
                          що в args, інакше Foreign
    складено в <місце>  - змінна; Foreign ставлять там, де рядок складають
    пересилання         - лише параметр пересилача (перелік PASSES_ON), чиїх викликачів перевіряють
Крім того, кожен what() і description() (текст pugixml) у src/ мусить стояти у Foreign(...).
У src/transport/ змінна з робочим номером (RAW_NUMBER) доданком рядка поза помічником Work* - FAIL: транспорт складає
текст у змінну, і приймач бачить уже готовий рядок. Виняток - шлях пристрою "\\\\.\\" + порт, це не текст повідомлення.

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
SUFFIXES = (".cpp", ".h", ".cc", ".hpp", ".inl")
MACRO_HOME = "src/helpers/ServiceTools.h"
# Fail не конверта: текст - перший аргумент.
MESSAGE_FIRST = {("src/platform/JournalFile.cpp", "Fail")}

LITERAL = r'(?:u8|u|U|L)?R"(?P<delim>[^()\\ \n]{0,16})\(.*?\)(?P=delim)"|(?:u8|u|U|L)?"(?:\\.|[^"\\\n])*"' \
          r"|(?<![0-9A-Fa-f])'(?:\\.|[^'\\\n])+'"
COMMENT = r"//(?:\\\n|[^\n])*|/\*.*?\*/"
MASKED = re.compile(f"(?P<comment>{COMMENT})|{LITERAL}", re.S)
TOKEN = re.compile(f"(?P<skip>{COMMENT}|\\s+)|(?P<literal>{LITERAL})|(?P<word>[A-Za-z_]\\w*|\\d[\\w.']*)"
                   r"|(?P<punct>::|->|\+\+|\+=|--|&&|\|\||<<|==|!=|<=|>=|.)", re.S)
FORWARDERS = ("ExceptionEnvelope", "logFailure")
# Функції, чиїх викликачів перевіряють (OnTransportError кличе m_errorCallback): лише їхнім параметрам можна
# "пересилання".
PASSES_ON = ("ReportComponentEvent", "NeutralReportImpl", "SetError", "CallErrorSet", "AddError", "Fail",
             "OnTransportError", *FORWARDERS)
NAMES = (r"(?<![A-Za-z0-9_])((?:NEUTRAL_)?REPORT_(?:TRACE|DEBUG|INFO|WARN|ERROR)|ReportComponentEvent|NeutralReportImpl"
         r"|SetError|CallErrorSet|AddError|Fail|m_errorCallback|" + "|".join(FORWARDERS) + r")")
RECEIVER = re.compile(NAMES + r"\s*\(")
MACRO = re.compile(r"(?m)^[ \t]*#[ \t]*define[ \t]+\w+(?:\([^)\n]*\))?((?:\\\r?\n|[^\n])*)")
FOREIGN_TEXT = re.compile(r"(?<![A-Za-z0-9_])(?:what|description)\s*\(\s*\)")
FOREIGN_CALL = re.compile(r"(?<![A-Za-z0-9_])Foreign\s*\(")
# Помічники робочих номерів: значення дозволеного вигляду - як є, інакше Foreign.
WORK_NUMBER = r"(?:ServiceTools::)?Work(?:Port|Address|Queue)\s*\("
# Змінні транспорту з робочими номерами, самі чи в std::string(...), разом із викликами членів.
RAW_NAME = r"(?:this\s*->\s*)?(?<![\w.])(?:m_host|m_portName|m_printerName|connString)\b(?:\s*\.\s*\w+\s*\([^()]*\))*"
RAW_NUMBER = re.compile(rf"(?<![\w.])std::(?:u16|w)?string\s*\(\s*{RAW_NAME}\s*\)|{RAW_NAME}")
RAW_DIR = "src/transport/"
DEVICE_PATH = r'"\\\\.\\"'   # літерал перед портом у CreateFile
NOT_A_FUNCTION = {"if", "for", "while", "switch", "catch"}


def spaces(m):
    return re.sub(r"[^\n]", " ", m.group(0))


def mask(text):
    """Коментарі, літерали й препроцесор - пробілами тієї самої довжини: дужки й імена в них не рахуються."""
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
    """Нелітеральні доданки виразу code[start:end] як (вираз, чи стоїть цілком у Foreign, чи в помічнику робочого
    номера, позиція)."""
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

    def whole(pattern):
        call = re.compile(pattern).match(code, start, end)
        return bool(call) and closing(code, call.end() - 1) == end - 1

    return [(expr, whole(r"(?:ServiceTools::)?Foreign\s*\("), whole(WORK_NUMBER), start)]


def message_spans(path, name, spans, text):
    """Аргументи приймача, що є текстом повідомлення."""
    if name == "ReportComponentEvent":
        return spans[-1:]
    if name == "NeutralReportImpl":   # (рівень, метод, [тег,] повідомлення)
        name, spans = "NEUTRAL_", spans[2:]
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
    elif name == "CallErrorSet":
        index = 1
    elif name == "Fail" and (path, name) not in MESSAGE_FIRST:
        index = 1
    return [spans[min(index, len(spans) - 1)]]


def is_declaration(code, at):
    """Перед іменем стоїть тип: це оголошення чи визначення приймача, а не виклик."""
    line = code[max(code.rfind(ch, 0, at) for ch in ";{}\n") + 1:at]
    line = re.sub(r"(?:[A-Za-z_]\w*::)+$", "", line)
    return bool(re.search(r"\b(?!(?:return|else|do|co_return|throw)\b)[A-Za-z_]\w*(?:<[^()]*>)?\s+$", line))


def definitions(name, code):
    """Тіла функцій і лямбд із цим іменем у файлі: [(початок, кінець, імена параметрів)]."""
    out = []
    for m in re.finditer(rf"\b{name}\s*(=\s*\[[^\]]*\]\s*)?\(([^()]*)\)[^;{{}}()=]*\{{", code):
        if not m.group(1) and not is_declaration(code, m.start()):
            continue
        depth, end = 0, m.end() - 1
        for end in range(m.end() - 1, len(code)):
            depth += {"{": 1, "}": -1}.get(code[end], 0)
            if not depth:
                break
        params = [re.search(r"(\w+)\s*(?:=.*)?$", part.strip()) for part in m.group(2).split(",")]
        out.append((m.end(), end, [p.group(1) for p in params if p]))
    return out


def inside(at, spans):
    return any(a < at < b for a, b in spans)


def marks_itself(name, code, foreign):
    """КОЖНЕ вживання першого параметра в тілі пересилача стоїть у Foreign."""
    bodies = definitions(name, code)
    for start, end, params in bodies:
        if not params:
            return False
        uses = [start + m.start() for m in re.finditer(rf"(?<![\w.])(?<!->)(?<!::){params[0]}\b", code[start:end])]
        if not uses or not all(inside(at, foreign) for at in uses):
            return False
    return bool(bodies)


def passes_on(expr, at, bodies):
    """Усі змінні виразу - параметри пересилача, у тілі якого стоїть виклик."""
    names = {m.group(0) for m in re.finditer(r"(?<![\w.])(?<!->)(?<!::)[A-Za-z_]\w*(?!\w|\s*\(|::)",
                                             MASKED.sub(spaces, expr))}
    return bool(names) and any(start <= at < end and names <= set(params) for start, end, params in bodies)


def scan(path, text):
    """Нелітеральні доданки [(функція, вираз, у Foreign, пересилає параметр)], голі what()/description()
    [(функція, рядок)], рядки #define з приймачем, кількість викликів приймачів, сирі робочі номери транспорту
    [(функція, рядок, вираз)]."""
    code = mask(text)
    marks = functions(code)

    def function_at(at):
        return [name for i, name in marks if i < at][-1] or "-"

    covered = [(m.end() - 1, closing(code, m.end() - 1)) for m in FOREIGN_CALL.finditer(code)]
    marking = {name for name in FORWARDERS if marks_itself(name, code, covered)}
    bodies = [body for name in PASSES_ON for body in definitions(name, code)]
    found, calls = [], 0
    for m in RECEIVER.finditer(code):
        if is_declaration(code, m.start()):
            continue
        calls += 1
        end = closing(code, m.end() - 1)
        spans = split_top(code, m.end(), end, ",")
        if m.group(1) not in FORWARDERS:
            spans = message_spans(path, m.group(1), spans, text)
        elif m.group(1) in marking:   # позначає лише перший параметр: what() у його аргументі дозволено
            covered.append((m.end() - 1, spans[0][1]))
            spans = spans[1:]
        for span in spans:
            found += [(function_at(m.start()), expr, (foreign, work, passes_on(expr, at, bodies)))
                      for expr, foreign, work, at in operands(text, code, *span)]
    bare = [(function_at(m.start()), text.count("\n", 0, m.start()) + 1) for m in FOREIGN_TEXT.finditer(code)
            if not inside(m.start(), covered)]
    macros = [] if path == MACRO_HOME else [
        text.count("\n", 0, m.start()) + 1 for m in MACRO.finditer(MASKED.sub(spaces, text))
        if re.search(NAMES + r"\b", m.group(1))]
    raw = []
    for m in RAW_NUMBER.finditer(code) if path.startswith(RAW_DIR) else ():
        before, after = code[:m.start()].rstrip(), code[m.end():].lstrip()
        joined = before.endswith(("+", "+="))
        if joined and text[:m.start()].rstrip()[:-1].rstrip().endswith(DEVICE_PATH):
            continue
        if joined or after.startswith("+"):
            raw.append((function_at(m.start()), text.count("\n", 0, m.start()) + 1, normalize(m.group(0))))
    return found, bare, macros, calls, raw


def row(values):
    return json.dumps(values, ensure_ascii=False)


def check(sources, registry):
    """sources: {шлях: текст}. Повертає (помилки, кількість викликів, кількість переглянутих виразів)."""
    errors, calls, found, bare, raw = [], 0, {}, [], []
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
        operand_list, bare_list, macros, count, raw_list = scan(path, sources[path])
        calls += count
        for function, expr, flags in operand_list:
            if not waits(path, function):
                found.setdefault((path, function, expr), []).append(flags)
        errors += [f"приймач у #define: {path}:{line}" for line in macros if not waits(path, "-")]
        bare += [f"{path}:{line} ({function})" for function, line in bare_list if not waits(path, function)]
        raw += [f"{path}:{line} ({function}) {expr}" for function, line, expr in raw_list if not waits(path, function)]
    if not sources or not calls:
        errors.append("порожній набір: жодного файла чи виклику приймача")
    errors += [f"what()/description() поза Foreign: {place}" for place in bare]
    errors += [f"сирий робочий номер: {place}" for place in raw]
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
        elif any((reason == "чуже") != foreign for foreign, _, _ in flags):
            errors.append(f"причина \"чуже\" й Foreign(...) ідуть лише разом: {row(entries[key])}")
        elif any((reason == "робочий номер") != work for _, work, _ in flags):
            errors.append(f"причина \"робочий номер\" й помічник Work* ідуть лише разом: {row(entries[key])}")
        elif reason == "пересилання" and not all(passed for _, _, passed in flags):
            errors.append(f"пересилання - лише параметр пересилача: {row(entries[key])}")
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
    REPORT_ERROR("Пристрій: " + WorkAddress(id));
    NEUTRAL_REPORT_WARN(kTag, std::string("Виняток: ") + Foreign(e.what()));
    SetError(CodeToInt("BAD_INPUT"), "Сталий" " текст");
    NEUTRAL_REPORT_INFO(kTag, R"x(сирий)" REPORT_ERROR(secret) + ()x" + std::to_string(Size(Pick(1, 2), ")")));
}
}
'''
SAMPLE_PATH = "src/sample.cpp"
SAMPLE_ENTRIES = [[SAMPLE_PATH, "Driver::Print", "Foreign(e.what())", 1, "чуже"],
                  [SAMPLE_PATH, "Driver::Print", "WorkAddress(id)", 1, "робочий номер"],
                  [SAMPLE_PATH, "Driver::Print", 'std::to_string(Size(Pick(1, 2), ")"))', 1, "число"]]


def self_cases():
    """[(назва, файли, перелік, шматок очікуваної помилки або None для чистого)]."""
    def with_line(line):
        return {SAMPLE_PATH: SAMPLE.replace("    SetError(", f"    {line}\n    SetError(")}

    clean = {SAMPLE_PATH: SAMPLE}
    good = {"entries": SAMPLE_ENTRIES}
    reason = [*SAMPLE_ENTRIES[1][:4]]

    def forwarder(body, params="const S& what", call="e.what()"):
        """Зразок із пересилачем ExceptionEnvelope і його викликом."""
        sample = with_line(f"return ExceptionEnvelope({call});")[SAMPLE_PATH]
        return {SAMPLE_PATH: f"R ExceptionEnvelope({params}) {{ {body} }}\n" + sample}

    def forwarded(*inner, entries=SAMPLE_ENTRIES):
        """Перелік із записами тіла пересилача: (вираз, кількість, причина)."""
        return {"entries": entries + [[SAMPLE_PATH, "ExceptionEnvelope", *entry] for entry in inner]}

    half = forwarded(("Foreign(what)", 1, "чуже"), ("what", 1, "пересилання"))
    two = "const S& what, const S& method"

    log_marked, fail_marked = "NEUTRAL_REPORT_ERROR(kTag, Foreign(what)); ", "return Fail(\"X\", Foreign(what));"
    log_bare, fail_bare = "NEUTRAL_REPORT_ERROR(kTag, what); ", "return Fail(\"X\", what);"

    def passing(line, expr, extra=()):
        """Зразок із пересилачем AddError(descr) і записом "пересилання" на вираз у ньому."""
        body = f"void Driver::AddError(const S& descr) {{ const S text = Clean(descr); {line} }}\n"
        return ({SAMPLE_PATH: SAMPLE + body},
                {"entries": SAMPLE_ENTRIES + [[SAMPLE_PATH, "Driver::AddError", expr, 1, "пересилання"], *extra]})

    other = [(f"суфікс {suffix}", {**clean, **sources_of([f"src/x{suffix}"], lambda _: "void F() { AddError(s); }")},
              good, f'"src/x{suffix}"') for suffix in (".cc", ".hpp", ".inl")]
    return other + [
        ("чистий зразок", clean, good, None),
        ("підкладений виклик", with_line("ok = ok && AddError(secret);"), good,
         'нема запису: ["src/sample.cpp", "Driver::Print", "secret", 1, ""]'),
        ("другий той самий вираз", with_line("REPORT_INFO(WorkAddress(id));"), good, "входжень 2, у записі 1"),
        ("робочий номер без помічника", with_line("REPORT_INFO(host);"),
         {"entries": SAMPLE_ENTRIES + [[SAMPLE_PATH, "Driver::Print", "host", 1, "робочий номер"]]}, "помічник Work*"),
        ("помічник з іншою причиною", clean,
         {"entries": [SAMPLE_ENTRIES[0], reason + ["число"], SAMPLE_ENTRIES[2]]}, "помічник Work*"),
        ("помічник лише для частини доданка", with_line("REPORT_INFO(WorkAddress(id) + host.substr(1));"),
         {"entries": SAMPLE_ENTRIES + [[SAMPLE_PATH, "Driver::Print", "host.substr(1)", 1, "робочий номер"]]},
         "помічник Work*"),
        ("what() у помічнику", with_line("REPORT_INFO(WorkAddress(e.what()));"), good, "поза Foreign"),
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
        ("напівпозначений пересилач, голий Fail", forwarder(log_marked + fail_bare), half, "поза Foreign"),
        ("напівпозначений пересилач, голий REPORT", forwarder(log_bare + fail_marked), half, "поза Foreign"),
        ("другий аргумент пересилача, що позначає сам",
         forwarder("NEUTRAL_REPORT_ERROR(kTag, method + Foreign(what)); " + fail_marked, two, "e.what(), secret"),
         forwarded(("Foreign(what)", 2, "чуже"), ("method", 1, "пересилання")), '"secret", 1'),
        ("другий аргумент звичайного пересилача",
         forwarder("NEUTRAL_REPORT_ERROR(kTag, method); " + fail_bare, two, "Foreign(e.what()), secret"),
         forwarded(("method", 1, "пересилання"), ("what", 1, "пересилання"),
                   entries=[[*SAMPLE_ENTRIES[0][:3], 2, "чуже"], *SAMPLE_ENTRIES[1:]]), '"secret", 1'),
        ("сирий номер у тексті транспорту",
         {**clean, "src/transport/x.cpp": 'void T::Open() {\n    error = "Немає зв\'язку з " + m_host;\n}\n'}, good,
         "сирий робочий номер: src/transport/x.cpp:2 (T::Open) m_host"),
        ("прямий ReportComponentEvent", with_line('ServiceTools::ReportComponentEvent(this, "info", "m", secret);'),
         good, '"secret", 1'),
        ("прямий NeutralReportImpl", with_line('ServiceTools::NeutralReportImpl("info", "m", "T", secret);'),
         good, '"secret", 1'),
        ("приймач у #define", with_line("#define LOG(x) \\\n        REPORT_ERROR(x)"), good, "приймач у #define"),
        ("прямий CallErrorSet", with_line('CallErrorSet("TIMEOUT", secret);'), good, '"secret", 1'),
        ("пересилання параметра пересилача", *passing("SetError(false, 0, Utf8(descr), false);", "Utf8(descr)"), None),
        ("пересилання не параметра", *passing("SetError(false, 0, text, false);", "text"), "лише параметр"),
        ("пересилання поза пересилачем", clean,
         {"entries": [*SAMPLE_ENTRIES[:2], [*SAMPLE_ENTRIES[2][:4], "пересилання"]]}, "лише параметр"),
    ]


def self_test():
    """Кожен дефект мусить дати помилку з названим шматком, а чистий зразок - жодної."""
    failed, cases = [], self_cases()
    for name, sources, registry, expected in cases:
        errors = check(sources, registry)[0]
        ok = not errors if expected is None else any(expected in error for error in errors)
        if not ok:
            failed.append(f"самоперевірка «{name}»: очікувано {expected or 'чисто'}, отримано {errors}")
    return failed, len(cases)


def sources_of(paths, read):
    return {path: read(path) for path in paths if pathlib.PurePosixPath(path).suffix in SUFFIXES}


def main():
    sys.stdout.reconfigure(encoding="utf-8", newline="\n")
    failed, cases = self_test()
    sources = sources_of([p.relative_to(ROOT).as_posix() for p in (ROOT / "src").rglob("*")],
                         lambda path: (ROOT / path).read_text(encoding="utf-8-sig"))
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
