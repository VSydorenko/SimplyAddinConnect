# Архітектурні рішення (ADR)

Одне рішення — один файл. Формат: контекст, рішення, причини, відхилені варіанти, наслідки. Поле `Spec:` вказує
живий документ, де рішення видно як стан.

| № | Рішення | Статус |
|---|---|---|
| [0001](0001-own-drivers-wire-first.md) | Драйвери — власні аналоги вендорських бібліотек; компонента завжди клієнт; wire-first | accepted |
| [0002](0002-own-addinnative-core.md) | Ядро `AddInNative` — власна реалізація; публічний контракт заморожено | accepted |
| [0003](0003-uapki-thin-passthrough.md) | `AddinUAPKIConnect` — тонкий passthrough; логіка ключа й часу підпису — в 1С | accepted |
| [0004](0004-void-falls-back-to-refund-only-on-unsupported.md) | Скасування відкочується на повернення лише при `UNSUPPORTED` | accepted |
| [0005](0005-iit-arbiter.md) | Незалежний арбітр підпису — нативна `EUSignCP.dll` ІІТ | accepted |
| [0006](0006-reconnecting-returns-immediately.md) | Поки термінал не підтвердив готовність, операції повертають `RECONNECTING` (18) негайно | accepted |
| [0007](0007-request-id-setter.md) | `ИдентификаторЗапроса` — сеттером прямого API, прозорий одноразовий рядок | accepted |
| [0008](0008-ecr-call-thread-model.md) | Модель потоків виклику ECR: один потік 1С; `Disconnect()` не з хука | accepted |
| [0009](0009-provider-refcount-in-provider.md) | Облік посилань `provider_init` — у провайдері, а не в обгортці | accepted |
| [0010](0010-init-policy-in-wrapper.md) | Політика `INIT` в обгортці: нуль провайдерів = помилка; повторний `INIT` ідемпотентний за виміром | accepted |
| [0011](0011-dps-imitation-standalone-tool.md) | Імітація ДПС — окремий інструмент зі станом, спільний `UapkiOracle` | accepted |
| [0012](0012-one-facade-object-one-device.md) | Один об'єкт фасаду БПО = один пристрій (#33 — not planned) | accepted |
| [0013](0013-duplicate-payment-guard-in-1c.md) | Захист від повторної оплати після 23/24 — на боці 1С | accepted |
| [0014](0014-logging-on-spdlog.md) | Логування лишається на spdlog | superseded by 0026 |
| [0015](0015-ssi-connection-per-request.md) | Драйвер SSI відкриває з'єднання на запит, без фонового утримання | accepted |
| [0016](0016-ssi-fate-by-transaction-uid.md) | Доля операції SSI — за номером операції каси; номер — `ИдентификаторЗапроса` | accepted |
| [0017](0017-original-operation-references.md) | Повернення й скасування отримують усі вихідні реквізити | accepted |
| [0018](0018-ssi-own-fate-shared-snapshot-shape.md) | Драйвер SSI має власну машину долі; спільна лише форма знімка | superseded by 0020 |
| [0019](0019-ssi-protocol-description-and-field-records.md) | Опис протоколу SSI — власний, у публічному репо; документ SSI і сирі записи — поза ним | accepted |
| [0020](0020-shared-acquiring-operation.md) | Життєвий цикл фінансової операції — один клас `AcquiringOperation` для всіх драйверів еквайрингу | accepted |
| [0021](0021-component-gives-operation-verdict.md) | Чим закінчилась операція, каже компонента: вердикт драйвера і підсумок за ідентифікатором запиту | accepted |
| [0022](0022-opaque-payment-reference.md) | Реквізити для повернення й скасування — один непрозорий рядок `reference` | accepted |
| [0023](0023-ssi-device-id-by-target.md) | SSI: `ИДУстройства` залежить від термінала й мерчанта; один об'єкт — кілька терміналів почергово | accepted |
| [0024](0024-journal-writes-only-allowed.md) | Журнал, польовий запис і еталон мають один формат; у файл іде лише дозволене | accepted |
| [0025](0025-one-journal-per-process.md) | Журнал один на процес і пишеться лише за заданим шляхом | accepted |
| [0026](0026-logging-without-spdlog.md) | Логування без spdlog: макроси пишуть у власний журнал | accepted |
| [0027](0027-one-acquiring-exit.md) | Еквайринг має один вихід до 1С — БПО: прямий клас, асинхронна пара, події й старі JSON-виходи прибрано | accepted |
| [0028](0028-component-does-not-decide.md) | Компонента не вирішує за облікову систему: гейта немає, долю з'ясовує, а далі вирішує 1С | accepted |
