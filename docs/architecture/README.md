# Архітектура SimplyAddinConnect — індексний огляд

Цей документ — верхньорівнева карта архітектури. Він дає загальну картину і посилається
на детальні підсистемні доки. Тут навмисно стисло — усі подробиці (сигнатури, місця в коді,
особливості поведінки) винесені в окремі розділи.

> Джерело правди щодо кожної підсистеми — відповідний документ у цьому каталозі. Прикладна
> інтеграція з 1С (для розробника, що користується готовою компонентою) — окрема тека
> [docs/integration-1c/](../integration-1c/README.md).

---

## Що це

**SimplyAddinConnect** — нативна компонента-драйвер для підключення обладнання та
криптографічних сервісів до **1С:Підприємство**. Проєкт компілюється в **одну DLL**
(окремо для x86 і x64), яку 1С підключає як зовнішню нативну компоненту.

Усередині однієї DLL живе **кілька класів компоненти** (кожен доступний в 1С під власним
іменем), що стоять на спільному ядрі-мості до SDK 1С. Повний склад — `CMake/components.cmake`
і `component-info.txt` у бандлі; серед них:

- `AddinUAPKIConnect` — доступ до ЕЦП/криптографії через бібліотеку UAPKI;
- `SimplyPRRODriverInfo` — паспорт драйвера ПРРО для картки драйвера 1С, без обладнання
  ([prro-driver-info.md](../integration-1c/prro-driver-info.md));
- `TestComponent` — демо/приклад реєстрації (імена `AddInNative` / `SimplyAddinConnect` / `SimplyConnect`).

**Драйвери обладнання** будуються на спільному **фундаменті device-core** (`src/transport/`:
`ITransport` → `IFramer`/`NullTerminatedFramer` → `IFrameClassifier` → `DeviceSession`) поверх
платформи-каркаса (`src/platform/`: `ResultEnvelope`, `JobEngine`). Фундамент драйвер-незалежний —
див. [device-core.md](device-core.md). Драйвери на ньому — **ECRPrivatJSON**
([ecrprivatjson.md](ecrprivatjson.md), клас компоненти `ECRPrivatJSON`) і **LabelPrinter**
([label_printer.md](label_printer.md), клас компоненти `LabelPrinter`, БПО-фасад): друк
односпрямований і синхронний, тож `DeviceSession` LabelPrinter **не** задіює — перевикористовує лише
`ResultEnvelope` та `ITransport`.

У штатну підсистему **«Подключаемое оборудование»** драйвери входять через шаровані БПО-фасади
(`ECRPrivatBPO3004`, `ECRPrivatBPO4000`, `LabelPrinter`) — контракт і шарування описано в
[bpo-contract.md](bpo-contract.md).

UAPKI — **лише одна з підсистем**, а не суть усього проєкту. Архітектура шарова: верхні шари
не знають про деталі нижніх, зв'язок — через інтерфейси (`IComponentBase`, `ITransport`) і хелпери.

---

## Каталог підсистем

