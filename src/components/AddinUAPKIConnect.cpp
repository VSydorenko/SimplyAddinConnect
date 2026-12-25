#include "../core/pch.h"
#include "AddinUAPKIConnect.h"
#include "../helpers/UAPKIConnect/UAPKIConnectHelper.h"
#include "../helpers/UAPKIConnect/UapkiHidingRules.h"
#include "../helpers/ServiceTools.h"
#include <nlohmann/json.hpp>

// Регистрация компонента через статический член класса
REGISTER_COMPONENT(u"AddinUAPKIConnect", AddinUAPKIConnect)

// Конструктор класса
AddinUAPKIConnect::AddinUAPKIConnect() {
    REPORT_INFO("Инициализация компонента AddinUAPKIConnect");
    
    // Регистрируем методы компонента
    RegisterMethods();
}

// Деструктор класса
AddinUAPKIConnect::~AddinUAPKIConnect() {
    // Логируем завершение работы компонента
    REPORT_INFO("Завершение работы компонента AddinUAPKIConnect");
}

// Регистрация методов компонента
void AddinUAPKIConnect::RegisterMethods() {
    // Регистрируем метод CallUapki/ВызватьUAPKI, который будет точкой входа
    // для всех вызовов библиотеки UAPKI
    AddFunction(u"CallUapki", u"ВызватьUAPKI",
        [&](VH method, VH jsonParams) {
            try {
                // Преобразуем параметр method из VariantHelper в строку
                std::string methodStr = static_cast<std::string>(method);
                
                // Получаем строку параметров из второго аргумента
                std::string paramsStr = static_cast<std::string>(jsonParams);
                
                std::string jsonResponse;
                
                // Вызываем метод CallUapki для выполнения команды UAPKI
                bool success = this->CallUapki(methodStr, paramsStr, jsonResponse);
                
                // Устанавливаем результат (успешный или с ошибкой)
                this->result = jsonResponse;
                
                return success;
            }
            catch (const std::exception& e) {
                // Обработка исключений - возвращаем ошибку в формате JSON.
                // Через nlohmann::json + dump(), а не конкатенацией строк: текст исключения
                // может содержать '"' и '\', и без экранирования JSON ломается на стороне 1С.
                // error_handler=replace: e.what() может быть невалидным UTF-8 (ANSI-текст
                // нативной библиотеки с кириллическим путём) — без этого dump() сам кинул бы
                // type_error(316). Тот же приём — EcrJsonCodec.cpp:10-12.
                const std::string errorMessage = ServiceTools::Foreign(e.what());   // 1С получает текст без отметок
                this->result = nlohmann::json{ {"errorCode", 500}, {"error", ServiceTools::SplitForeign(errorMessage).clean} }
                    .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

                // Логирование ошибки
                REPORT_ERROR("Исключение C++ при вызове UAPKI: " + errorMessage);
                
                return false;
            }
            catch (...) {
                // Обработка неизвестных исключений
                this->result = "{\"errorCode\":500,\"error\":\"Unknown error\"}";
                
                // Логирование неизвестной ошибки
                REPORT_ERROR("Неизвестное исключение при вызове метода UAPKI");
                
                return false;
            }
        },
        // Имена параметров - ключи таблицы UapkiHidingRules
        std::vector<ParamSpec>{ { u"Method", u"Метод", false, DefaultHelper(u"sign") },
                                { u"Params", u"Параметры", false, DefaultHelper(u"") } }
    );
    
    // Логирование успешной регистрации методов
    REPORT_INFO("Регистрация методов компонента UAPKI завершена");
}

const Hiding::Table& AddinUAPKIConnect::JournalRules() const {
    return UapkiHiding::Rules();
}

// Метод для вызова команды UAPKI
bool AddinUAPKIConnect::CallUapki(const std::string& method, const std::string& paramsString, std::string& jsonResponse) {
    try {
        // Ошибка UAPKI уже в JSON-ответе (errorCode + error) — БЕЗ REPORT_ERROR.
        // Контракт (docs/integration-1c/uapki.md §7): успех 1С определяет по errorCode и
        // сама решает, что показать человеку. REPORT_ERROR вызвал бы AddError, и 1С
        // показала бы дубль сообщением на штатных отказах: CERT_INFO на файле ключа
        // (4145), CLOSE без OPEN (4121), неверный пароль в OPEN. AddError остаётся
        // только для исключений C++ ниже и в лямбде RegisterMethods.
        // Запрос и ответ пишет журнал вызовов (call и ret); отказ виден и на уровне Warn, где их нет.
        const bool success = UAPKIConnectHelper::ExecuteUapkiCommand(method, paramsString, jsonResponse);
        if (!success) REPORT_WARN(UAPKIConnectHelper::RefusalText(method, jsonResponse));
        return success;
    }
    catch (const std::exception& e) {
        const std::string errorMessage = ServiceTools::Foreign(e.what());
        REPORT_ERROR("Исключение при вызове метода UAPKI " + UAPKIConnectHelper::MethodForText(method) + ": " + errorMessage);
        // Через nlohmann::json + dump() — конкатенация ломает JSON, если errorMessage
        // содержит '"' или '\' (см. аналогичный фикс в лямбде RegisterMethods выше).
        // error_handler=replace: тот же приём — EcrJsonCodec.cpp:10-12 (невалидный UTF-8
        // в errorMessage не должен ронять dump() прямо внутри catch).
        jsonResponse = nlohmann::json{ {"errorCode", 500}, {"error", "Exception: " + ServiceTools::SplitForeign(errorMessage).clean} }
            .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        return false;
    }
    catch (...) {
        REPORT_ERROR("Неизвестное исключение при вызове метода UAPKI " + UAPKIConnectHelper::MethodForText(method));
        jsonResponse = "{\"errorCode\":500,\"error\":\"Unknown exception\"}";
        return false;
    }
}