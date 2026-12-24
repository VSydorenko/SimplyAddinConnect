#pragma once
#include "../core/AddInNative.h"
#include "../platform/ResultEnvelope.h"
#include <map>
#include <optional>
#include <string>

/// Спільна КОНТРАКТНА половина БПО-фасадів — усе, що однакове для будь-якого типу
/// обладнання. Типу обладнання, протоколу й драйвера цей клас не знає.
///
/// Контракт «Подключаемое оборудование» — docs/architecture/bpo-contract.md §2.
/// Послідовність підключення жорстка: УстановитьПараметр("EquipmentType", …) →
/// УстановитьПараметр(…) × N → Подключить(ИДУстройства[OUT]). Тому параметри
/// накопичуються НА ОБ'ЄКТІ, і один об'єкт обслуговує рівно ОДИН пристрій:
/// параметри другого затерли б перший. EquipmentType починає нову передачу: накопичене до нього стирається.
///
/// Нащадок реалізує гачки нижче й кличе RegisterSystemMethods() у своєму конструкторі.
class BpoFacadeBase : public AddInNative {
protected:
    BpoFacadeBase();

    /// ЗМІННА частина паспорта драйвера. Решту XML (версії, IntegrationComponent,
    /// MainDriverInstalled, IsEmulator, LocalizationSupported, LogIsEnabled і LogPath зі стану
    /// журналу) складає база — це контрактні поля, однакові для всіх фасадів (bpo-contract.md §4.2).
    struct DriverInfo {
        std::string name;            ///< DriverDescription@Name
        std::string description;     ///< @Description
        std::string equipmentType;   ///< @EquipmentType — рядок ІТС (POSTerminal / LabelPrinter)
    };

    // ======================= гачки нащадка =======================

    /// Число ревізії інтерфейсу = ВИБІР РОЗКЛАДКИ ПАРАМЕТРІВ, а не «наскільки ми сучасні».
    virtual int InterfaceRevision() const = 0;
    virtual DriverInfo BuildDriverInfo() const = 0;
    /// XML форми налаштувань: корінь Settings → Page → Group → Parameter@TypeValue.
    virtual std::string BuildSettingsXml() const = 0;
    /// XML додаткових дій. Дефолт — порожній набір.
    virtual std::string BuildActionsXml() const;
    /// ⚠️ 1С передає ІМ'Я ЗНАЧЕННЯ ПЕРЕЛІКУ (ЭквайринговыйТерминал / ПринтерЭтикеток),
    /// а не англійський рядок ІТС. Порівнювати толерантно (§4.1 контракту).
    virtual bool AcceptEquipmentType(const std::string& value) const = 0;
    /// Фактичне підключення з накопичених параметрів. Нащадок сам вирішує, який
    /// ИДУстройства віддати: синтезований чи справжній id від драйвера.
    /// При невдачі САМ ставить lastError через SetError і повертає false.
    virtual bool OpenDevice(std::string& deviceIdOut) = 0;
    /// У деструкторі пристрій закриває НАЩАДОК: з деструктора бази віртуальний виклик до нього вже не дійде.
    virtual void CloseDevice() = 0;
    /// Тіло ТестУстройства: перевірка ПАРАМЕТРІВ + досяжності обладнання.
    /// При невдачі сам ставить lastError; resultOut — текст для адміністратора.
    virtual bool ProbeDevice(std::string& resultOut, bool& demoOut) = 0;
    /// Виконання додаткової дії з BuildActionsXml. Дефолт — «невідома дія».
    virtual bool RunAction(const std::string& name);

    /// Реєструє системну половину контракту. Нащадок кличе її у своєму конструкторі
    /// ПЕРЕД реєстрацією власних методів.
    void RegisterSystemMethods();

    // ======================= сервіси для нащадків =======================

    /// Виданий при Подключить. Порожній = не підключено.
    const std::string& DeviceId() const { return deviceId_; }
    /// Перевіряє, що ИДУстройства збігається з виданим. При розбіжності ставить
    /// lastError і повертає false.
    bool CheckDeviceId(const std::string& deviceId);

