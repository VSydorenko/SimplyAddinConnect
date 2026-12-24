#include "../../core/pch.h"
#include "UAPKIConnectHelper.h"
#include "UapkiHidingRules.h"
#include "../ServiceTools.h"
#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <set>

// Подключаем Windows.h для доступа к функциям Windows API
#ifdef _WINDOWS
#include <Windows.h>
#include "version.h"                 // VERSION_FULL для каталога развёртывания провайдера
#include "UAPKIProviderResource.h"   // UAPKI_PROVIDER_RESOURCE_NAME (имя встроенного ресурса)

// Стрингификация неквотированного токена VERSION_FULL (напр. 3.0.2.97) в narrow-литерал "3.0.2.97"
#define UAPKI_STR2(x)   #x
#define UAPKI_STR(x)    UAPKI_STR2(x)
#endif

// Подключение библиотеки UAPKI только если определен WITH_UAPKI
#ifdef WITH_UAPKI
// Объявляем функции из библиотеки UAPKI
#define UAPKI_EXPORT    // локальное отключение dllimport

extern "C" {
    char* process(const char* request);
    void json_free(char* json);
}
#endif

#ifdef _WINDOWS
namespace {
    // Якорь-функция: используется исключительно как адрес внутри ТЕКУЩЕГО модуля (нашей DLL),
    // чтобы через GetModuleHandleExW(FROM_ADDRESS) получить дескриптор именно своей DLL,
    // а не хост-процесса 1cv8.exe. Не выполняет полезной работы.
    static void ModuleAnchor() {}
}
#endif

namespace {
    // Параметри INIT, що СПРАВДІ ініціалізував бібліотеку в цьому модулі (після
    // автоінʼєкції). Час життя = статики UAPKI того самого модуля. ADR-0010.
    std::mutex     g_initMutex;
    bool           g_hasInitParams = false;
    nlohmann::json g_initParams;

    // skipSelfTest — прапорець процедури, не конфігурація: у порівнянні не бере участі.
    nlohmann::json NormalizeInitParams(const nlohmann::json& p) {
        nlohmann::json c = p;
        if (c.is_object()) c.erase("skipSelfTest");
        return c;
    }
}

std::string UAPKIConnectHelper::MethodForText(const std::string& method) {
    return UapkiHiding::IsKnownMethod(method) ? method : ServiceTools::Foreign(method);
}

std::string UAPKIConnectHelper::RefusalText(const std::string& method, const std::string& responseJson) {
    const nlohmann::json response = nlohmann::json::parse(responseJson, nullptr, false);
    const auto code = response.is_object() ? response.find("errorCode") : response.end();
    const bool hasCode = code != response.end() && code->is_number_integer();
    return "Отказ UAPKI, метод " + MethodForText(method)
        + (hasCode ? ", errorCode " + std::to_string(code->get<long long>()) : std::string(", ответ без целого errorCode"));
}

// Определяет каталог собственной DLL (не хост-процесса 1cv8.exe) и возвращает его в UTF-8
bool UAPKIConnectHelper::GetOwnModuleDir(std::string& outUtf8Dir) {
#ifdef _WINDOWS
    HMODULE hMod = nullptr;

    // Получаем дескриптор именно СВОЕГО модуля через адрес функции внутри него.
    // GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT — не увеличиваем счётчик ссылок.
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ModuleAnchor),
            &hMod) || hMod == nullptr) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось получить дескриптор собственного модуля (GetModuleHandleExW), код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }

    // Буфер с запасом на случай длинных путей
    std::vector<wchar_t> pathBuf(32768, L'\0');
    DWORD len = GetModuleFileNameW(hMod, pathBuf.data(), static_cast<DWORD>(pathBuf.size()));
    if (len == 0 || len >= pathBuf.size()) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось получить путь к собственному модулю (GetModuleFileNameW), код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }

    std::wstring fullPath(pathBuf.data(), len);

    // Отрезаем имя файла, оставляем каталог с завершающим слешем
    size_t slashPos = fullPath.find_last_of(L"\\/");
    if (slashPos == std::wstring::npos) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось выделить каталог из пути собственного модуля");
        return false;
    }
    std::wstring dirPath = fullPath.substr(0, slashPos + 1); // включая завершающий слеш

    // Провайдер грузится ядром UAPKI через LoadLibraryW (патч сабмодуля, шаг A), поэтому
    // ANSI-совместимость пути больше не требуется — возвращаем каталог как есть.
    // Конвертируем wide (UTF-16) → UTF-8 через ServiceTools::SafeWCHAR2MB.
    // На Windows wchar_t 16-битный, поэтому корректно реинтерпретируем как char16_t.
    std::u16string u16dir(reinterpret_cast<const char16_t*>(dirPath.c_str()), dirPath.size());
    outUtf8Dir = ServiceTools::SafeWCHAR2MB(u16dir);
    return true;
