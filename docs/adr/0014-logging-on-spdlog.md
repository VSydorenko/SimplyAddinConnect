# ADR-0014: Логування лишається на spdlog

Status: superseded by ADR-0026 (2026-12-24)
Decided by: owner
Spec: docs/architecture/core.md §5.1

## Context
Раніше планувалося замінити spdlog власним тонким логером і додати окремий канал wire-трейсу. Реально spdlog закріплено
на релізному тегу й статично лінкується в DLL, а wire-трейс зроблено хуком сесії. Питання «чи це рішення, чи дрейф»
потребувало слова власника.

## Decision
Рішення власника 2026-12-11: лишаємося на spdlog; намір замінити його власним тонким логером знято. Прямий доступ до
spdlog у компонентах і драйверах заборонено: лише макроси `REPORT_*` і `NEUTRAL_REPORT_*` з `ServiceTools.h`, тож
вибір бібліотеки ізольований в одному файлі.

## Why
- `src/helpers/ServiceTools_Log.cpp` — єдине місце в `src/`, що звертається до spdlog; конвенція записана в `AGENTS.md`
  («Конвенції коду») і `docs/architecture/core.md` §5.1.
- Сабмодуль `extern/spdlog` стоїть на релізному тегу v1.17.0; ліцензію вказано в `THIRD-PARTY-NOTICES.md`, який входить
  у ZIP поставки.
- Wire-трейс — це `DeviceSession::SetWireTraceHandler` (`src/transport/DeviceSession.h`), а не окремий логер.

## Rejected
- Власний тонкий логер — власник відхилив; причини окремо не називав, вимоги, яку spdlog не покриває, у проєкті
  не зафіксовано.

## Consequences
Оновлення spdlog — перемиканням сабмодуля на новий тег із новим рядком у `THIRD-PARTY-NOTICES.md`. Прямі виклики
`spdlog::` поза `ServiceTools_Log.cpp` — порушення конвенції (у `tests/` він використовується напряму лише в
харнесі ядра).