    /// Накопичене через УстановитьПараметр.
    std::string Param(const char* name, const std::string& fallback = "") const;
    /// Булевий параметр форми налаштувань. Приймає true/false/1/0/да/нет/так/ні
    /// незалежно від регістру — 1С передає Boolean-параметр БУЛЕВИМ, а не рядком,
    /// і VariantToString зводить його до "true"/"false".
    bool ParamBool(const char* name, bool fallback) const;
    const std::map<std::string, std::string>& Params() const { return params_; }

    /// lastError для ПолучитьОшибку / ПоследняяОшибкаJSON. source — "bank"/"terminal"/"component";
    /// deviceCode — сирий код пристрою або порожній; machine — машинні поля 22/23/24
    /// (invoiceNumber, rrn, approvedAmount, requestedAmount, cancelCode; docs/architecture/bpo-contract.md §4.3).
    void SetError(int code, const std::string& description,
                  const std::string& source = "component", const std::string& deviceCode = std::string(),
                  const nlohmann::json& machine = nlohmann::json::object());
    /// lastError з конверта: число за категорією, source/deviceCode/машинні поля — з конверта,
    /// текст називає код пристрою.
    void SetErrorFromEnv(const ResultEnvelope& env);
    void ClearError();
    int LastErrorCode() const { return lastErrorCode_; }
    const std::string& LastErrorText() const { return lastErrorDesc_; }
    /// Поточний lastError рядком JSON {code, name, source, deviceCode, description} (+ машинні
    /// поля 22/23/24). lastError НЕ чіпає - той самий інваріант, що в ИсходПоследнейОперацииJSON.
    std::string LastErrorJson() const;
    /// Хвіст методу: ставить lastError із конверта і повертає значення для 1С.
    bool MapEnvToBool(const ResultEnvelope& env);
    /// ЄДИНА числова таксономія на всю компоненту (таблиця kCodes у BpoFacadeBase.cpp).
    /// Не робити віртуальною: кожен новий драйвер завів би свою нумерацію.
    /// Мапить ЛИШЕ категорії: сирий код пристрою (напр. "0017") числом НЕ проходить.
    static int CodeToInt(const std::string& code);
    /// Зворотне до CodeToInt: категорія за числом; невідоме число — порожній рядок.
    static std::string CodeName(int code);
    /// Рядкове поле з payload конверта; відсутнє поле → порожній рядок.
    static std::string PayloadStr(const ResultEnvelope& env, const char* field);

    /// ⚠️ Толерантне читання вхідного параметра в рядок. Пряме
    /// static_cast<std::string>(VH) КИДАЄ на всьому, крім VTYPE_PWSTR, а 1С передає
    /// параметри форми налаштувань їхніми ОГОЛОШЕНИМИ типами: Port/Baud/DotsPerMm —
    /// числами, VoidAsRefund — булевим.
    static std::string VariantToString(VH value);
    /// Число параметра; nullopt - передано не число, зокрема рядок із числом чи порожнє. Нулем його не підміняємо:
    /// нуль замість суми пішов би на термінал.
    static std::optional<double> VariantToNumber(VH value);

    static std::string ToUpperAscii(std::string s);

private:
    std::map<std::string, std::string> params_;   ///< накопичене через УстановитьПараметр
    std::string deviceId_;                        ///< видане при Подключить
    int lastErrorCode_ = 0;
    std::string lastErrorDesc_;
    // Поруч із числом і текстом (docs/architecture/bpo-contract.md §4.3): решта полів ПоследняяОшибкаJSON. Чистить ClearError.
    std::string lastErrorName_;                                   ///< категорія
    std::string lastErrorSource_;                                 ///< bank / terminal / component
    std::string lastErrorDeviceCode_;                             ///< сирий код пристрою
    nlohmann::json lastErrorMachine_ = nlohmann::json::object();  ///< машинні поля 22/23/24
};