#else
    (void)outUtf8Dir;
    NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Определение каталога собственного модуля поддерживается только на платформе Windows");
    return false;
#endif
}

// Разворачивает встроенный ресурс провайдера в каталог %LOCALAPPDATA% / SimplyAddinConnect / providers / <VERSION_FULL>
bool UAPKIConnectHelper::EnsureProviderDeployed(std::string& outUtf8Dir) {
#ifdef _WINDOWS
    // Имя файла провайдера с архитектурным суффиксом
#ifdef _WIN64
    const std::wstring providerFile = L"cm-pkcs12_x64.dll";
#else
    const std::wstring providerFile = L"cm-pkcs12_x86.dll";
#endif
    // Версия (VERSION_FULL из version.h) как компонент каталога — изоляция по версиям DLL.
    // VERSION_FULL — неквотированный токен (напр. 3.0.2.98); стрингифицируем в narrow и конвертируем в wide.
    const std::wstring versionW =
        ServiceTools::U16StringToWString(ServiceTools::SafeMB2WCHAR(UAPKI_STR(VERSION_FULL)));

    // Базовый каталог: %LOCALAPPDATA% (GetEnvironmentVariableW — без новых зависимостей от Shell32)
    std::vector<wchar_t> envBuf(32768, L'\0');
    DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf.data(), static_cast<DWORD>(envBuf.size()));
    if (envLen == 0 || envLen >= envBuf.size()) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось получить переменную окружения LOCALAPPDATA, код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }
    std::wstring baseDir(envBuf.data(), envLen);
    if (!baseDir.empty() && baseDir.back() != L'\\' && baseDir.back() != L'/') {
        baseDir += L'\\';
    }

    // Каталоги (поэтапно): %LOCALAPPDATA% / SimplyAddinConnect / providers / <VERSION_FULL>
    const std::wstring dirApp       = baseDir + L"SimplyAddinConnect";
    const std::wstring dirProviders = dirApp + L"\\providers";
    const std::wstring dirVersion   = dirProviders + L"\\" + versionW;
    const std::wstring targetDir    = dirVersion + L"\\";
    const std::wstring targetPath   = targetDir + providerFile;

    // Конвертация целевого каталога (UTF-16 → UTF-8) — общая для веток успеха
    auto targetDirToUtf8 = [&targetDir]() {
        std::u16string u16(reinterpret_cast<const char16_t*>(targetDir.c_str()), targetDir.size());
        return ServiceTools::SafeWCHAR2MB(u16);
    };

    // Уже развёрнут ранее (этот процесс или другой) — не перезаписываем
    if (GetFileAttributesW(targetPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        outUtf8Dir = targetDirToUtf8();
        NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Провайдер уже развёрнут в целевом каталоге, повторное развёртывание не требуется");
        return true;
    }

    // Дескриптор собственного модуля (тот же якорь ModuleAnchor, что и в GetOwnModuleDir)
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ModuleAnchor),
            &hMod) || hMod == nullptr) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось получить дескриптор собственного модуля для извлечения ресурса провайдера, код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }

    // Извлекаем встроенный RCDATA-ресурс провайдера.
    // 10 == RT_RCDATA; объектная цель собирается без UNICODE, поэтому макрос RT_RCDATA
    // раскрылся бы в ANSI-форму (LPSTR) и не подошёл к FindResourceW — используем MAKEINTRESOURCEW.
    HRSRC hRes = FindResourceW(hMod, UAPKI_PROVIDER_RESOURCE_NAME, MAKEINTRESOURCEW(10));
    if (hRes == nullptr) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Встроенный ресурс провайдера не найден (FindResourceW), код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }
    HGLOBAL hData = LoadResource(hMod, hRes);
    if (hData == nullptr) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось загрузить ресурс провайдера (LoadResource), код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }
    const void* pData = LockResource(hData);
    DWORD resSize = SizeofResource(hMod, hRes);
    if (pData == nullptr || resSize == 0) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Ресурс провайдера пуст или недоступен (LockResource/SizeofResource), код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }

    // Поэтапно создаём каталоги (игнорируя ERROR_ALREADY_EXISTS)
    auto ensureDir = [](const std::wstring& d) -> bool {
        if (CreateDirectoryW(d.c_str(), nullptr)) {
            return true;
        }
        return (GetLastError() == ERROR_ALREADY_EXISTS);
    };
    if (!ensureDir(dirApp) || !ensureDir(dirProviders) || !ensureDir(dirVersion)) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось создать каталог для развёртывания провайдера, код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }

    // Пишем во временное имя (уникальное по PID) — для атомарной замены против гонки процессов 1С
    const std::wstring tmpPath = targetPath + L".tmp_" + std::to_wstring(static_cast<unsigned long>(GetCurrentProcessId()));
    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось создать временный файл провайдера (CreateFileW), код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
        return false;
    }

    bool writeOk = true;
    const BYTE* p = static_cast<const BYTE*>(pData);
    DWORD remaining = resSize;
    while (remaining > 0) {
        DWORD written = 0;
        if (!WriteFile(hFile, p, remaining, &written, nullptr) || written == 0) {
            NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Ошибка записи файла провайдера (WriteFile), код ошибки: " + std::to_string(static_cast<unsigned long>(GetLastError())));
            writeOk = false;
            break;
        }
        p += written;
        remaining -= written;
    }
    CloseHandle(hFile);

    if (!writeOk) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    // Атомарное перемещение временного файла в целевой
    if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD moveErr = GetLastError();
        // Могли проиграть гонку другому процессу — но если целевой файл уже есть, это успех
        if (GetFileAttributesW(targetPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(tmpPath.c_str());
            NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Целевой файл провайдера развёрнут другим процессом — используем существующий");
        } else {
            DeleteFileW(tmpPath.c_str());
            NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось переместить временный файл провайдера в целевой (MoveFileExW), код ошибки: " + std::to_string(static_cast<unsigned long>(moveErr)));
            return false;
        }
    }

    outUtf8Dir = targetDirToUtf8();
    NEUTRAL_REPORT_INFO("UAPKIConnectHelper", "Провайдер cm-pkcs12 развёрнут из встроенного ресурса в профиль пользователя");
    return true;
