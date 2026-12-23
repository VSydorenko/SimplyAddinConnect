#pragma once

#include <cstddef>
#include <string>

/// Чек SSI (GetLastReceipt.params.receipt) -> текст для ТекстСлипЧека, спека SSI §5.2.4.
/// JSON-масив верстається в рядки шириною width символів (кодових точок UTF-8), з'єднані "\n";
/// не масив - рядок як є; порожній чи з надто глибоким вкладенням - порожній.
std::string SsiReceiptToText(const std::string& receipt, std::size_t width = 32);
