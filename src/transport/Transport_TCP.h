#pragma once

#include "Transport.h"
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <functional>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

/**
 * @class TransportTCP
 * @brief Реализация транспортного слоя для TCP-соединения
 */
class TransportTCP : public ITransport {
public:
    /**
     * @brief Конструктор клиентского соединения
     * @param host Имя хоста или IP-адрес
     * @param port Номер порта
     * @param connectTimeoutMs Одна межа на весь Open у мілісекундах: пошук імені й усі адреси разом.
     *        <= 0 - адреси дістають по одній миттєвій перевірці, а пошук імені має лише власну межу.
     */
    TransportTCP(const std::string& host, int port, int connectTimeoutMs = CONNECT_TIMEOUT_MS);

    /**
     * @brief Деструктор
     */
    ~TransportTCP() override;
    
    // Реализация методов интерфейса ITransport
    bool Open() override;
    bool Close() override;
    void CancelOpen() override { m_openCancelled = true; }
    bool IsOpen() const override;
    int Send(const std::vector<uint8_t>& data) override;
    void SetDataReceivedCallback(DataReceivedCallback callback) override;
    void SetErrorCallback(ErrorCallback callback) override;
    void SetConnectionStateCallback(ConnectionStateCallback callback) override;
    
    /**
     * @brief Абортивне закриття: Close() скидає з'єднання (RST), а не закриває звичайно.
     * @details Типово вимкнено; увімкнене діє на всі наступні Close(), доки не вимкнути. Потрібне після запиту без відповіді: звичайне закриття лишає ОС право
     *          дослати команду зі старого сокета. Ненадіслані байти при скиданні відкидаються.
     */
    void SetAbortiveClose(bool on) { m_abortiveClose = on; }

    // Тип функции записи в сокет (тестовый шов для all-or-error / partial-write).
    using SendFn = std::function<int(SOCKET, const char*, int)>;

    /**
     * @brief Тестовый шов: подменить функцию записи в сокет (partial-write / провал).
     * @details По умолчанию — ::send. Задаётся ДО активной отправки; используется
     *          только тестами (смоук all-or-error без реального обрыва сети).
     */
    void SetSendFunctionForTest(SendFn fn);

    /// Тестовий шов: замість пошуку імені брати ці адреси (непорожній перелік).
    void SetAddressesForTest(std::vector<sockaddr_in> addrs) { m_testAddrs = std::move(addrs); }

    /// Тестовий шов: сокет активного з'єднання (для getsockopt у харнесі).
    SOCKET GetSocketForTest() const { return m_socket.load(); }

private:
    // Разрешённый адрес (унифицирует numeric-путь и DNS-с-дедлайном).
    struct ResolvedAddr {
        sockaddr_storage addr;
        int addrlen;
        int family;
    };

    // Клиентское подключение (неблокирующий connect + select + SO_ERROR).
    // Причину невдачі дає failure; скасування поверх неї ставить Open.
    bool ConnectAsClient(TransportFailure& failure);
    // Резолв адреса без бесконечной блокировки: numeric (мгновенно) либо
    // GetAddrInfoExW до deadline (значення GetTickCount64, cancellable). Заполняет out.
    bool ResolveWithDeadline(std::vector<ResolvedAddr>& out, ULONGLONG deadline, TransportFailure& failure);

    // Методы для чтения
    void ReadThreadFunction();
    bool StartReadThread();
    void StopReadThread();

    // Инициализация WSA
    bool InitializeWinsock();

    // state(false) ровно один раз на разрыв (device-core.md §3.1 п.5).
    void EmitStateDown();

    // Приватные переменные
    std::string m_host;
    int m_port;
    int m_connectTimeoutMs;
    std::atomic<SOCKET> m_socket;
    std::atomic<bool> m_abortiveClose{false};
    std::atomic<bool> m_openCancelled{false};

    // Флаги состояния
    std::atomic<bool> m_isOpen;
    std::atomic<bool> m_readThreadRunning;
    // Гейт симметрии state(true)/state(false). Ставится true прямо перед
    // доставкой state(true); EmitStateDown эмитит state(false) ТОЛЬКО если up был
    // доставлен (exchange даёт и гейт, и exactly-once). Неудачный Open/reader-fail
    // (без state(true)) не даёт фантомный state(false).
    std::atomic<bool> m_upDelivered;
    std::atomic<bool> m_upAnnounced{false};   ///< обработчик state(true) отработал: reader может читать

    // Потоки и синхронизация
    std::thread m_readThread;
    std::mutex m_sendMutex;   // сериализует Send и защищает Close-порядок (device-core.md §3.1 п.2)

    // Обратные вызовы
    DataReceivedCallback m_dataReceivedCallback;
    ErrorCallback m_errorCallback;
    ConnectionStateCallback m_connectionStateCallback;

    // Функция записи в сокет (шов; по умолчанию ::send).
    SendFn m_sendFn;

    // Адреси замість пошуку імені (шов; типово порожньо).
    std::vector<sockaddr_in> m_testAddrs;

    // Буфер для чтения
    static constexpr size_t READ_BUFFER_SIZE = 4096;
    // Дедлайны (мс): весь Open по умолчанию и потолок DNS-резолва внутри него.
    static constexpr int CONNECT_TIMEOUT_MS = 10000;
    static constexpr int DNS_TIMEOUT_MS = 5000;
    // Крок очікування в Open: не довше за нього чекає той, хто кличе CancelOpen.
    static constexpr int CANCEL_STEP_MS = 50;
    // Keepalive: перша проба через 10 с простою, далі кожну секунду. Кількість проб у
    // Windows фіксована (10), тож мертва лінія виявляється за ~20 с.
    static constexpr ULONG KEEPALIVE_IDLE_MS = 10000;
    static constexpr ULONG KEEPALIVE_INTERVAL_MS = 1000;
};