#else
    (void)outUtf8Dir;
    NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Развёртывание встроенного провайдера поддерживается только на платформе Windows");
    return false;
#endif
}

// Определяет каталог провайдера: сначала рядом с собственной DLL, иначе — развёртывание ресурса
bool UAPKIConnectHelper::ResolveProviderDir(std::string& outUtf8Dir) {
#ifdef _WINDOWS
    // Имя файла провайдера с архитектурным суффиксом
#ifdef _WIN64
    const std::wstring providerFile = L"cm-pkcs12_x64.dll";
#else
    const std::wstring providerFile = L"cm-pkcs12_x86.dll";
#endif

    // Шаг 2: провайдер лежит рядом с собственной DLL (тесты, ручные/не-1С развёртывания)
    std::string dllDirUtf8;
    if (GetOwnModuleDir(dllDirUtf8)) {
        std::u16string u16dir = ServiceTools::SafeMB2WCHAR(dllDirUtf8.c_str());
        std::wstring candidate = ServiceTools::U16StringToWString(u16dir);
        if (!candidate.empty() && candidate.back() != L'\\' && candidate.back() != L'/') {
            candidate += L'\\';
        }
        candidate += providerFile;

        DWORD attrs = GetFileAttributesW(candidate.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            outUtf8Dir = dllDirUtf8;
            NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Провайдер найден рядом с собственной DLL");
            return true;
        }
    } else {
        NEUTRAL_REPORT_WARN("UAPKIConnectHelper", "Не удалось определить каталог собственной DLL — переходим к развёртыванию встроенного ресурса");
    }

    // Шаг 3: разворачиваем встроенный ресурс в %LOCALAPPDATA%
    return EnsureProviderDeployed(outUtf8Dir);
#else
    (void)outUtf8Dir;
    NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Определение каталога провайдера поддерживается только на платформе Windows");
    return false;
#endif
}

