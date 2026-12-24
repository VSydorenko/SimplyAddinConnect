#include "../core/pch.h"

#include "ServiceTools.h"
#include "../core/AddInNative.h"

/**
 * @file ServiceTools.cpp
 * @brief Имя компонента для журнала
 */

namespace ServiceTools {

/**
 * @brief Получает имя компонента по его указателю
 * 
 * @param component Указатель на компонент
 * @return std::string Имя компонента, готовое для использования в логах
 */
std::string GetComponentName(const AddInNative* component) {
    if (!component) {
        return "General";
    }
    
    try {
        // Получаем имя типа через RTTI
        const std::type_info& ti = typeid(*component);
        std::string fullName = ti.name();
        
        // Сначала удаляем все декораторы, которые могут быть добавлены компилятором
        // Например, для MSVC типичным форматом является "class ИмяКласса" или "struct ИмяКласса"
        static const std::string classPrefix = "class ";
        static const std::string structPrefix = "struct ";
        
        // Удаляем префикс "class " если есть
        if (fullName.find(classPrefix) == 0) {
            fullName.erase(0, classPrefix.length());
        }
        
        // Удаляем префикс "struct " если есть
        if (fullName.find(structPrefix) == 0) {
            fullName.erase(0, structPrefix.length());
        }
        
        // Находим имя класса без пространства имен (после последнего ::)
        size_t colonPos = fullName.find_last_of(':');
        size_t startPos = (colonPos == std::string::npos) ? 0 : colonPos + 1;
          // Находим позицию пробела после имени класса (если есть)
        size_t spacePos = fullName.find(' ', startPos);
        size_t endPos = (spacePos == std::string::npos) ? fullName.length() : spacePos;
        
        // Вырезаем имя класса
        std::string className = fullName.substr(startPos, endPos - startPos);
        
        // Удаляем возможные шаблонные параметры и прочие декораторы
        size_t templatePos = className.find('<');
        if (templatePos != std::string::npos) {
            className = className.substr(0, templatePos);
        }
        
        // Если после всех преобразований имя пусто или содержит только пробелы,
        // вернем информативное имя
        if (className.empty() || className.find_first_not_of(" \t\n\r") == std::string::npos) {
            return "Component_" + std::to_string(reinterpret_cast<uintptr_t>(component));
        }
        
        return className;
    }
    catch (...) {
        // В случае ошибки возвращаем уникальный идентификатор на основе адреса компонента
        return "UnknownComponent_" + std::to_string(reinterpret_cast<uintptr_t>(component));
    }
}

} // namespace ServiceTools
