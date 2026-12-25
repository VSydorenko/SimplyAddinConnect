#pragma once

#include <string>
#include <vector>
#include <functional>
#include <memory>
#include <cstdint>

/// Чому не вдався Open чи Send.
enum class TransportFailureKind {
    None,        ///< невдачі не було або транспорт причини не назвав
    Timeout,     ///< сплив час: пошуку імені, з'єднання або власна межа ОС
    Refused,     ///< другий бік відмовив у з'єднанні
    Address,     ///< адреси за іменем не дістали
    Cancelled,   ///< Open перервав CancelOpen
    Error        ///< решта, зокрема кожна невдача Send
};

struct TransportFailure {
    TransportFailureKind kind = TransportFailureKind::None;
    int code = 0;   ///< код ОС; 0 - коду ОС немає (сплив наш час, скасовано); -1 - збій до звернення до ОС чи без її коду
};

/**
 * @class ITransport
 * @brief Базовый интерфейс транспортного слоя
 * 
 * Определяет общий интерфейс для всех типов транспортного соединения:
 * COM-порты, TCP-соединения и RAW-очередь спулера принтера.
 */
class ITransport {
public:
    // Типы для обратных вызовов
    using DataReceivedCallback = std::function<void(const std::vector<uint8_t>&)>;
    using ErrorCallback = std::function<void(const std::string&, int)>;
    using ConnectionStateCallback = std::function<void(bool)>;
    
    /**
     * @brief Виртуальный деструктор
     */
    virtual ~ITransport() = default;
    
    /**
     * @brief Открыть соединение
     * @return true если соединение успешно открыто, false в противном случае
     */
    virtual bool Open() = 0;
    
    /**
     * @brief Закрыть соединение
     * @return true если соединение успешно закрыто, false в противном случае
     */
    virtual bool Close() = 0;

    /**
     * @brief Перервати Open, що вже триває в іншому потоці, і не дати наступних спроб. Дія остаточна.
     * @details Кличе DeviceSession::Stop: Close тоді ще кликати не можна. Транспорт, чий Open не чекає, не перевизначає.
     */
    virtual void CancelOpen() {}
    
    /**
     * @brief Проверить, открыто ли соединение
     * @return true если соединение открыто, false в противном случае
     */
    virtual bool IsOpen() const = 0;
    
    /**
     * @brief Отправить данные через соединение
     * @param data Данные для отправки
     * @return Количество отправленных байт или -1 в случае ошибки
     */
    virtual int Send(const std::vector<uint8_t>& data) = 0;

    /**
     * @brief Причина останньої невдачі: чинна після Open() == false або Send() < 0, до наступного Open.
     * @details Читає потік, що кликав, одразу після невдалого виклику; в іншому потоці - None. Send двох доріжок сесії і
     *          Open супервізора йдуть одночасно, тож спільне значення віддало б чужу причину. Скидає її лише Open того
     *          самого потоку; успішний Send не чистить.
     */
    TransportFailure LastFailure() const {
        const FailureSlot& slot = ThreadFailure();
        return slot.owner == this ? slot.failure : TransportFailure{};
    }
    
    /**
     * @brief Установить обработчик получения данных
     * @param callback Функция обратного вызова
     */
    virtual void SetDataReceivedCallback(DataReceivedCallback callback) = 0;
    
    /**
     * @brief Установить обработчик ошибок
     * @param callback Функция обратного вызова
     *
     * Текст ошибки может иметь отметки чужого текста (ServiceTools::Foreign): в приёмники идёт как есть, в другое
     * место - через SplitForeign(...).clean.
     */
    virtual void SetErrorCallback(ErrorCallback callback) = 0;
    
    /**
     * @brief Установить обработчик изменения состояния соединения
     * @param callback Функция обратного вызова
     */
    virtual void SetConnectionStateCallback(ConnectionStateCallback callback) = 0;

protected:
    /// Open на вході скидає причину; невдача Open, Send чи налаштування порту ставить її після колбеків помилки.
    void SetFailure(TransportFailure failure) { ThreadFailure() = { this, failure }; }

private:
    struct FailureSlot {
        const ITransport* owner = nullptr;
        TransportFailure failure;
    };
    static FailureSlot& ThreadFailure() {
        thread_local FailureSlot slot;
        return slot;
    }
};