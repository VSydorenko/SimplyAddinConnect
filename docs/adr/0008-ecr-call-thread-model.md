# ADR-0008: Модель потоків виклику драйвера ECRPrivatJSON — один потік 1С; `Disconnect()` не з хука

Status: accepted 2026-09-05
Decided by: architect
Amended: 2026-12-23, порядок закриття через `AcquiringOperation` (#100); 2026-12-24, потоку асинхронної операції немає (ADR-0027)
Spec: docs/architecture/ecrprivatjson.md §6.1

## Context
У драйвері одночасно живуть потік 1С, dispatcher-хук `DeviceSession`, супервізор реконекту, worker `JobEngine` і
poller. `Stop()` сесії з dispatcher-потоку не робить self-join; а `session_.reset()` без гарантії, що жоден запит
не в польоті, дав би use-after-free.

## Decision
`Connect`, `Disconnect` і `ExecuteInternal` викликаються лише з потоку 1С й не конкурують між собою.
`Disconnect()` не викликається з хука стану (`SetConnectionStateHandler`/dispatcher-потік). Захисту від виклику з
другого потоку навмисно немає: порядок закриття в `Disconnect()` і обидва `JobEngine` вибудовано під цю модель.

## Why
- `EcrPrivatJsonDriver::Disconnect` (`src/drivers/ecr_privatjson/EcrPrivatJsonDriver.cpp`) має фіксований порядок:
  `closing_` → `job_.Join()` → `session_->Stop()` → `recoveryJob_.Join()` → `session_.reset()`. Він безпечний лише
  тоді, коли жоден запит не йде з іншого потоку.
- `EcrPrivatJsonDriver::ExecuteInternal` забирає `pendingRequestId_` і перевіряє `Pending` двома окремими локами
  `outcomeMutex_`: для двох одночасних викликів `requestId` міг би прилипнути до чужої операції.
- `JobEngine::Start`/`Join` серіалізовано `startMutex_` у `src/platform/JobEngine.cpp`, але це закриває лише сам
  `JobEngine`, не `session_`.
- Нині драйвер кличе тільки потік 1С, тому додатковий захист нічого не купує (YAGNI).

## Rejected
- Загальний м'ютекс на весь `ExecuteInternal`/`Disconnect` — нині не потрібен, а лок на довгу операцію (до
  операційного таймауту) блокував би сам `Disconnect`.
- `shared_ptr` на сесію замість `Stop()` + `reset()` у фіксованому порядку — зайвий за цієї моделі.

## Consequences
Розширення 1С не має кликати драйвер із фонового завдання чи таймера: перше таке використання знімає припущення
й вимагає перегляду (зокрема об'єднання забору `requestId` і перевірки `Pending` в один критичний блок). Тримається
модель конвенцією, а не інваріантом коду — тому міняти порядок закриття в `Disconnect` чи «спрощувати» його без цього
перегляду не можна.

## Amendment 2026-12-23 (#100)
Операцію веде `AcquiringOperation` (ADR-0020). Модель одного потоку 1С для `session_` чинна далі; змінився лише порядок закриття:
`closing_` → `AcquiringOperation::Close(дія)`, а в дії `session_->Stop()` → `recoveryJob_.Join()` → `session_.reset()`. `Close`
чекає активну операцію й тримає слот, тож нова команда в закриття не вклиниться, а паралельна дістане `CONCURRENT`.
- `Connect` відкриває нову сесію в тій самій дії й знімає `closing_` **одразу після** закриття старої: інакше відновлення не
  стартує, і доля «очікує» лишиться без виконавця.
- `Close`, `Connect` і `Disconnect` не кличуть з методів порту, з дії та з `recoveryJob_`: вони чекали б самі на себе.
- Ідентифікатор запиту й гейт перевіряє клас одним входом; застереження про два локи `outcomeMutex_` більше не діє.

## Amendment 2026-12-24 (#130)
Асинхронну пару прибрано ([ADR-0027](0027-one-acquiring-exit.md)): команду веде сам потік 1С, окремого worker операції
немає. `JobEngine` лишився лише для фонового з'ясування. Модель одного потоку 1С чинна.