| # | Підсистема | Документ | Про що |
|---|---|---|---|
| 01 | Ядро (`AddInNative`) | [core.md](core.md) | Міст до SDK 1С, реєстр класів компоненти, `VariantHelper`, модель методів/властивостей |
| 02 | Фундамент драйверів (device-core) | [device-core.md](device-core.md) | Транспорт/framer/класифікатор/`DeviceSession` + платформа `ResultEnvelope`/`JobEngine`; контракт для нових драйверів |
| 03 | Драйвер ECRPrivatJSON | [ecrprivatjson.md](ecrprivatjson.md) | Платіжний термінал ПриватБанк: кодек/класифікатор, `Connect`, операції/poller/interrupt/async, фасад `ECRPrivatJSON` |
| 03a | Драйвер SSI JSON | [ecrssijson.md](ecrssijson.md) | Термінали на застосунку SSI: протокол, зв'язок на запит, хід операції, з'ясування долі за номером операції, БПО-фасади `ECRSSIBPO3004`/`4000` |
| 03b | `AcquiringOperation` | [acquiring-operation.md](acquiring-operation.md) | Спільний життєвий цикл фінансової операції: слот, ідентифікатор, гейт, покоління, знімок долі |
| 04 | Драйвер LabelPrinter | [label_printer.md](label_printer.md) | Принтер етикеток (ZPL): БПО-фасад `LabelPrinter`, гібридний рендер (нативні штрихкоди + растр GDI+ у `^GF`), batch state machine, spooler-RAW/TCP:9100 |
| 04a | Контракт БПО | [bpo-contract.md](bpo-contract.md) | «Подключаемое оборудование»: імена системних методів, які РЕАЛЬНО кличе 1С (короткі, не `Equipment-*`), **шарування фасадів** (контракт → семантика → ревізія → протокол, §2.6), три формати XML, **єдина числова таксономія помилок** (§4.3), розбіжність із ІТС |
| 05 | UAPKI | [uapki.md](uapki.md) | ЕЦП/крипто: JSON-API `process()`, провайдер `cm-pkcs12`, потрійний пошук каталогу, **межа покриття тестами й два свідомі відступи від нормативу** (§8), **дві пастки бібліотеки** — два ідентифікатори ДСТУ-ключа й `TOTAL-VALID` у `STRUCT` (§9) |
| 06 | Збірка й пакування | [build-and-packaging.md](build-and-packaging.md) | Модульний CMake, `build_project.ps1`, ZIP + `manifest.xml`, доставка в 1С |
| 07 | Правила написання тестів | [testing-rules.md](testing-rules.md) | Три правила проти хибно-зеленого: негативна верифікація, **доказ стану перед перевіркою**, поріг двома вимірами; два сорти пастки й межі правил |
| 08 | Журнал компоненти | [journal.md](journal.md) | Один JSONL-файл на процес для всіх класів: увімкнення, частини й місця, формат події, приховування, рівні, межі часу |

> Прикладна інтеграція з 1С (методи, приклади коду, тестування — для 1С-розробника) винесена в
> окрему теку [docs/integration-1c/](../integration-1c/README.md), по документу на драйвер.

---

## Загальна діаграма

```mermaid
flowchart TD
    A["1С:Підприємство<br/>(платформа)"] -->|"SDK: tVariant, IComponentBase"| B

    subgraph DLL["SimplyAddinConnectWin_x64.dll / _x86.dll"]
        B["Ядро-міст: AddInNative<br/>SDK 1С + реєстр класів компоненти"]
        B --> C2["AddinUAPKIConnect"]
        B --> C3["TestComponent"]
        B --> C4["AddinECRPrivatJSON<br/>(клас компоненти ECRPrivatJSON)"]

        C4 --> DRV["EcrPrivatJsonDriver<br/>операції/poller/interrupt/async (AcquiringOperation)"]
        DRV --> W["device-core (фундамент драйверів)<br/>DeviceSession → IFramer → IFrameClassifier → ITransport"]
        W --> T["ITransport"]
        T --> T1["COM"] & T2["TCP"] & T3["RAW-спулер"]

        C2 --> H2["UAPKIConnectHelper<br/>(потрійний пошук каталогу провайдера)"]
        H2 -->|"process() / json_free()"| U["UAPKI ядро<br/>(uapki+uapkic+uapkif, статичний лінк)"]
        R["Ресурс RCDATA<br/>cm-pkcs12_x86/_x64<br/>(вбудований у ЦЮ DLL)"] -.->|"1: явний dir<br/>2: поруч із DLL<br/>3: розгорнути в %LOCALAPPDATA%"| H2
        U -.->|"LoadLibraryW"| CM["cm-pkcs12_x86/_x64.dll<br/>(окрема самодостатня DLL)"]

        B -.-> S["ServiceTools<br/>(логування, конвертації)"]
        C2 -.-> S
    end

    T1 --> D1["Обладнання"]
    T2 --> D1
    T3 --> D1
    U --> D2["НКІ / сертифікати / ЕЦП"]
    CM --> D2
```

