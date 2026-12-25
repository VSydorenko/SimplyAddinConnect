#pragma once
// Єдині поля результату, спільні для драйверів еквайрингу
// (docs/specs/2026-12-23-acquiring-standard-design.md §5.1.5).
#include <string>

/// Номер картки лише маскою: відкрито щонайбільше перші 6 і останні 4 цифри. Уже замаскований не змінюється.
std::string AcquiringMaskPan(const std::string& pan);

/// Дата (dd/MM/yyyy або dd.MM.yyyy) і час (HH:mm:ss) термінала -> yyyy-MM-ddTHH:mm:ss; не розібрано - порожньо.
std::string AcquiringDateTime(const std::string& date, const std::string& time);

/// Задовге значення - порожньо й WARN: обрізаний реквізит виглядав би справжнім.
std::string AcquiringRrn(std::string rrn);
std::string AcquiringInvoiceNumber(std::string number);

/// Без крайніх пробілів: форми 1С і термінали подекуди дають " " замість порожнього.
std::string AcquiringTrim(const std::string& s);

/// Сума, номер чека й час одним рядком для description: лише те, що термінал назвав. amount - гривні рядком без «грн»,
/// dateTime - з AcquiringDateTime.
std::string AcquiringRecordText(const std::string& amount, const std::string& invoiceNumber, std::string dateTime);

/// Рядок термінала для журналу й тексту касиру: до 32 символів UTF-8, без керівних.
std::string AcquiringPrintable(const std::string& s);
