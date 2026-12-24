##
## @file components.cmake
## @brief Определение компонентов проекта
##

##
## @section global_files Визначення файлів проекту
## @brief Тут визначаються всі необхідні файли проекту, розділені за типами
##

## @var HEADER_FILES
## @brief Заголовочні файли проекту
## @details Тут потрібно додавати .h файли проекту.
## При додаванні нового компоненту, додайте його заголовочний файл сюди.
set(HEADER_FILES
    include/AddInDefBase.h
    include/com.h
    include/ComponentBase.h
    include/IMemoryManager.h
    include/types.h
    src/core/pch.h
    src/core/AddInNative.h
    src/TestComponent.h
    src/helpers/ServiceTools.h
    src/transport/Transport.h
    src/transport/Transport_COM.h
    src/transport/Transport_TCP.h
    src/transport/Transport_SpoolerRaw.h
    # src/helpers/BPOS1Parser.h
    src/helpers/UAPKIConnect/UAPKIConnectHelper.h
    src/helpers/UAPKIConnect/UapkiHidingRules.h
    # src/components/AddinECRCommX.h
    # src/components/AddinPOSAPI.h
    src/components/AddinUAPKIConnect.h
    src/components/AddinECRPrivatJSON.h
    src/components/AddinLabelPrinter.h
    src/platform/MoneyFormat.h
    src/platform/JsonDepth.h
    src/platform/JournalFile.h
    src/platform/Journal.h
    src/platform/HidingRules.h
    src/components/BpoFacadeBase.h
    src/components/FacadeHidingRules.h
    src/drivers/IAcquiringDriver.h
    src/drivers/ecr_privatjson/EcrPrivatJsonAcquiring.h
    src/drivers/ecr_ssijson/EcrSsiJsonAcquiring.h
    src/components/AcquiringFacadeBase.h
    src/components/AcquiringBpo3004.h
    src/components/AcquiringBpo4000.h
    src/components/EcrPrivatBpo3004.h
    src/components/EcrPrivatBpo4000.h
    src/components/EcrSsiBpo3004.h
    src/components/EcrSsiBpo4000.h
    src/components/SimplyPRRODriverInfo.h
)

## @var SOURCE_FILES
## @brief Файли з реалізацією компонентів (.cpp)
## @details При додаванні нового компоненту, додайте файл реалізації компоненту сюди.
set(SOURCE_FILES
    src/core/AddInNative.cpp
    src/TestComponent.cpp
    src/TestComponent_COM.cpp
    src/helpers/ServiceTools_Conversion.cpp
    src/helpers/ServiceTools_Errors.cpp
    src/helpers/ServiceTools_Log.cpp
    src/platform/JournalFile.cpp
    src/platform/Journal.cpp
    src/platform/HidingRules.cpp
    src/transport/Transport_COM.cpp
    src/transport/Transport_TCP.cpp
    src/transport/Transport_SpoolerRaw.cpp
    # src/helpers/BPOS1Parser.cpp
    src/helpers/UAPKIConnect/UAPKIConnectHelper.cpp
    src/helpers/UAPKIConnect/UapkiHidingRules.cpp
    # src/components/AddinECRCommX.cpp
    # src/components/AddinPOSAPI.cpp
    src/components/AddinUAPKIConnect.cpp
    src/components/AddinECRPrivatJSON.cpp
    src/components/AddinLabelPrinter.cpp
    src/components/BpoFacadeBase.cpp
    src/components/FacadeHidingRules.cpp
    src/drivers/ecr_privatjson/EcrPrivatJsonAcquiring.cpp
    src/drivers/ecr_ssijson/EcrSsiJsonAcquiring.cpp
    src/components/AcquiringFacadeBase.cpp
    src/components/AcquiringBpo3004.cpp
    src/components/AcquiringBpo4000.cpp
    src/components/EcrPrivatBpo3004.cpp
    src/components/EcrPrivatBpo4000.cpp
    src/components/EcrSsiBpo3004.cpp
    src/components/EcrSsiBpo4000.cpp
    src/components/SimplyPRRODriverInfo.cpp
)

