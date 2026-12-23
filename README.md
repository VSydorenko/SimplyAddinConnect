# SimplyAddinConnect

Нативна зовнішня компонента для **1С:Підприємство** (Windows, C++17). Одна DLL на архітектуру (x86 і
x64) реєструє кілька **класів компоненти**; кожен клас 1С створює як `Новый("AddIn.<Имя>.<Клас>")`.

| Клас | Призначення | Документ |
|---|---|---|
| **AddinUAPKIConnect** | ЕЦП/криптографія за українськими стандартами (ДСТУ 4145, ДСТУ 7564 «Купина») через [UAPKI](https://github.com/specinfo-ua/UAPKI); підпис документів ПРРО | [uapki.md](docs/integration-1c/uapki.md) |
| **ECRPrivatJSON** | драйвер платіжного термінала ПриватБанк (JSON поверх TCP/COM), прямий API | [ecr-privatjson.md](docs/integration-1c/ecr-privatjson.md) |
| **ECRPrivatBPO3004** / **ECRPrivatBPO4000** | той самий термінал через штатну підсистему «Подключаемое оборудование» (БПО), ревізії інтерфейсу 3004 і 4000 | [ecr-privatjson.md](docs/integration-1c/ecr-privatjson.md) |
| **ECRSSIBPO3004** / **ECRSSIBPO4000** | термінали на застосунку SSI (monobank та інші) через БПО | [ecr-ssi.md](docs/integration-1c/ecr-ssi.md) |
| **LabelPrinter** | принтер етикеток (ZPL) через БПО: растр, штрихкоди, XML-макети | [label_printer.md](docs/integration-1c/label_printer.md) |
| **SimplyPRRODriverInfo** | паспорт драйвера ПРРО simplyConnect (версія, опис) для картки «Драйверы оборудования»; без обладнання | [prro-driver-info.md](docs/integration-1c/prro-driver-info.md) |
| **SimplyAddinConnect** | демо/приклад реєстрації (також `AddInNative`, `SimplyConnect`) | — |

Актуальний склад класів конкретної збірки — `component-info.txt` у ZIP. Два класи БПО для одного
термінала — бо ревізія інтерфейсу визначає розкладку параметрів: [bpo-contract.md](docs/architecture/bpo-contract.md).

## Збірка

Вимоги: Visual Studio 2022 (C++ desktop), CMake ≥ 3.16; для `-WithUAPKI` — Windows SDK 10.0.26100+.

```powershell
git submodule update --init --recursive
powershell -ExecutionPolicy Bypass -File build_project.ps1 [-WithUAPKI] [-WithTests]
```

Результат — `bin/Release/SimplyAddinConnectWin.zip`: обидві DLL (з версією в імені файлу), `manifest.xml`,
`component-info.txt`, `THIRD-PARTY-NOTICES.md`; з `-WithUAPKI` — ще провайдери `cm-pkcs12_x86.dll` /
`cm-pkcs12_x64.dll`. `-WithTests` збирає тестові exe з `tests/`. Деталі —
[build-and-packaging.md](docs/architecture/build-and-packaging.md).

## Тестування

```powershell
powershell -File run_tests.ps1 [x64|x86] [-NoUapki]
```

Гейт ганяє рівні від інваріантів DLL до незалежного арбітра підпису й друкує таблицю PASS/FAIL/SKIP;
ненульовий exit — є провал. `run_tests.ps1` не перезбирає — перевіряє те, що лежить у `bin/Release`.
`-NoUapki` — швидкий гейт без крипто-стеку. Правила написання перевірок —
[testing-rules.md](docs/architecture/testing-rules.md).

Для тесту з живої 1С без обладнання є ручні інструменти (`-WithTests`): емулятор термінала
`ecr_terminal_emulator`, емулятор принтера етикеток `label_printer_emulator`, HTTP-оракул ЕЦП
`uapki_fiscal_emulator`, імітація фіскального сервера ДПС `prro_fs_emulator`. Як ними користуватись — у
документі відповідного класу в [docs/integration-1c/](docs/integration-1c/README.md).

## Реліз

```powershell
powershell -ExecutionPolicy Bypass -File release.ps1 [-DryRun] [-SkipGate] [-NotesFile <файл>] [-Draft] [-PreRelease]
```

Один прохід: збірка → гейт x64 і x86 → тег → GitHub Release із двома ZIP — компонента й TestKit (набір
ручних інструментів для 1С-розробника, `scripts/package-testkit.ps1`). Тег — повна чотиричленна версія
(`v3.3.0.259`), та сама, що в імені DLL. Гейт локальний (CI немає): рівні з 32-бітною бібліотекою ІІТ і
збіркою `.epf` потребують середовища розробника. Версія — `VERSION.txt`
(`MAJOR.MINOR.REVISION`); `BUILD` інкрементує кожна збірка у `version.h`.

## Документація

| Кому | Де |
|---|---|
| **1С-розробнику** (користуюсь готовою компонентою) | [docs/integration-1c/](docs/integration-1c/README.md) — методи класів, приклади коду, тестування проти емуляторів |
| **C++-розробнику** (розвиваю компоненту) | [docs/architecture/](docs/architecture/README.md) — архітектура по підсистемах |
| Терміни й рішення | [docs/GLOSSARY.md](docs/GLOSSARY.md), [docs/adr/](docs/adr/README.md) |
| Відоме відкладене | [docs/tech-debt.md](docs/tech-debt.md) і [issues](https://github.com/VSydorenko/SimplyAddinConnect/issues) |
| **Coding-агенту** | [AGENTS.md](AGENTS.md), [CLAUDE.md](CLAUDE.md), скіли в `.claude/skills/` |
| Специфікації протоколів | [docs/ECR_Privat_JSON_Protokol.md](docs/ECR_Privat_JSON_Protokol.md); UAPKI — `extern/uapki/doc/UAPKI-PM-2.0.16.md`; довідково під майбутні драйвери — `docs/ECRCommXBPOS1_Protokol.md`, `docs/POSAPI_Protokol.md` |
| **Документація ПРРО від ДПС** (неофіційна копія) | [docs/prro-dps/](docs/prro-dps/README.md) — протокол ЄВПЕЗ фіскального сервера ДПС, схеми XSD, приклади й еталони `*.signed` для гейта; оновлюється конвеєром з файлів сайту ДПС. Раніше — репозиторій `prro_docs` (в архіві), issues — з міткою `prro-dps` |

## Безпека

Як повідомити про вразливість — [SECURITY.md](SECURITY.md).

**Тестові дані.** `tests/data/` містить опубліковані еталони ЦЗО (czo.gov.ua) і КНЕДП «Дія».
Ключ `tests/data/test-diia.p12` — офіційний **тестовий** ключ ДП «ДІЯ» (`CN=ДП ДІЯ (Тестування)`),
прострочений 2024-04-05; його пароль навмисно публічний — `testpassword`. Продуктивних ключів
у репозиторії немає й бути не може: локальний конфіг реальних КЕП (`tests/data/local-keys.json`)
у `.gitignore`.

## Ліцензія

Код цього репозиторію — **[MIT](LICENSE)**.

Винятки, які під MIT **не** підпадають (повний перелік — у
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md), розділ «Межі дії ліцензії»):

- **`include/*.h`** — заголовки SDK зовнішніх компонент 1С:Підприємство. Власність фірми «1С»,
  включені для складання; жодних прав на них не заявляється.
- **`extern/*`** — сабмодулі зі своїми ліцензіями: spdlog (MIT), nlohmann/json (MIT),
  pugixml (MIT), UAPKI (BSD 2-Clause). Повні тексти — [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
- **`docs/prro-dps/*`** — неофіційна копія документації ПРРО, опублікованої ДПС (tax.gov.ua);
  правовласник — ДПС. Під MIT лише конвеєр конвертації `docs/prro-dps/tools/`.

UAPKI і spdlog лінкуються **статично**, тому `THIRD-PARTY-NOTICES.md` входить до архіву
поставки разом із DLL — вимога зберігати текст ліцензії стосується бінарника, не лише репозиторію.