// Автоинъекция конфигурации провайдеров НКИ в параметры метода INIT
bool UAPKIConnectHelper::InjectProviderConfig(nlohmann::json& parameters) {
    // Архитектурный суффикс имени файла провайдера
#ifdef _WIN64
    const std::string archSuffix = "_x64";
#else
    const std::string archSuffix = "_x86";
#endif

    // parameters должен быть объектом
    if (!parameters.is_object()) {
        parameters = nlohmann::json::object();
    }

    if (!parameters.contains("cmProviders")) {
        // Провайдеры не заданы — определяем каталог тройным поиском (рядом с DLL или развёртывание ресурса)
        std::string providerDirUtf8;
        if (!ResolveProviderDir(providerDirUtf8)) {
            NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось определить каталог провайдера для автоинъекции конфигурации INIT");
            return false;
        }

        nlohmann::json provider;
        provider["lib"] = std::string("cm-pkcs12") + archSuffix;

        nlohmann::json cmProviders;
        cmProviders["dir"] = providerDirUtf8;
        cmProviders["allowedProviders"] = nlohmann::json::array({ provider });

        parameters["cmProviders"] = cmProviders;
        NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Поле cmProviders отсутствовало — добавлен провайдер по умолчанию cm-pkcs12" + archSuffix);
    } else {
        nlohmann::json& cmProviders = parameters["cmProviders"];
        if (!cmProviders.is_object()) {
            NEUTRAL_REPORT_WARN("UAPKIConnectHelper", "Поле cmProviders имеет некорректный тип (ожидался объект) — пересоздаём");
            cmProviders = nlohmann::json::object();
        }

        // Определяем, задал ли вызывающий каталог явно (шаг 1 — уважаем как есть)
        bool needDir = true;
        if (cmProviders.contains("dir") && cmProviders["dir"].is_string()) {
            needDir = cmProviders["dir"].get<std::string>().empty();
        }
        if (needDir) {
            // Каталог не задан — тройной поиск (рядом с DLL или развёртывание ресурса)
            std::string providerDirUtf8;
            if (!ResolveProviderDir(providerDirUtf8)) {
                NEUTRAL_REPORT_ERROR("UAPKIConnectHelper", "Не удалось определить каталог провайдера для автоинъекции конфигурации INIT");
                return false;
            }
            cmProviders["dir"] = providerDirUtf8;
            NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Поле cmProviders.dir отсутствовало/пустое — подставлен каталог провайдера");
        } else {
            NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Поле cmProviders.dir задано вызывающим — используется как есть, развёртывание не выполняется");
        }

        // Дописываем арх-суффикс к именам провайдеров, у которых его ещё нет
        if (cmProviders.contains("allowedProviders") && cmProviders["allowedProviders"].is_array()) {
            for (auto& prov : cmProviders["allowedProviders"]) {
                if (prov.is_object() && prov.contains("lib") && prov["lib"].is_string()) {
                    std::string lib = prov["lib"].get<std::string>();
                    bool hasSuffix = (lib.size() >= 4) &&
                        (lib.compare(lib.size() - 4, 4, "_x86") == 0 ||
                         lib.compare(lib.size() - 4, 4, "_x64") == 0);
                    if (!hasSuffix) {
                        prov["lib"] = lib + archSuffix;
                        NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "К имени провайдера добавлен арх-суффикс " + archSuffix);
                    }
                }
            }
        }
    }

    return true;
}