---

## Шари

| Шар | Файли | Роль |
|---|---|---|
| Ядро-міст | `src/core/AddInNative.*` | Реалізація SDK 1С, реєстр класів компоненти, `VariantHelper` |
| Компоненти | `src/components/*` | Фасади, що реєструють методи для 1С. Фасади **БПО** шаровані: `BpoFacadeBase` (контракт «Подключаемое оборудование») → `AcquiringFacadeBase` (семантика еквайрингу поверх `IAcquiringDriver`) → ревізійний шар (`AcquiringBpo3004`/`4000` — розкладка параметрів) → конкретний протокол (`EcrPrivatBpo3004`/`4000`). `AddinLabelPrinter` стоїть прямо на `BpoFacadeBase` — див. [bpo-contract.md §2.6](bpo-contract.md) |
| Device-core | `src/transport/{IFramer,NullTerminatedFramer,IFrameClassifier,DeviceSession}` | Фундамент драйверів: кадрування → класифікація → сесія запит/відповідь |
| Платформа-каркас | `src/platform/*` | Спільний каркас драйверів (`ResultEnvelope` — єдиний конверт результату операції) і [журнал компоненти](journal.md) (`Journal`, `JournalFile`) |
| Драйвери обладнання | `src/drivers/ecr_privatjson/*` | ECRPrivatJSON: кодек JSON, класифікатор кадрів, `Connect`, операції/poller/interrupt поверх `AcquiringOperation` |
| Фасад ECR | `src/components/AddinECRPrivatJSON.*` | Клас компоненти `ECRPrivatJSON`: реєструє методи, делегує драйверу; poll-based стан операції (`OperationState`/`OperationResult`/`LastStatus`), `EnableTrace` — wire-трасування з наступного `Connect` |
| Хелпери | `src/helpers/*` | Допоміжна логіка (JSON, буфери, обгортки бібліотек) |
| Транспорт | `src/transport/*` | Канали зв'язку (COM/TCP/RAW-черга спулера) |
| Сервіси | `src/helpers/ServiceTools*` | Наскрізне логування та конвертації рядків |

Клас компоненти — **тонкий**: у конструкторі логує старт і викликає `RegisterMethods()`; сам лише транслює
виклики 1С у відповідний протокол/хелпер і формує відповідь. Журнал у деструкторі не вимикає — це робить ядро. Уся важка логіка — нижче за шаром.

---

## Куди дивитись далі

- **[docs/integration-1c/](../integration-1c/README.md)** — інтеграція з 1С для прикладного розробника (методи компонент, приклади коду, тестування проти емуляторів).
- **[AGENTS.md](../../AGENTS.md)** — команди збірки, конвенції коду, як додати компоненту, розділ «Тести».
- **Специфікації протоколів:**
  - [ECR_Privat_JSON_Protokol.md](../ECR_Privat_JSON_Protokol.md) — протокол платіжного термінала ПриватБанку.
  - [`extern/uapki/doc/UAPKI-PM-2.0.16.md`](../../extern/uapki/doc/UAPKI-PM-2.0.16.md) — JSON-протокол UAPKI (методи, параметри, коди помилок; є й англійська версія). Прикладна інтеграція з 1С — [integration-1c/uapki.md](../integration-1c/uapki.md).
- Емпіричні факти про доставку в 1С — [build-and-packaging.md](build-and-packaging.md) §4.
- **[CMake/components.cmake](../../CMake/components.cmake)** — джерело правди щодо складу й залежностей компонент.
- **Скіли** (`.claude/skills/`): `1c-native-component`, `uapki-integration`, `ecp-testing-without-1c`, `prro-fiscal` — переносне ноу-хау.
