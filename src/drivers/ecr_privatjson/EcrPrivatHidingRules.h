#pragma once
#include "../../platform/HidingRules.h"

/// Правила журналу для кадрів ECR ПриватБанк JSON (ADR-0024): без драйвера, з'єднання й журналу.
namespace EcrPrivatHiding {

/// Кадр в обидва боки - JSON без делімітера 0x00: Hiding::Hide(Frames(), метод протоколу, Place::Frame, текст).
const Hiding::Table& Frames();

} // namespace EcrPrivatHiding