// Проверка результата INIT: ноль реально загруженных провайдеров при непустом
// cmProviders.allowedProviders — ошибка для 1С (502), недобор — лишь WARN.
bool UAPKIConnectHelper::ProvidersLoadedOrFail(const nlohmann::json& injectedParams, std::string& responseJson) {
    // Про отказ сообщает AddinUAPKIConnect::CallUapki, поэтому предупреждения здесь - лишь об успешном INIT.
    const bool succeeded = IsOperationSuccess(responseJson);
    size_t expected = 0;
    std::string dirInfo;
    std::string libInfo;
    try {
        if (injectedParams.is_object() && injectedParams.contains("cmProviders") && injectedParams["cmProviders"].is_object()) {
            const nlohmann::json& cm = injectedParams["cmProviders"];
            if (cm.contains("dir") && cm["dir"].is_string()) {
                dirInfo = cm["dir"].get<std::string>();
            }
            if (cm.contains("allowedProviders") && cm["allowedProviders"].is_array()) {
                expected = cm["allowedProviders"].size();
                for (const auto& prov : cm["allowedProviders"]) {
                    if (prov.is_object() && prov.contains("lib") && prov["lib"].is_string()) {
                        if (!libInfo.empty()) {
                            libInfo += ", ";
                        }
                        libInfo += prov["lib"].get<std::string>();
                    }
                }
            }
        }

        // Провайдерів не просили — перевіряти нічого
        if (expected == 0) {
            return true;
        }

        nlohmann::json resp = nlohmann::json::parse(responseJson);
        long long loaded = -1;
        if (resp.contains("result") && resp["result"].is_object() &&
            resp["result"].contains("countCmProviders") && resp["result"]["countCmProviders"].is_number_integer()) {
            loaded = resp["result"]["countCmProviders"].get<long long>();
        }

        if (loaded < 0) {
            if (succeeded) NEUTRAL_REPORT_WARN("UAPKIConnectHelper", "Ответ INIT не содержит result.countCmProviders — невозможно подтвердить загрузку провайдеров; ожидалось: " + std::to_string(expected));
            return true;
        }

        if (loaded == 0) {
            // ЕДИНСТВЕННЫЙ случай, когда мы меняем ответ библиотеки: INIT доложил
            // успех, но крипто-стек непригоден — OPEN/SIGN дадут 4102/4121. Именно
            // эта ложь стоила месяца. Ответ библиотеки сохраняем целиком.
            const std::string message = "NO_CM_PROVIDERS_LOADED: requested "
                + std::to_string(expected) + ", loaded 0; dir: " + dirInfo + ", lib: " + libInfo;
            nlohmann::json envelope;
            envelope["errorCode"]     = 502;
            envelope["error"]         = message;
            envelope["method"]        = "INIT";
            envelope["uapkiResponse"] = resp;
            responseJson = envelope.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            return false;
        }

        if (succeeded && static_cast<size_t>(loaded) < expected) {
            NEUTRAL_REPORT_WARN("UAPKIConnectHelper", "UAPKI загрузил меньше провайдеров, чем ожидалось: " + std::to_string(loaded) + " из " + std::to_string(expected));
        }
        return true;
    }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Не удалось проверить число загруженных провайдеров в ответе INIT: " + ServiceTools::Foreign(e.what()));
        return true;
    }
    catch (...) {
        NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Неизвестная ошибка при проверке числа загруженных провайдеров в ответе INIT");
        return true;
    }
}

// Код UAPKI RET_UAPKI_ALREADY_INITIALIZED (0x100A) у десятковому вигляді —
// саме так він приходить у полі errorCode JSON-відповіді.
static const long long UAPKI_ALREADY_INITIALIZED = 4106;

