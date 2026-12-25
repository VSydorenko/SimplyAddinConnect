#pragma once
#include <string>
#include <vector>
#include "../platform/HidingRules.h"

/// Правила журналу для фасадів: системні методи БПО, принтер етикеток, SimplyPRRODriverInfo, TestComponent.
/// Самі дані: класів компоненти файл не знає, тож їх проходять і приклади.
/// Клас без власної таблиці йде за таблицею ядра: видно метод, ok і код помилки, значення приховано.
namespace FacadeHiding {

/// Системні методи БПО разом із правилами класу own. settings - імена параметрів форми налаштувань класу понад
/// EquipmentType, LogPath, LogLevel; їхні значення own описує ключами "SetParameter/<ім'я>".
/// Віддає конкретний клас, а не BpoFacadeBase: фасад без своєї таблиці нічого не відкриває.
Hiding::Table BpoTable(std::vector<std::string> settings, std::vector<Hiding::Entry> own);

const Hiding::Table& LabelPrinter();
const Hiding::Table& PrroDriverInfo();
const Hiding::Table& TestComponent();

} // namespace FacadeHiding
