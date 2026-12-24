#include "../core/pch.h"
#include "AddinECRPrivatJSON.h"
#include "../helpers/ServiceTools.h"
#include "../platform/Journal.h"

// Реєстрація компоненти через статичний член класу + анти-стрип reference.
REGISTER_COMPONENT(u"ECRPrivatJSON", AddinECRPrivatJSON)

namespace {
// Таймаут короткого запиту версії ПЗ термінала (як хендшейк — з запасом).
constexpr int kInfoTimeoutMs = 5000;
}

AddinECRPrivatJSON::AddinECRPrivatJSON() {
    REPORT_INFO("Ініціалізація компоненти ECRPrivatJSON");
    RegisterMethods();
}

AddinECRPrivatJSON::~AddinECRPrivatJSON() {
    REPORT_INFO("Завершення роботи компоненти ECRPrivatJSON");
    driver_.Disconnect();
}

void AddinECRPrivatJSON::RegisterMethods() {
    // --- Підключення --------------------------------------------------------
    AddFunction(u"Connect", u"Подключить",
        Ret([this](VH connString) -> bool {
            try { return driver_.Connect(static_cast<std::string>(connString)); }
            catch (const std::exception& e) { REPORT_ERROR(std::string("Помилка Connect: ") + e.what()); return false; }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"connString", u"СтрокаПодключения", /*required*/true, {} } });

    AddProcedure(u"Disconnect", u"Отключить",
        MethFunction(std::function<void()>([this]() {
            try { driver_.Disconnect(); }
            catch (const std::exception& e) { REPORT_ERROR(std::string("Помилка Disconnect: ") + e.what()); }
        })));

    // Подключен = «термінал підтвердив готовність», а не «сокет відкритий» (ecrprivatjson.md §5.2):
    // «сокет є, а термінал не чує» касі нічим не корисний.
    AddFunction(u"IsConnected", u"Подключен",
        Ret([this]() -> bool { return driver_.IsReady(); }));

    // --- Синхронні операції -------------------------------------------------
    // runSync ставить this->result рядком JSON (ResultEnvelope) і повертає env.ok.
    // Хендлери, що кличуть runSync, — «голі» void-лямбди (НЕ через Ret): runSync
    // сам присвоює this->result, тож Ret перезаписав би корисний результат (AGENTS.md).
    // Виняток зазвичай уже перехопив клас операції й віддав конвертом EXCEPTION, тож про помилку для 1С
    // (REPORT_ERROR -> AddError) повідомляє runSync - і для нього, і для catch хендлера.
    auto runSync = [this](const char* name, ResultEnvelope env) -> bool {
        if (env.code == "EXCEPTION") REPORT_ERROR(std::string("Помилка ") + name + ": " + env.description);
        lastResultJson_ = env.ToJson().dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        this->result = lastResultJson_;
        return env.ok;
    };

    // 0-параметрові методи: MethFunction0 (без VH). Раніше були (VH) без ParamSpec → 1С
    // вважала їх 1-параметровими й давала "Недостаточно фактических параметров" при виклику без аргументів.
    AddFunction(u"CheckConnection", u"ПроверитьСвязь",
        MethFunction(std::function<void()>([this, runSync]() {
            try { runSync("ПроверитьСвязь", driver_.CheckConnection()); }
            catch (const std::exception& e) { runSync("ПроверитьСвязь", ResultEnvelope::Fail("EXCEPTION", e.what())); }
        })));

    AddFunction(u"GetTerminalInfo", u"ВерсияПО",
        MethFunction(std::function<void()>([this, runSync]() {
            try { runSync("ВерсияПО", driver_.Execute("GetTerminalInfo", nlohmann::json::object(), kInfoTimeoutMs)); }
            catch (const std::exception& e) { runSync("ВерсияПО", ResultEnvelope::Fail("EXCEPTION", e.what())); }
        })));

    AddFunction(u"Purchase", u"Оплата",
        [this, runSync](VH amount) {
            try { runSync("Оплата", AcquiringOutwardEnvelope(driver_.Purchase(static_cast<std::string>(amount)))); }
            catch (const std::exception& e) { runSync("Оплата", ResultEnvelope::Fail("EXCEPTION", e.what())); }
        },
        std::vector<ParamSpec>{ ParamSpec{ u"amount", u"Сумма", true, {} } });

    AddFunction(u"Refund", u"Возврат",
        [this, runSync](VH amount, VH rrn) {
            try {
                runSync("Возврат", AcquiringOutwardEnvelope(
                    driver_.Refund(static_cast<std::string>(amount), static_cast<std::string>(rrn))));
            }
            catch (const std::exception& e) { runSync("Возврат", ResultEnvelope::Fail("EXCEPTION", e.what())); }
        },
        std::vector<ParamSpec>{ ParamSpec{ u"amount", u"Сумма", true, {} }, ParamSpec{ u"rrn", u"RRN", true, {} } });

    AddFunction(u"GetReceiptInfo", u"ПолучитьЧек",
        [this, runSync](VH invoice) {
            try { runSync("ПолучитьЧек", driver_.GetReceiptInfo(static_cast<std::string>(invoice))); }
            catch (const std::exception& e) { runSync("ПолучитьЧек", ResultEnvelope::Fail("EXCEPTION", e.what())); }
        },
        std::vector<ParamSpec>{ ParamSpec{ u"invoiceNumber", u"НомерЧека", true, {} } });

    // --- Звіти для звірки з обліковою системою (протокол §5.17/§5.18) -----------
    // merchantId необов'язковий (дефолт "0" — усі мерчанти за замовчуванням).
    AddFunction(u"Audit", u"ХОтчет",
        [this, runSync](VH merchantId) {
            try { runSync("ХОтчет", driver_.Audit(static_cast<std::string>(merchantId))); }
            catch (const std::exception& e) { runSync("ХОтчет", ResultEnvelope::Fail("EXCEPTION", e.what())); }
        },
        std::vector<ParamSpec>{ ParamSpec{ u"merchantId", u"ИндексМерчанта", false, DefaultHelper(u"0") } });

    AddFunction(u"Verify", u"Сверка",
        [this, runSync](VH merchantId) {
            try { runSync("Сверка", driver_.Verify(static_cast<std::string>(merchantId))); }
            catch (const std::exception& e) { runSync("Сверка", ResultEnvelope::Fail("EXCEPTION", e.what())); }
        },
        std::vector<ParamSpec>{ ParamSpec{ u"merchantId", u"ИндексМерчанта", false, DefaultHelper(u"0") } });

    // --- Асинхронні операції ------------------------------------------------
    AddFunction(u"StartPurchase", u"НачатьОплату",
        Ret([this](VH amount) -> bool {
            try { return driver_.StartPurchase(static_cast<std::string>(amount)); }
            catch (const std::exception& e) { REPORT_ERROR(std::string("Помилка НачатьОплату: ") + e.what()); return false; }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"amount", u"Сумма", true, {} } });

    AddFunction(u"StartRefund", u"НачатьВозврат",
        Ret([this](VH amount, VH rrn) -> bool {
            try { return driver_.StartRefund(static_cast<std::string>(amount), static_cast<std::string>(rrn)); }
            catch (const std::exception& e) { REPORT_ERROR(std::string("Помилка НачатьВозврат: ") + e.what()); return false; }
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"amount", u"Сумма", true, {} }, ParamSpec{ u"rrn", u"RRN", true, {} } });

    AddFunction(u"OperationState", u"СостояниеОперации",
        Ret([this]() -> int { return static_cast<int>(driver_.OperationState()); }));

    AddFunction(u"OperationResult", u"РезультатОперацииJSON",
        Ret([this]() -> std::string {
            // Стан - ДО читання: операція, що завершилась між двома кроками, інакше віддала б старий синхронний
            // результат замість свого.
            const JobState state = driver_.OperationState();
            AcquiringReply out;
            if (driver_.TryGetOperationResult(out))
                return AcquiringOutwardEnvelope(out).ToJson().dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            // Поки операція йде, результату немає: попередній каса прочитала б як відповідь на неї.
            if (state == JobState::Running || state == JobState::Interrupting) return std::string("{}");
            return lastResultJson_;
        }));

    AddProcedure(u"CancelOperation", u"ПрерватьОперацию",
        MethFunction(std::function<void()>([this]() {
            try { driver_.CancelOperation(); }
            catch (const std::exception& e) { REPORT_ERROR(std::string("Помилка ПрерватьОперацию: ") + e.what()); }
        })));

    AddFunction(u"LastStatus", u"СтатусТерминала",
        Ret([this]() -> int { return driver_.LastStatus(); }));

    // --- Ідентичність / трасування ------------------------------------------
    AddFunction(u"Vendor", u"Вендор", Ret([this]() -> std::string { return driver_.Vendor(); }));
    AddFunction(u"Model", u"Модель", Ret([this]() -> std::string { return driver_.Model(); }));

    AddFunction(u"EnableTrace", u"ВключитьТрассировку",
        Ret([this](VH enable) -> bool {
            bool on = static_cast<bool>(enable);
            driver_.SetTrace(on);
            Journal::SetLevel(on ? Journal::Level::Trace : Journal::Level::Off);   // Off - рівень останнього ввімкнення
            REPORT_INFO(std::string("Трасування ") + (on ? "увімкнено" : "вимкнено") + " (діє з наступного Connect)");
            return on;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"enable", u"Включить", false, DefaultHelper(true) } });

    // Опційний пуш подій термінала в 1С через ВнешнееСобытие. За замовчуванням вимкнено;
    // якщо у 1С немає обробника ВнешнееСобытие — PostExternalEvent просто нічого не робить (не падає).
    AddFunction(u"EnableEvents", u"ВключитьСобытия",
        Ret([this](VH enable) -> bool {
            bool on = static_cast<bool>(enable);
            if (on) {
                // Обробник кличеться з poller/worker-потоку → PostExternalEvent потокобезпечний.
                driver_.SetEventHandler([this](const std::string& ev, const std::string& data) {
                    this->PostExternalEvent(AddInNative::MB2WCHAR(ev), AddInNative::MB2WCHAR(data));
                });
            } else {
                driver_.SetEventHandler(nullptr);
            }
            REPORT_INFO(std::string("Події термінала ") + (on ? "увімкнено" : "вимкнено"));
            return on;
        }),
        std::vector<ParamSpec>{ ParamSpec{ u"enable", u"Включить", false, DefaultHelper(true) } });

    AddFunction(u"InquireLastOutcome", u"ИсходПоследнейОперацииJSON",
        Ret([this]() -> std::string {
            try {
                return driver_.InquireLastOutcome().ToJson()
                           .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            } catch (const std::exception& e) {
                REPORT_ERROR(std::string("Помилка ИсходПоследнейОперацииJSON: ") + e.what());
                return std::string("{}");
            }
        }));

    AddProcedure(u"SetRequestId", u"УстановитьИдентификаторЗапроса",
        MethFunction(std::function<void(VH)>([this](VH id) {
            try { driver_.SetRequestId(static_cast<std::string>(id), false); }
            catch (const std::exception& e) { REPORT_ERROR(std::string("Помилка УстановитьИдентификаторЗапроса: ") + e.what()); }
        })),
        std::vector<ParamSpec>{ ParamSpec{ u"id", u"ИдентификаторЗапроса", /*required*/true, {} } });

    REPORT_INFO("Реєстрація методів ECRPrivatJSON завершена");
}