bool UAPKIConnectHelper::HandleAlreadyInitialized(const nlohmann::json& params, std::string& responseJson) {
    try {
        nlohmann::json resp = nlohmann::json::parse(responseJson);
        if (!resp.contains("errorCode") || !resp["errorCode"].is_number_integer()) {
            return false;
        }
        if (resp["errorCode"].get<long long>() != UAPKI_ALREADY_INITIALIZED) {
            return false;
        }

        // МІРЯЄМО живий стан, а не згадуємо минулий: PROVIDERS віддає
        // CmProviders::count() незалежно від прапорця ініціалізації.
        nlohmann::json probeReq;
        probeReq["method"] = "PROVIDERS";
        const std::string probeStr = probeReq.dump();
        char* probeRaw = ::process(probeStr.c_str());
        if (!probeRaw) {
            NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Проба PROVIDERS не вернула ответ — INIT остаётся с кодом 4106");
            return false;
        }
        const std::string probeResp(probeRaw);
        ::json_free(probeRaw);

        long long count = -1;
        nlohmann::json pj = nlohmann::json::parse(probeResp);
        if (pj.contains("result") && pj["result"].is_object()
            && pj["result"].contains("providers") && pj["result"]["providers"].is_array()) {
            count = static_cast<long long>(pj["result"]["providers"].size());
        }

        if (count < 1) {
            NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Библиотека уже инициализирована, но провайдеров нет: " + std::to_string(count) + " — INIT остаётся ошибкой");
            return false;
        }

        bool same = false;
        nlohmann::json mismatch = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(g_initMutex);
            if (g_hasInitParams) {
                const nlohmann::json now  = NormalizeInitParams(params);
                const nlohmann::json then = NormalizeInitParams(g_initParams);
                same = (now == then);
                if (!same && now.is_object() && then.is_object()) {
                    std::set<std::string> keys;
                    for (auto it = now.begin(); it != now.end(); ++it)   keys.insert(it.key());
                    for (auto it = then.begin(); it != then.end(); ++it) keys.insert(it.key());
                    for (const auto& k : keys) {
                        const bool inNow = now.contains(k), inThen = then.contains(k);
                        if (inNow != inThen || (inNow && now[k] != then[k])) mismatch.push_back(k);
                    }
                }
            }
        }

        if (!same) {
            nlohmann::json err;
            err["errorCode"] = UAPKI_ALREADY_INITIALIZED;
            err["error"]     = "ALREADY_INITIALIZED: библиотека уже инициализирована с другой конфигурацией; сменить её можно только через DEINIT и INIT с skipSelfTest";
            err["method"]    = "INIT";
            err["result"]["alreadyInitialized"] = true;
            err["result"]["configMismatch"]     = mismatch;
            err["result"]["countCmProviders"]   = count;
            responseJson = err.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            return false;
        }

        NEUTRAL_REPORT_INFO("UAPKIConnectHelper", "Повторный INIT: библиотека уже инициализирована, провайдеров живых: " + std::to_string(count));

        nlohmann::json ok;
        ok["errorCode"] = 0;
        ok["method"]    = "INIT";
        ok["result"]["countCmProviders"]  = count;
        ok["result"]["alreadyInitialized"] = true;
        responseJson = ok.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        return true;
    }
    catch (const std::exception& e) {
        NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Не удалось обработать повторный INIT: " + ServiceTools::Foreign(e.what()));
        return false;
    }
    catch (...) {
        NEUTRAL_REPORT_DEBUG("UAPKIConnectHelper", "Неизвестная ошибка при обработке повторного INIT");
        return false;
    }
}

// Проверка успешности выполнения операции на основе JSON-ответа UAPKI.
// Согласно протоколу (extern/uapki/doc/UAPKI-PM-2.0.16.md) успех определяется полем errorCode (0 = успех).
bool UAPKIConnectHelper::IsOperationSuccess(const std::string& jsonResponse) {
    const nlohmann::json response = nlohmann::json::parse(jsonResponse, nullptr, false);
    const auto code = response.is_object() ? response.find("errorCode") : response.end();
    return code != response.end() && code->is_number_integer() && code->get<long long>() == 0;
}

