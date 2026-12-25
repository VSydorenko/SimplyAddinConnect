#pragma once
#include "../core/AddInNative.h"
#include <map>
#include <string>
#include <vector>

/// Компонента 1С «опис драйвера ПРРО» — лише паспорт драйвера для картки «Драйверы оборудования».
/// Обладнання немає (issue #38).
///
/// Драйвер ПРРО simplyConnect (`СМП_simplyPRRO`) — код розширення 1С, а не зовнішня компонента.
/// Картка драйвера читає версію й опис методами ОБ'ЄКТА драйвера. Українська редакція кличе їх
/// через `НачатьВызов…` з колбеком на три параметри. Так платформа кличе лише метод компоненти,
/// тож чесно відповісти на такий виклик може тільки цей клас.
///
/// Контракт методів — docs/integration-1c/prro-driver-info.md. Розкладку `ПолучитьОписание`
/// звірено з кодом конфігурації (у цьому репо неперевірюване).
class SimplyPRRODriverInfo : public AddInNative {
public:
    static std::vector<std::u16string> names;
    SimplyPRRODriverInfo();

    /// Ревізія інтерфейсу: 3000 — та, у якій 1С знає форму `ПолучитьОписание` з 7 параметрами.
    static constexpr int kInterfaceRevision = 3000;

protected:
    const Hiding::Table& JournalRules() const override;

private:
    void RegisterMethods();
    /// Версія для картки: задана 1С через УстановитьПараметр("DriverVersion", …), інакше — версія компоненти.
    std::string DriverVersion() const;
    std::string DescriptionXml() const;
    /// Толерантне читання параметра 1С у рядок (число, булеве, порожнє — без винятку).
    static std::string VariantToString(VH value);

    std::map<std::string, std::string> params_;   ///< накопичене через УстановитьПараметр
};
