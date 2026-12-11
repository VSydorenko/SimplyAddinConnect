# ADR-0002: Ядро `AddInNative` — власна реалізація; публічний контракт заморожено

Status: accepted 2026-09-07
Decided by: owner
Spec: docs/architecture/core.md §1, §2, §3

## Context
Репозиторій походить від сторонньої шаблонної компоненти (перший коміт `b77510b` «Init repo», 2020); її `LICENSE`
було видалено, а успадкований код ядра лишався в дереві. Поки він там, MIT вимагає зберігати копірайт оригіналу, а
власник вирішив не спиратися на ту кодову базу й опублікувати проєкт під MIT з єдиним копірайтом. Сигнатури
`IComponentBase`, три експорти DLL і `tVariant` продиктовані платформою 1С — авторського права на них немає.

## Decision
Ядро `src/core/AddInNative.{h,cpp}` написано заново від структури даних, а не від чужого тексту: плоский реєстр
`PropDesc`/`MethDesc` з `unordered_map`-індексом імен, `VariantHelper` на явних `Get<T>`/`Set<T>`, конвертації через
WinAPI, один `Dispatch` з обгорткою `Guarded`, арності з `index_sequence`.

Публічний контракт для компонент не змінюється: `VH`, `ParamSpec`, `AddFunction`, `Ret`, `result`,
`REGISTER_COMPONENT`, `AddError`, `PostExternalEvent` і рівно три експорти DLL. Файли в `src/components`,
`src/drivers`, `src/helpers`, `src/platform`, `src/transport` переписуванням ядра не правляться.

Поведінкові відмінності від успадкованого коду — лише названі в `docs/architecture/core.md`: `VTYPE_R4` читається з
`fltVal` (§3.2), невалідний ввід конвертацій рядків дає U+FFFD замість винятку (§5.2), імена, що різняться лише
регістром, резолвляться на перше зареєстроване (§2.2). Будь-яка інша недокументована зміна поведінки ядра — дефект.

## Why
- `src/core/AddInNative.h` і `AddInNative.cpp`: `PropDesc`, `MethDesc`, `propIndex_`, `methIndex_`, `NormalizeName`,
  `Guarded`, `kMaxArity`, `Dispatch`, `VariantHelper::Get/Set`; `WCHAR2MB`/`MB2WCHAR` над
  `WideCharToMultiByte`/`MultiByteToWideChar`.
- `src/core/AddInNative.def` — рівно `GetClassObject`, `DestroyObject`, `GetClassNames`.
- `LICENSE` (MIT) і `THIRD-PARTY-NOTICES.md` (входить у ZIP поставки); заголовки SDK 1С у `include/` не під MIT —
  це застереження в `README.md`, розділ «Ліцензія».
- `tests/core_selftest.cpp` — сітка, під якою велося переписування; орієнтир походження — коміт `366214d`
  (останній коміт оригінального автора).

## Rejected
- Лишити похідний код під MIT з копірайтом оригіналу — власник не прийняв.
- Косметичне перейменування — авторства не змінює.
- Переписувати ще й компоненти та драйвери — контракт заморожено, потреби нема.

## Consequences
Зміна ядра, що потребує правки компонент, означає зламаний контракт. Зміна авторства реалізації не змішується зі
зміною поведінки: відомий інертний дефект `TypeError` (зрізання типу винятку) відкладено саме з цієї причини —
`docs/tech-debt.md` TD-1, не «виправляти між іншим».