## @var RESOURCE_FILES
## @brief Ресурсні файли проекту (.def, .rc)
## @details Зазвичай ці файли не потрібно змінювати при додаванні нового компоненту.
set(RESOURCE_FILES
    src/core/AddInNative.def
    src/core/AddInNative.rc
)

##
## @section object_libraries Створення об'єктних бібліотек
## @brief Тут визначаються об'єктні бібліотеки для компонентів
##

## @var base_component
## @brief Базовий компонент, який містить базову функціональність AddInNative
## @note Цей компонент є основою для всіх інших компонентів
add_library(base_component OBJECT
    src/core/pch.h
    src/core/AddInNative.h
    src/core/AddInNative.cpp
)

## @var test_component
## @brief Тестовий компонент, який залежить від базового компоненту
## @details Це приклад компоненту, який наслідує функціональність базового
add_library(test_component OBJECT
    src/TestComponent.h
    src/TestComponent.cpp
    src/TestComponent_COM.cpp
)

## @var helpers_component
## @brief Компонент с вспомогательными классами
## @details Содержит классы помощники для логирования и работы с COM-портами
add_library(helpers_component OBJECT
#     src/helpers/BPOS1Parser.h
#     src/helpers/BPOS1Parser.cpp
    src/helpers/ServiceTools.h
    src/helpers/ServiceTools_Conversion.cpp
    src/helpers/ServiceTools_Errors.cpp
    src/helpers/ServiceTools_Log.cpp
    # Журнал - тут, а не в platform_component: цю ціль уже мають DLL і всі тести, що логують.
    src/platform/JournalFile.h
    src/platform/JournalFile.cpp
    src/platform/Journal.h
    src/platform/Journal.cpp
    # Приховування даних журналу; XML розбирає pugixml, його ж бере драйвер принтера.
    src/platform/HidingRules.h
    src/platform/HidingRules.cpp
    ${CMAKE_SOURCE_DIR}/extern/pugixml/src/pugixml.cpp
)
target_include_directories(helpers_component PRIVATE ${CMAKE_SOURCE_DIR}/extern/pugixml/src)
# pugixml - чужий код: наш pch.h йому не підставляємо.
set_source_files_properties(${CMAKE_SOURCE_DIR}/extern/pugixml/src/pugixml.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

# add_library(ecrcommx_component OBJECT
#     src/components/AddinECRCommX.h
#     src/components/AddinECRCommX.cpp
# )

# add_library(posapi_component OBJECT
#     src/components/AddinPOSAPI.h
#     src/components/AddinPOSAPI.cpp
# )

## Добавляем интерфейсы
## Изменяем OBJECT на INTERFACE, так как это только заголовочная библиотека
add_library(interfaces_component INTERFACE)
target_include_directories(interfaces_component INTERFACE include)

## @var transport_component
## @brief Компонент для транспортного контура
add_library(transport_component OBJECT
    src/transport/Transport.h
    src/transport/Transport_COM.h
    src/transport/Transport_COM.cpp
    src/transport/Transport_TCP.h
    src/transport/Transport_TCP.cpp
    src/transport/Transport_SpoolerRaw.h
    src/transport/Transport_SpoolerRaw.cpp
)

## @var wire_component
## @brief Device-facing ядро драйверів (framer/classifier/session).
## @note Фундамент device-core для драйверів (docs/architecture/device-core.md); входить у фінальну DLL.
add_library(wire_component OBJECT
    src/transport/RequestTypes.h
    src/transport/IFramer.h
    src/transport/NullTerminatedFramer.h
    src/transport/NullTerminatedFramer.cpp
    src/transport/IFrameClassifier.h
    src/transport/DeviceSession.h
    src/transport/DeviceSession.cpp
)
set_target_properties(wire_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(wire_component PRIVATE
    include
    ${CMAKE_SOURCE_DIR}
    src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(wire_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(wire_component base_component)

## @var platform_component
## @brief Платформа-каркас драйверів обладнання (ResultEnvelope — єдиний JSON-конверт результату операції).
## @note Основа для драйверів; входить у фінальну DLL.
add_library(platform_component OBJECT
    src/platform/ResultEnvelope.h
    src/platform/ResultEnvelope.cpp
    src/platform/JobEngine.h
    src/platform/JobEngine.cpp
    src/platform/MoneyFormat.h
    src/platform/JsonDepth.h
)
set_target_properties(platform_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(platform_component PRIVATE
    include
    ${CMAKE_SOURCE_DIR}
    src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(platform_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(platform_component base_component nlohmann_json)

## @var driver_ecr_privatjson_component
## @brief Пілотний драйвер ECRPrivatJSON: кодек JSON, класифікатор кадрів, життєвий цикл.
## @note Уся Privat-специфіка (кодек+класифікатор); входить у фінальну DLL.
add_library(driver_ecr_privatjson_component OBJECT
    src/drivers/ecr_privatjson/EcrJsonCodec.h
    src/drivers/ecr_privatjson/EcrJsonCodec.cpp
    src/drivers/ecr_privatjson/EcrPrivatJsonClassifier.h
    src/drivers/ecr_privatjson/EcrPrivatJsonClassifier.cpp
    src/drivers/ecr_privatjson/EcrPrivatJsonDriver.h
    src/drivers/ecr_privatjson/EcrPrivatJsonDriver.cpp
    src/drivers/ecr_privatjson/EcrPrivatJsonAcquiring.h
    src/drivers/ecr_privatjson/EcrPrivatJsonAcquiring.cpp
)
set_target_properties(driver_ecr_privatjson_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(driver_ecr_privatjson_component PRIVATE
    include
    ${CMAKE_SOURCE_DIR}
    src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(driver_ecr_privatjson_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(driver_ecr_privatjson_component base_component nlohmann_json wire_component transport_component helpers_component)

## @var acquiring_operation_component
## @brief Життєвий цикл фінансової операції (AcquiringOperation), спільний для драйверів еквайрингу.
## @note Протоколу й транспорту не знає; входить у фінальну DLL.
add_library(acquiring_operation_component OBJECT
    src/drivers/AcquiringFields.h
    src/drivers/AcquiringFields.cpp
    src/drivers/AcquiringJudgement.h
    src/drivers/AcquiringJudgement.cpp
    src/drivers/AcquiringOperation.h
    src/drivers/AcquiringOperation.cpp
    src/drivers/AcquiringReference.h
    src/drivers/AcquiringReference.cpp
)
set_target_properties(acquiring_operation_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(acquiring_operation_component PRIVATE
    include
    ${CMAKE_SOURCE_DIR}
    src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(acquiring_operation_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(acquiring_operation_component base_component nlohmann_json platform_component helpers_component)

## @var driver_ecr_ssijson_component
## @brief Драйвер SSI ECR JSON: кадрувальник, кодек, класифікатор, суми, чек, вердикт, зв'язок, хід операції.
## @note Уся SSI-специфіка; входить у фінальну DLL. Адаптер IAcquiringDriver - у ecr_ssi_bpo_facade_component.
add_library(driver_ecr_ssijson_component OBJECT
    src/drivers/ecr_ssijson/SsiFramer.h
    src/drivers/ecr_ssijson/SsiFramer.cpp
    src/drivers/ecr_ssijson/SsiCodec.h
    src/drivers/ecr_ssijson/SsiCodec.cpp
    src/drivers/ecr_ssijson/SsiClassifier.h
    src/drivers/ecr_ssijson/SsiClassifier.cpp
    src/drivers/ecr_ssijson/SsiMoney.h
    src/drivers/ecr_ssijson/SsiReceipt.h
    src/drivers/ecr_ssijson/SsiReceipt.cpp
    src/drivers/ecr_ssijson/SsiOutcome.h
    src/drivers/ecr_ssijson/SsiOutcome.cpp
    src/drivers/ecr_ssijson/SsiLink.h
    src/drivers/ecr_ssijson/SsiLink.cpp
    src/drivers/ecr_ssijson/EcrSsiJsonDriver.h
    src/drivers/ecr_ssijson/EcrSsiJsonDriver.cpp
)
set_target_properties(driver_ecr_ssijson_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(driver_ecr_ssijson_component PRIVATE
    include
    ${CMAKE_SOURCE_DIR}
    src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(driver_ecr_ssijson_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(driver_ecr_ssijson_component base_component nlohmann_json wire_component transport_component helpers_component)

## @var driver_label_printer_component
## @brief Драйвер принтера етикеток (ZPL): модель/одиниці, генератор ZPL (LabelZplGenerator),
##        растр GDI+ (LabelRaster), ^GF-енкодер (GfEncoder), штрихкоди (BarcodeZpl),
##        XML-адаптер (LabelXml) і оркестратор (LabelPrinterDriver).
## @note Входить у фінальну DLL разом із label_facade_component (див. add_library(${TARGET} ...)).
add_library(driver_label_printer_component OBJECT
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelModel.h
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelUnits.h
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/GfEncoder.cpp
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/GfEncoder.h
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/BarcodeZpl.cpp
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/BarcodeZpl.h
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelRaster.cpp
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelRaster.h
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelZplGenerator.cpp
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelZplGenerator.h
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelPrinterDriver.cpp
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelPrinterDriver.h
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelXml.cpp
    ${CMAKE_SOURCE_DIR}/src/drivers/label_printer/LabelXml.h
)
set_target_properties(driver_label_printer_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(driver_label_printer_component PRIVATE
    include ${CMAKE_SOURCE_DIR} src ${NLOHMANN_JSON_INCLUDE_DIR}
    ${CMAKE_SOURCE_DIR}/extern/pugixml/src)
target_compile_definitions(driver_label_printer_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(driver_label_printer_component base_component nlohmann_json)

## @var ecr_facade_component
## @brief 1С-фасад AddinECRPrivatJSON: реєстрація методів компоненти, делегування драйверу.
## @note Компонента-фасад над пілотним драйвером; входить у фінальну DLL.
add_library(ecr_facade_component OBJECT
    src/components/AddinECRPrivatJSON.h
    src/components/AddinECRPrivatJSON.cpp
)
set_target_properties(ecr_facade_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(ecr_facade_component PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(ecr_facade_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(ecr_facade_component base_component nlohmann_json helpers_component driver_ecr_privatjson_component platform_component)

## @var label_facade_component
## @brief 1С-фасад AddinLabelPrinter: БПО-методи (системні+функціональні), XML I/O, GetLastError.
## @note Компонента-фасад над драйвером принтера етикеток; входить у фінальну DLL.
add_library(label_facade_component OBJECT
    src/components/AddinLabelPrinter.h
    src/components/AddinLabelPrinter.cpp
)
set_target_properties(label_facade_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(label_facade_component PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${NLOHMANN_JSON_INCLUDE_DIR}
    ${CMAKE_SOURCE_DIR}/extern/pugixml/src
)
target_compile_definitions(label_facade_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(label_facade_component base_component nlohmann_json helpers_component driver_label_printer_component platform_component bpo_facade_component)

## @var bpo_facade_component
## @brief Спільна КОНТРАКТНА половина БПО-фасадів (BpoFacadeBase) — системні методи,
##        мапа параметрів, єдина числова таксономія помилок. Типу обладнання не знає.
## @note Окремою ціллю СВІДОМО: label_printer_selftest лінкує саме її $<TARGET_OBJECTS>
##       і не має тягнути еквайринговий код (інакше знадобились би driver_ecr_privatjson_
##       component + wire_component).
add_library(bpo_facade_component OBJECT
    src/components/BpoFacadeBase.h
    src/components/BpoFacadeBase.cpp
)
set_target_properties(bpo_facade_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(bpo_facade_component PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(bpo_facade_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(bpo_facade_component base_component nlohmann_json helpers_component
    platform_component)

## @var acquiring_facade_component
## @brief Семантика еквайрингу поверх IAcquiringDriver (AcquiringFacadeBase) + ревізійні
##        шари (AcquiringBpo3004/4000 — рівно розкладка параметрів платіжних методів).
##        ПРОТОКОЛУ НЕ ЗНАЄ — новий протокол реалізує IAcquiringDriver і додає два
##        тонкі класи (конкретний фасад), не чіпаючи цю ціль.
add_library(acquiring_facade_component OBJECT
    src/drivers/IAcquiringDriver.h
    src/components/AcquiringMemory.h
    src/components/AcquiringMemory.cpp
    src/components/AcquiringFacadeBase.h
    src/components/AcquiringFacadeBase.cpp
    src/components/AcquiringBpo3004.h
    src/components/AcquiringBpo3004.cpp
    src/components/AcquiringBpo4000.h
    src/components/AcquiringBpo4000.cpp
)
set_target_properties(acquiring_facade_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_include_directories(acquiring_facade_component PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src
    ${NLOHMANN_JSON_INCLUDE_DIR})
target_compile_definitions(acquiring_facade_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(acquiring_facade_component base_component nlohmann_json
    helpers_component platform_component bpo_facade_component)

## @var ecr_bpo_facade_component
## @brief Конкретні БПО-фасади еквайрингу ПриватБанк (контракт «Подключаемое оборудование»).
## @details Розкладку параметрів платіжних методів і число ревізії дає ревізійний шар
##          (AcquiringBpo3004/4000, ціль acquiring_facade_component); тут — рівно вибір
##          протоколу (MakeDriver() -> EcrPrivatJsonAcquiring) і реєстрація компоненти
##          в 1С (REGISTER_COMPONENT). Новий протокол додає такий самий тонкий клас,
##          не чіпаючи цю ціль і ревізійний шар.
##          Контракт — docs/architecture/bpo-contract.md.
add_library(ecr_bpo_facade_component OBJECT
    src/components/EcrPrivatBpo3004.h
    src/components/EcrPrivatBpo4000.h
    src/components/EcrPrivatBpo3004.cpp
    src/components/EcrPrivatBpo4000.cpp
)
set_target_properties(ecr_bpo_facade_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(ecr_bpo_facade_component PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(ecr_bpo_facade_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(ecr_bpo_facade_component base_component nlohmann_json helpers_component
    driver_ecr_privatjson_component platform_component bpo_facade_component acquiring_facade_component)

## @var ecr_ssi_bpo_facade_component
## @brief БПО-фасади еквайрингу за протоколом SSI ECR JSON (ECRSSIBPO3004/4000) і адаптер
##        EcrSsiJsonAcquiring (IAcquiringDriver над EcrSsiJsonDriver).
## @details Окремою ціллю від адаптера в driver_ecr_ssijson_component: той лінкує ecr_ssijson_selftest
##          без фасадної половини.
add_library(ecr_ssi_bpo_facade_component OBJECT
    src/drivers/ecr_ssijson/EcrSsiJsonAcquiring.h
    src/drivers/ecr_ssijson/EcrSsiJsonAcquiring.cpp
    src/components/EcrSsiBpo3004.h
    src/components/EcrSsiBpo4000.h
    src/components/EcrSsiBpo3004.cpp
    src/components/EcrSsiBpo4000.cpp
)
set_target_properties(ecr_ssi_bpo_facade_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(ecr_ssi_bpo_facade_component PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
    ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_compile_definitions(ecr_ssi_bpo_facade_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(ecr_ssi_bpo_facade_component base_component nlohmann_json helpers_component
    driver_ecr_ssijson_component acquiring_operation_component platform_component bpo_facade_component
    acquiring_facade_component)

## @var prro_driver_info_component
## @brief Опис драйвера ПРРО simplyConnect для карток драйвера 1С (SimplyPRRODriverInfo, issue #38).
##        Обладнання й БПО-фасаду немає — лише паспорт драйвера, тож від bpo_facade_component не залежить.
add_library(prro_driver_info_component OBJECT
    src/components/SimplyPRRODriverInfo.h
    src/components/SimplyPRRODriverInfo.cpp
)
set_target_properties(prro_driver_info_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_include_directories(prro_driver_info_component PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src
    ${NLOHMANN_JSON_INCLUDE_DIR})
target_compile_definitions(prro_driver_info_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(prro_driver_info_component base_component nlohmann_json helpers_component)

## @var hiding_tables_component
## @brief Таблиці правил журналу (HidingRules) - дані без класу, бібліотеки й мережі.
## @note Окремою ціллю, бо hiding_selftest проходить ними приклади й тоді, коли самого класу в збірці немає
##       (ЕЦП без BUILD_WITH_UAPKI).
add_library(hiding_tables_component OBJECT
    src/helpers/UAPKIConnect/UapkiHidingRules.h
    src/helpers/UAPKIConnect/UapkiHidingRules.cpp
    src/components/FacadeHidingRules.h
    src/components/FacadeHidingRules.cpp
)
set_target_properties(hiding_tables_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(hiding_tables_component PRIVATE include ${CMAKE_SOURCE_DIR} src ${NLOHMANN_JSON_INCLUDE_DIR})
target_compile_definitions(hiding_tables_component PRIVATE _WINDOWS UNICODE _UNICODE)
add_dependencies(hiding_tables_component base_component nlohmann_json)

## @var uapki_helper_component
## @brief Вспомогательный компонент для работы с библиотекой UAPKI
if(BUILD_WITH_UAPKI)
    ## Компонент для роботи з UAPKIConnect
    add_library(uapki_connect_helper_component OBJECT
        src/helpers/UAPKIConnect/UAPKIConnectHelper.h
        src/helpers/UAPKIConnect/UAPKIConnectHelper.cpp
    )
    target_include_directories(uapki_connect_helper_component PRIVATE 
        include
        ${CMAKE_SOURCE_DIR}
        src
        extern/uapki/library/uapki/include
        extern/uapki/library/uapkic/include
        extern/uapki/library/uapkif/include
        ${NLOHMANN_JSON_INCLUDE_DIR}
    )
    target_compile_definitions(uapki_connect_helper_component PRIVATE WITH_UAPKI)
    set_target_properties(uapki_connect_helper_component PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
    )

    ## Компонент для роботи з UAPKI з 1С
    add_library(uapki_connect_component OBJECT
        src/components/AddinUAPKIConnect.h
        src/components/AddinUAPKIConnect.cpp
    )
    target_include_directories(uapki_connect_component PRIVATE 
        include
        ${CMAKE_SOURCE_DIR}
        src
        extern/uapki/library/uapki/include
        extern/uapki/library/uapkic/include
        extern/uapki/library/uapkif/include
        ${NLOHMANN_JSON_INCLUDE_DIR}
    )
    target_compile_definitions(uapki_connect_component PRIVATE WITH_UAPKI)
    set_target_properties(uapki_connect_component PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
    )
    
    # Устанавливаем зависимости для UAPKIConnect компонентов
    add_dependencies(uapki_connect_helper_component base_component)
    add_dependencies(uapki_connect_helper_component helpers_component)
    add_dependencies(uapki_connect_helper_component nlohmann_json)
    add_dependencies(uapki_connect_component base_component)
    add_dependencies(uapki_connect_component helpers_component)
    add_dependencies(uapki_connect_component uapki_connect_helper_component)
    target_link_libraries(uapki_connect_helper_component PRIVATE interfaces_component nlohmann_json)
    target_link_libraries(uapki_connect_component PRIVATE interfaces_component)
endif()

# Встановлюємо явну залежність
add_dependencies(test_component base_component)
add_dependencies(helpers_component base_component)
add_dependencies(transport_component base_component)
# add_dependencies(ecrcommx_component base_component)
# add_dependencies(ecrcommx_component helpers_component)
# add_dependencies(posapi_component base_component)
# add_dependencies(posapi_component helpers_component)

# Настраиваем свойства для транспортного компонента
set_target_properties(transport_component PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

# Добавляем пути включения для транспортного компонента
# ${CMAKE_SOURCE_DIR} тут не потрібен: транспорти підключають заголовки відносними шляхами.
target_include_directories(transport_component PRIVATE
    include
    src
)

# Подключаем зависимости к транспортному компоненту
target_link_libraries(transport_component PRIVATE interfaces_component)

## @brief Збірка DLL в правильному порядку
add_library(${TARGET} SHARED
    ${RESOURCE_FILES}
    $<TARGET_OBJECTS:base_component>
    $<TARGET_OBJECTS:test_component>
    $<TARGET_OBJECTS:helpers_component>
    $<TARGET_OBJECTS:transport_component>
    $<TARGET_OBJECTS:wire_component>
    $<TARGET_OBJECTS:platform_component>
    $<TARGET_OBJECTS:driver_ecr_privatjson_component>
    $<TARGET_OBJECTS:ecr_facade_component>
    $<TARGET_OBJECTS:driver_label_printer_component>
    $<TARGET_OBJECTS:label_facade_component>
    $<TARGET_OBJECTS:bpo_facade_component>
    $<TARGET_OBJECTS:acquiring_facade_component>
    $<TARGET_OBJECTS:ecr_bpo_facade_component>
    $<TARGET_OBJECTS:acquiring_operation_component>
    $<TARGET_OBJECTS:driver_ecr_ssijson_component>
    $<TARGET_OBJECTS:ecr_ssi_bpo_facade_component>
    $<TARGET_OBJECTS:prro_driver_info_component>
    $<TARGET_OBJECTS:hiding_tables_component>
    # $<TARGET_OBJECTS:ecrcommx_component>
    # $<TARGET_OBJECTS:posapi_component>

    # Включаем компоненты UAPKI только если включена опция
    $<$<BOOL:${BUILD_WITH_UAPKI}>:$<TARGET_OBJECTS:uapki_connect_helper_component>>
    $<$<BOOL:${BUILD_WITH_UAPKI}>:$<TARGET_OBJECTS:uapki_connect_component>>
)

# Додаємо шляхи включення та визначення компілятора для фінальної DLL
target_include_directories(${TARGET} PRIVATE include ${NLOHMANN_JSON_INCLUDE_DIR})
target_compile_definitions(${TARGET} PRIVATE UNICODE _UNICODE)
target_link_libraries(${TARGET} PRIVATE nlohmann_json)
# Драйвер принтера етикеток: TransportSpoolerRaw (winspool), растр LabelRaster (gdiplus),
# CreateStreamOnHGlobal у декоді картинок (ole32). Лінк — на ФІНАЛЬНУ DLL, бо збірка через
# $<TARGET_OBJECTS> не пропагує лінк-залежності OBJECT-бібліотек.
target_link_libraries(${TARGET} PRIVATE winspool gdiplus ole32)

# Додаємо лінкування UAPKI до основної DLL
if(BUILD_WITH_UAPKI)
    include(CMake/uapki_full_static.cmake)
    target_link_libraries(${TARGET} PRIVATE uapki_bundle)
endif()