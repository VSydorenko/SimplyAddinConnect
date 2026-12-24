#pragma once
// Непрозоре посилання на оплату (docs/specs/2026-12-23-acquiring-standard-design.md §5.3, ADR-0022). Що означають
// реквізити, кодек не знає: які з них видавати й вимагати, вирішують драйвер і фасад. У журнал посилання не писати.
#include <string>
#include "AcquiringJudgement.h"

// ⚠️ ФОРМАТ 1 ЗАМОРОЖЕНО: рядки роками лежать у базах 1С, і читати їх треба завжди. Інший склад чи запис - версія 2.
// КОЖНА майбутня версія мусить зберегти префікс "SA<число>." і той самий CRC (8 великих цифр після останньої крапки, від
// усього перед нею): інакше стара каса скаже «пошкоджене» замість «оновіть компоненту».
//
//   SA1.<протокол>.<ключ>=<значення>[.<ключ>=<значення>...].<CRC>
//
// Ключі, саме в цьому порядку: r - RRN, a - код авторизації, i - номер чека, t - термінал; порожні не пишуться.
// Значення: латинські літери, цифри, '_' і '-' як є, решта байтів UTF-8 - %XX великими.
// CRC - CRC-32 (IEEE, як у zip) від усього до останньої крапки без неї, 8 шістнадцяткових цифр великими.

/// Порожньо - реквізитів немає або рядок довший за 255 символів: обрізане посилання виглядало б справжнім.
/// protocol - малі латинські літери й цифри.
std::string AcquiringEncodeReference(const std::string& protocol, const AcquiringJudgement::Reference& requisites);

struct AcquiringDecodedReference {
    enum class Status {
        Empty,          ///< посилання не передано
        Usable,
        Damaged,        ///< змінено, обрізано чи складено не компонентою
        NewerVersion    ///< ціле, але формат новіший за відомий
    };
    Status                        status = Status::Damaged;
    std::string                   protocol;     ///< лише Usable
    AcquiringJudgement::Reference requisites;   ///< лише Usable
};
AcquiringDecodedReference AcquiringDecodeReference(const std::string& text);
