#pragma once
#include <string>
#include "../../platform/HidingRules.h"

/// Правила журналу для ВызватьUAPKI: метод і поле протоколу UAPKI -> що з нього видно.
/// Самі дані: ні бібліотеки, ні класу компоненти файл не знає, тож збирається й без UAPKI.
namespace UapkiHiding {

const Hiding::Table& Rules();

/// Метод протоколу. Ім'я методу дає 1С, тож у msg воно йде лише після цієї звірки.
bool IsKnownMethod(const std::string& method);

} // namespace UapkiHiding
