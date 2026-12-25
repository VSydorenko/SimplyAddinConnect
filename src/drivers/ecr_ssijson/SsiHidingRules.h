#pragma once
#include "../../platform/HidingRules.h"

/// Правила журналу для кадрів SSI ECR JSON (ADR-0024): без драйвера, з'єднання й журналу.
namespace SsiHiding {

/// Дані кадру в обидва боки - JSON без заголовка й LRC: Hiding::Hide(Frames(), метод запиту, Place::Frame, текст).
const Hiding::Table& Frames();

} // namespace SsiHiding
