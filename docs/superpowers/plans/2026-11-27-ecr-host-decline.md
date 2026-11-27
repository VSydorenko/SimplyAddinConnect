# План: ECRPrivatJSON — успіх лише за схваленням банку, коди окремо, часткове → `Withdrawal`, мерчант

**Статус:** чернетка на аудит. **Приймає:** ця сесія (архітектор #35/#34). **Спека:** `docs/superpowers/specs/2026-11-27-ecr-host-decline-design.md` @ `56abd79` (далі «спека §N»). Issue #35, #34.
**Якорі:** код — `main` @ `cd8e9be`; номери рядків у спеці дійсні для нього. Незлитої чужої роботи план не потребує.
**Робоча копія:** `shared` — одне дерево, одна гілка `issue-35-ecr-host-decline`, без worktree.
**Спільний рантайм:** `bin/Release` (`build_project.ps1`, `run_tests.ps1` монопольні; запущений емулятор чи `native_host` валить лінк `LNK1104`). Збирає й ганяє гейт **лише виконавець поточної задачі**, задачі йдуть строго послідовно. Перед збіркою перевірити, що в `bin/Release` нічого не запущено, а чужі процеси не вбивати. Комітить контролер. Живий термінал для розробки не використовується.

## Мета / Архітектура / Спека

Мета: компонента повертає успіх лише при схваленні банку. Коди банку й термінала ніколи не потрапляють у число компоненти. Часткове схвалення на БПО-шляху скасовується. Кожна каса спільного термінала працює зі своїм мерчантом.

Архітектура: правило успіху й категорії живуть у драйвері (`EcrPrivatJsonDriver::MapResult`, `ResultEnvelope`). Числову таксономію, автоскасування й новий 1С-метод тримає спільна база фасадів (`BpoFacadeBase`, `AcquiringFacadeBase`). Тому все діє для обох фасадів (3004, 4000) і обох редакцій. Мерчант — знімок параметра пристрою в `EcrPrivatJsonAcquiring::Open`.

Спека: правило §5.1, `Withdrawal` §5.2, фасад §5.3, емулятор §5.4, документація §5.5, мерчант §5.6, жива перевірка §5.7, гроші §6.

## Глобальні обмеження

- Наявні рівні гейта лишаються зеленими: `run_tests.ps1 x64` і `x86`, повна збірка `-WithUAPKI -WithTests`. Наявні `CHECK`, що чекали протокольні коди в `code` (`"0000"`, `"1001"`, `"1002"`), **переписуються на категорії** (`OK`, `CANCELLED_ON_TERMINAL`, `TERMINAL_ERROR`) і не видаляються. Перелік — `git grep -nE '[Cc]ode[^;]*== "[0-9]' tests/`. Він ловить і `factsCode` (`tests/ecr_privatjson_selftest.cpp:1345`, гілка `if (gotForeign)`, яка виконується не в кожному прогоні: її правити обов'язково, навіть якщо прогін зелений).
- Числа `ПолучитьОшибку` 0…18 не рухаються (`BpoFacadeBase.cpp:26-30`, коментар таблиці).
- Тести — мінімум (глобальне правило): лише контракт між сторонами, інваріант грошей і один контроль харнеса. Кожен новий `CHECK` проходить негативну верифікацію (`docs/architecture/testing-rules.md`, правило 1): тимчасово повернути дефект, побачити червоне, повернути.
- Логування — лише макроси `ServiceTools.h`; конвенції `AGENTS.md`. Нові `.cpp` не додаються; якщо все ж додасте — `/utf-8` у `CMake/compiler_settings.cmake`.
- `version.h` після кожної збірки — у коміт задачі (правило `AGENTS.md`). `VERSION.txt` не чіпати (задача власника).

## Рішення

| # | Рішення | Вплив на спеку |
|---|---|---|
| Р1 | Тести B3/B6 реєструють обробники **in-process** у `ecr_native_host` (`tests/ecr_native_host.cpp:160-189`, `TerminalEmulator::OnRequest`). Консольний емулятор (B4) — лише для ручного тесту з 1С. Через це B3 і B6 від B4 не залежать. | §3: прибрати B4 з «Depends on» B2/B3/B6 — задача 0 |
| Р2 | Категорія для `PARTIAL_APPROVED` у **JSON-API** — `ok:true`; автоскасування лише в `AcquiringFacadeBase::RunPurchase` (синхронна команда БПО). `НачатьОплату` віддає `PARTIAL_APPROVED` без скасування. | немає (спека §5.3) |
| Р3 | Машинні поля 22/23/24 (`invoiceNumber`, `rrn`, `approvedAmount`, `requestedAmount`, `cancelCode`) зберігає `BpoFacadeBase` поруч із `lastErrorCode_`/`lastErrorDesc_` і чистить у `ClearError`. Окремого сховища немає. | немає (спека §5.3) |
| Р5 | Порушення протоколу (`error:false` з кодом відмови) драйвер позначає в `payload.protocolViolation:true` поруч із `WARN`. Без цього фасад не відрізнить 23 від 24: прапорця `error` конверт не несе. | §5.1, §5.3: додати поле — задача 0 |
| Р6 | Таймаут/desync-фікс для `Withdrawal` стоїть в `ExecuteInternal` за `method == "Withdrawal"`, а не в обгортці `Withdrawal()`. Тоді тест через `Execute("Withdrawal", …, короткий таймаут)` його покриває. | немає |
| Р7 | Часткове повернення обробляє `AcquiringFacadeBase::RunRefund`. Через нього ж іде відкат «Отмена» (`AcquiringFacadeBase.cpp:66`), тож лямбди фасадів 3004/4000 не чіпаються. | немає |
| Р4 | Відповідність «(`TargetKey`, `MerchantIndex`) → номер мерчанта» тримає `EcrPrivatJsonDriver` (знімок долі будує він). `MerchantIndex` і `TargetKey` йому передає `EcrPrivatJsonAcquiring::Open`. | немає (спека §5.6) |

## Інтерфейси

| Інтерфейс | Дає | Бере | Контракт |
|---|---|---|---|
| `ResultEnvelope{ok, code, description, payload, deviceCode, source}` + `ToJson` | Задача 1 | 2, 3, 4, JSON-API | `code` — лише категорія; `deviceCode` — сирий рядок пристрою або порожній; `source` ∈ `bank`/`terminal`/`component` (спека §5.1) |
| категорії драйвера | Задача 1 | 3, 4, 6 | `OK`, `PARTIAL_APPROVED`, `BANK_DECLINED`, `TERMINAL_ERROR`, `CANCELLED_ON_TERMINAL`, `BAD_RESPONSE` + наявні драйверні |
| `payload.partial/approvedAmount/requestedAmount` | Задача 1 | 3 | `requestedAmount` дописує `EcrPrivatJsonDriver::Purchase` після `Execute` |
| `IAcquiringDriver::CancelByReceipt(invoiceNumber)` | Задача 2 | 3 | дефолт `AcquiringUnsupported`; ПриватБанк → `Withdrawal` |
| числа 19–24 + `LastErrorJSON`/`ПоследняяОшибкаJSON` | Задача 3 | simplyConnect, 6 | спека §5.3 |
| `MerchantIndex`, `intent.merchantIndex`, `merchantCheck` | Задача 4 | simplyConnect, 6 | спека §5.6 |

## Інваріанти безпеки (гроші)

| Інваріант | Перевірка, що ловить дефект |
|---|---|
| `ok:true` неможливий при `rc` ∉ {0, 10, порожній}, окрім `GetReceiptInfo` | матриця `MapResult` (задача 1). Мутація: повернути `ok = !error` → рядок `error:false`+`0005` червоніє |
| `GetReceiptInfo` з `rc` відмови лишається `ok:true` (факт) | той самий рядок матриці. Мутація: прибрати виняток для `GetReceiptInfo` → червоніє |
| відмова банку `0017` не дає 17 | `ecr_native_host` (задача 3). Мутація: `MapResult` кладе сирий `rc` у `code` (як зараз, `EcrPrivatJsonDriver.cpp:337`) → 17 замість 19 |
| БПО не повертає `true` на `PARTIAL_APPROVED` — ні оплата, ні повернення, ні «Отмена» | `ecr_native_host`: `Purchase` partial → 22; `Refund` `0010` → 23; «Отмена»→`Refund` `0010` → 23. Мутація: прибрати виклик `CancelByReceipt` / гілку в `RunRefund` → `true` |
| 23 лише для однозначної відмови `Withdrawal`, решта → 24 | `ecr_native_host`: `Withdrawal` `error:true`+`0005` → 23; `error:false`+`05` → 24 (Р5); `1000` → 24; drop → 24. Мутація: ігнорувати `protocolViolation` → `error:false`+`05` дає 23 |
| `Connecting` без виконавця не лишається назавжди | `ecr_privatjson_selftest` (задача 2), детерміновано: через тестовий шов `Connecting` при вже завершеному джобі відновлення → одна команда → `RECONNECTING` → `Ready` без нових команд. Мутація: прибрати `EnsureRecoveryRunning` у гілці `RECONNECTING` → `Connecting` лишається. Простий Timeout і drop дефекту не відтворюють: їх лікує хук `up` (`EcrPrivatJsonDriver.cpp:199`) |
| `Withdrawal` поза `IsFinancial` | `ecr_native_host`, тест drop: `cancelCode` у `ПоследняяОшибкаJSON` = `DISCONNECTED`, а не `UNKNOWN_OUTCOME`, і `generation` у `ИсходПоследнейОперацииJSON` не зріс. Мутація: додати `Withdrawal` в `IsFinancial` → `UNKNOWN_OUTCOME` (число 24 тут нічого не доводить, бо обидва варіанти дають 24) |
| `ПоследняяОшибкаJSON` не чіпає `lastError` | повторний `ПолучитьОшибку` після неї дає те саме число (задача 3) |
| операція не йде з чужим/дефолтним `merchantId` | `ecr_native_host`: `MerchantIndex=2` на всіх семи шляхах спеки §3 B6. Мутація: забути `StartPurchase` → червоніє |
| чек іншого мерчанта не дає `match`; `Refund` відповідність не поповнює; розбіжність → `unknown` | `ecr_privatjson_selftest` (задача 4), три значення + переживає `Close`/`Open` |
| `MerchantIndex=0`/`abc` не йде на дріт | `ecr_native_host`: `BAD_INPUT` на `Подключить` |

## Задачі

| # | Назва | Після |
|---|---|---|
| 0 | Звірка якорів, поправка спеки | — |
| 1 | B1 правило успіху й категорії | 0 |
| 2 | B2 `Withdrawal` і самозцілення `Connecting` | 1 |
| 3 | B3 фасад: таксономія, `ПоследняяОшибкаJSON`, автоскасування | 2 |
| 4 | B6 мерчант | 3 |
| 5 | B4 консольний емулятор | 4 |
| 6 | B5 документація + повний гейт | 5 |

## Задача 0

**Що:** перевірити, що якорі спеки §5.1–§5.6 і цього плану існують на HEAD гілки (номери рядків — `cd8e9be`; код гілкою ще не змінено). Внести в спеку дві поправки:
- Р1: B2/B3/B6 залежать від B4 лише за ручним тестом; done-when B3/B6 — in-process обробники `ecr_native_host`;
- Р5: поле `payload.protocolViolation` у §5.1, а в §5.3 рядок 23 — «`BANK_DECLINED` без `protocolViolation`».

**Файли:** спека, цей план.
**Done-when:** `python scripts/check-doc-anchors.py --quiet` зелений; у спеці §3 B4 не стоїть у «Depends on» B2/B3/B6; `protocolViolation` названо в §5.1 і §5.3; diff спеки — лише ці правки.
**Перевірка:** лише документи.

## Задача 1

**Що:** спека §5.1 повністю.
- `ResultEnvelope` + `ToJson` (`src/platform/ResultEnvelope.h`, `.cpp`).
- `MapResult` (`EcrPrivatJsonDriver.cpp:319-341`) з окремою гілкою `GetReceiptInfo`, нормалізацією `rc`, `WARN` + `payload.protocolViolation:true` на `error:false`+відмова (Р5). Транспортні статуси (`DISCONNECTED`, `STOPPED`, …) лишаються категоріями до розбору кадру, бо на них спирається `:638`.
- `requestedAmount` у `EcrPrivatJsonDriver::Purchase`; `deviceCode`/`source` у події `result` (`:509`); `factsCode` знімка (`:779`) несе категорію.
- Переписати наявні `CHECK` на протокольні коди (глобальні обмеження).

**Done-when:** `ecr_privatjson_selftest` зелений; нова матриця `MapResult` покриває всі сім рядків таблиці спеки §5.1, `GetReceiptInfo` `ok`/`!ok` і `requestedAmount`; негативна верифікація інваріантів 1–2 зроблена й описана у звіті. `ecr_native_host` (L2-ecr) зелений після правки його `CHECK(code == "0000")` (`tests/ecr_native_host.cpp:248`).
**Перевірка:** `build_project.ps1 -WithTests`, `run_tests.ps1 -NoUapki x64`.

## Задача 2

**Що:** спека §5.2.
- `EcrPrivatJsonDriver::Withdrawal(invoiceNumber)` через `Execute`; порожній номер → `BAD_INPUT` до дроту.
- `IAcquiringDriver::CancelByReceipt` + реалізація в `EcrPrivatJsonAcquiring`.
- `IsFinancial` **не** розширювати; коментар над ним (`:702-711`) оновити з причиною зі спеки §5.2.
- При `Timeout`/desync `Withdrawal` — `SetLinkState(Connecting,"timeout")` + `EnsureRecoveryRunning()`, в `ExecuteInternal` (Р6).
- У гілці `!IsReady()` → `RECONNECTING` (`:446-447`) — `EnsureRecoveryRunning()` перед поверненням.

**Done-when:** `ecr_privatjson_selftest`:
- `Withdrawal` іде на дріт з `invoiceNumber`; порожній дає `BAD_INPUT` без дроту;
- детермінований тест самозцілення `Connecting` (рядок інваріантів), з негативною верифікацією на виклику в гілці `RECONNECTING`. Тестовий шов — наявний доступ selftest до драйвера (за зразком `TestLinkEpochRejectsStaleReady`, `tests/ecr_privatjson_selftest.cpp:492`) або вузький тестовий хук без `#ifdef`;
- наявні тести життєвого циклу (`ThreeStates`, `ReconnectByHand`, `Gate*`) зелені, бо правка гілки `RECONNECTING` їх зачіпає.
**Перевірка:** як задача 1.

## Задача 3

**Що:** спека §5.3.
- `BpoFacadeBase`: `CodeToInt` без числового проходу (`:31-35`), категорії 19–24; `SetError` з `source`/`deviceCode`/машинними полями (Р3); `MapEnvToBool` бере їх з конверта; метод `LastErrorJSON`/`ПоследняяОшибкаJSON`; текст помилки з кодом пристрою.
- `AcquiringFacadeBase::RunPurchase`: автоскасування за таблицею спеки §5.3 (22/23/24).
- `Refund` з `PARTIAL_APPROVED` → 23 в `AcquiringFacadeBase::RunRefund` (Р7).
- Розрізнення 23/24 для `BANK_DECLINED` — за `payload.protocolViolation` (Р5).
- Фасади 3004/4000 не змінюються, окрім того, що вже йде через спільну точку.
- У тесті треба додати обробники `Withdrawal`, `Audit`, `Verify`: зараз їх там немає. Обробники міняються після `Start`, як у `ecr_native_host.cpp:609,698`.

**Done-when:** `ecr_native_host` (фасад 3004, in-process обробники), кожен пункт — один `CHECK`:
- `Purchase` `error:true`+`0005` → `false`, 19, `deviceCode "0005"` у `ПоследняяОшибкаJSON`;
- `0017` → 19;
- `error:false`+`05` → `false`, 19;
- partial + `Withdrawal` `0000` → 22;
- partial + `Withdrawal` `error:true`+`0005` → 23 з `invoiceNumber`;
- partial + `Withdrawal` `error:false`+`05` → 24;
- partial + `1000` → 24;
- partial + drop на `Withdrawal` → 24, `cancelCode = DISCONNECTED`, `generation` знімка не зріс, далі `Оплата` → `true`;
- `Возврат` з `0010` → 23; «Отмена» (відкат на `Refund`) з `0010` → 23;
- повторний `ПолучитьОшибку` після `ПоследняяОшибкаJSON` — те саме число.

Фасад 4000: одна перевірка «відмова → 19». Наявний `CHECK(code == 3)` (`:581`) і `== 17` (`:651`) зелені.
**Перевірка:** `run_tests.ps1 -NoUapki x64`.

## Задача 4

**Що:** спека §5.6.
- `MerchantIndex` у `SettingsXml` і знімок + валідація в `Open` (`EcrPrivatJsonAcquiring.cpp:36`, `BAD_INPUT` для `0`/нечислового (уточнено: `^[1-9][0-9]{0,8}$` після обрізки пробілів, провідні нулі відхиляються)).
- Передача на всі сім шляхів спеки §3 B6, заміна `Audit("0")`/`Verify("0")` (`:148-160`); у `TargetKey` не входить.
- Відповідність мерчанта (Р4): поповнення лише з успішних `Purchase`/`StartPurchase`, розбіжність видаляє запис з `WARN`.
- `intent.merchantIndex` і `merchantCheck` у знімку (`OutcomeSnapshotJson`).

**Done-when:**
- `ecr_native_host`: `merchantId "2"` на дроті для `Purchase`, `Refund`, «Отмена»→`Refund`, `StartPurchase`, `StartRefund`, `Audit`, `Verify`; порожній → `"0"`; `0`/`abc` → `BAD_INPUT`; зміна `MerchantIndex` не змінює `TargetKey`.
- `ecr_privatjson_selftest`: `match`, `mismatch`, `unknown`; `Refund` не поповнює; розбіжність → `unknown`; переживає `Close`/`Open`.

**Перевірка:** `run_tests.ps1 -NoUapki x64`.

## Задача 5

**Що:** спека §5.4, консольний емулятор `tests/ecr_terminal_emulator_main.cpp`:
- `reject [код]` за протоколом;
- `reject-soft`;
- `partial <сума>`/`off`;
- обробник `Withdrawal`;
- `withdraw-fail [код]`, `withdraw-drop`;
- `merchantId` у консоль і `merchant` у відповіді;
- `help` оновлено.

**Done-when:** ручний прогін емулятора з `ecr_native_host`-подібним клієнтом не потрібен. Виконавець запускає емулятор, шле кожну команду з консолі й одним JSON-запитом через PowerShell-зонд (`tmp/`, поза git) отримує очікувану відповідь. Вивід прикладено до звіту.
**Перевірка:** збірка `-WithTests`.

## Задача 6

**Що:** спека §5.5 повністю, плюс правило налаштування й `unknown` як очікуваний стан (спека §5.6). Пошук і прибирання старих формулювань по всіх документах. Мінус: `docs/tasks/`, `docs/superpowers/`.
**Done-when:**
- `git grep -n -e 'ok=!error' -e 'ok = !error' -e 'приходить із \`ok:true\`' -e 'рішення за \`code\`, а не за \`ok\`' -- docs AGENTS.md CLAUDE.md .claude` порожній;
- `check-doc-anchors.py` зелений;
- **повний гейт**: `build_project.ps1 -WithUAPKI -WithTests`, `run_tests.ps1 x64` і `x86` — PASS без нових SKIP.

**Перевірка:** повний гейт.

## Задачі власника (лише після схвалення)

- Номер версії в `VERSION.txt`: пропоную `3.3.0`, бо змінюється 1С-контракт (`ПолучитьОшибку`, `code` JSON-API). Реліз (`release.ps1`) і повідомлення сесії simplyConnect про версію й тег.
- Перевірка на живому терміналі — спека §5.7.
- PR у `main`: після рев'ю гілки (`v8storagekit:review`); зливає контролер за правилом користувача, рев'ю другої сторони не потрібне — зона одна.

## Підсумок аудиту

Раунд 1 (444df69) — дві лінзи на Opus: «план проти спеки й коду» і «цілісність даних (гроші)». Блоків вони не знайшли, security major теж (0/0). Major знайдено шість, частина збігалась між лінзами; усі виправлено в 6fdb116:
- 23/24 не розрізнялись без прапорця `error` — Р5 `protocolViolation`;
- тест самозцілення `Connecting` і тест `IsFinancial` не червоніли на своїх мутаціях — детермінований тест і перевірка `cancelCode`/`generation`;
- часткове повернення та «Отмена» лишались без місця й тесту — Р7;
- шаблон переписування `CHECK` пропускав `factsCode` (`:1345`).

Minor — один: мутація для `0017` не червоніла. Виправлено формулювання. Спростованих знахідок немає. Окремо аудитор підтвердив: між задачами жоден проміжний коміт не захищає гроші гірше, ніж `main`. Раунд 2 не потрібен: тригера (blocker чи security major) немає.
