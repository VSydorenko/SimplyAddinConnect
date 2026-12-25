#pragma once

#include <string>

/// Чек ПриватБанку (params.receipt) -> чистий текст, рядки з'єднані "\n". N950 шле розмітку, решта - простий текст, він
/// проходить як є. Будь-який тег - межа рядка; пара pull-left і pull-right - один рядок «ліве праве», як в оригіналі.
/// Зламана розмітка - порожній рядок і причина в fault (інакше nullptr): пошкоджений текст у чек не йде. Винятків не кидає.
std::string PrivatReceiptToText(const std::string& receipt, const char*& fault) noexcept;