// Запрос и ответ пишет журнал вызовов (call и ret, правила - UapkiHidingRules): здесь о них не сообщаем.
// Отказ - любой false - одним сообщением называет AddinUAPKIConnect::CallUapki.
bool UAPKIConnectHelper::ExecuteUapkiCommand(const std::string& method, const std::string& paramsString, std::string& responseJson) {
#ifdef WITH_UAPKI
    try {
        // Формируем JSON-запрос с использованием nlohmann/json
        nlohmann::json requestJson;
        requestJson["method"] = method;

        // Разбор параметров: поддерживаем как "сырой" JSON-объект, так и плоский формат "ключ=значение"
        nlohmann::json paramsJson;

        // Определяем первый непробельный символ (обрезаем ведущие пробелы/табы/CR/LF)
        size_t firstNonWs = paramsString.find_first_not_of(" \t\r\n");
        bool looksLikeJson = (firstNonWs != std::string::npos && paramsString[firstNonWs] == '{');

        if (looksLikeJson) {
            // Строка уже является готовым объектом parameters — вложенный cmProviders и т.п.
            try {
                paramsJson = nlohmann::json::parse(paramsString);
            }
            catch (const std::exception&) {
                responseJson = R"({"errorCode":400,"error":"Invalid JSON parameters"})";
                return false;
            }
        }
        else {
            // Плоский формат "ключ=значение": разбирает та же функция, что и журнал
            std::vector<std::pair<std::string, std::string>> pairs;
            if (!Hiding::ParsePairs(paramsString, pairs)) {
                responseJson = R"({"errorCode":400,"error":"Invalid parameters format"})";
                return false;
            }
            paramsJson = nlohmann::json::object();
            for (auto& [key, value] : pairs) paramsJson[key] = std::move(value);
        }

        // Автоинъекция конфигурации провайдеров НКИ для метода INIT (регистронезависимо)
        std::string methodUpper = method;
        std::transform(methodUpper.begin(), methodUpper.end(), methodUpper.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (methodUpper == "INIT") {
            if (!InjectProviderConfig(paramsJson)) {
                responseJson = R"({"errorCode":500,"error":"Failed to inject provider configuration"})";
                return false;
            }
        }

        // Добавляем разобранные параметры в запрос
        requestJson["parameters"] = paramsJson;

        // Преобразуем JSON в строку
        std::string requestStr = requestJson.dump();

        // Выполнение запроса через UAPKI API с использованием функций из библиотеки
        char* response = ::process(requestStr.c_str());

        // Если получили ответ, обрабатываем его
        if (response) {
            // Копируем результат
            responseJson = std::string(response);

            // Освобождаем память, выделенную функцией process (до любого анализа копии).
            // Порядок гарантирует отсутствие утечек на всех ветках ниже.
            ::json_free(response);
            response = nullptr;

            // Проверяем успешность операции по полю errorCode
            bool isSuccess = IsOperationSuccess(responseJson);

            // Для INIT: спершу робимо INIT ідемпотентним (4106 -> вимір PROVIDERS),
            // і лише потім застосовуємо політику нуля провайдерів. Порядок важливий:
            // після заміни відповіді вона вже несе реальний countCmProviders.
            if (methodUpper == "INIT") {
                // Справжня ініціалізація (бібліотека сама відповіла 0) — запам'ятати
                // параметри, з якими підняли бібліотеку в цьому модулі (ADR-0010).
                if (isSuccess) {
                    std::lock_guard<std::mutex> lock(g_initMutex);
                    g_initParams    = paramsJson;
                    g_hasInitParams = true;
                }
                if (HandleAlreadyInitialized(paramsJson, responseJson)) {
                    isSuccess = true;
                }
                if (!ProvidersLoadedOrFail(paramsJson, responseJson)) {
                    isSuccess = false;
                }
            }
            else if (methodUpper == "DEINIT" && isSuccess) {
                std::lock_guard<std::mutex> lock(g_initMutex);
                g_hasInitParams = false;
                g_initParams    = nlohmann::json();
            }

            return isSuccess;
        }
        else {
            // Если ответ пустой, формируем JSON с ошибкой в формате протокола
            responseJson = R"({"errorCode":503,"error":"No response from UAPKI library"})";

            return false;
        }
    }
    catch (const std::exception& e) {
        // В случае исключения формируем JSON-ответ с сообщением об ошибке.
        // Через nlohmann::json + dump(), а не конкатенацией строк: текст исключения
        // может содержать '"' и '\' (пути, цитаты nlohmann при ошибках разбора), и
        // конкатенация без экранирования ломает синтаксис JSON на стороне 1С.
        // error_handler=replace: e.what() нативной библиотеки UAPKI может прийти в ANSI
        // (кириллический путь к контейнеру), т.е. быть невалидным UTF-8 — без этого сам
        // dump() кинул бы type_error(316) прямо из catch. Тот же приём — EcrJsonCodec.cpp:10-12.
        responseJson = nlohmann::json{ {"errorCode", 500}, {"error", ServiceTools::SplitForeign(ServiceTools::Foreign(e.what())).clean} }
            .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

        return false;
    }
    catch (...) {
        // В случае неизвестного исключения формируем JSON с ошибкой
        responseJson = R"({"errorCode":500,"error":"Unknown error"})";

        return false;
    }
#else
    // Версия метода для сборки без UAPKI
    (void)method;
    (void)paramsString;
    responseJson = R"({"errorCode":503,"error":"UAPKI functionality is not available in this build"})";
    return false;
#endif
}
