#include "../core/pch.h"

#include "Transport_TCP.h"
#include "../helpers/ServiceTools.h"
#include <mstcpip.h>   // tcp_keepalive / SIO_KEEPALIVE_VALS
#include <algorithm>
#include <cstring>

namespace {
/// Невдача з'єднання за кодом ОС.
TransportFailure ConnectFailure(int code)
{
    const TransportFailureKind kind = code == WSAECONNREFUSED ? TransportFailureKind::Refused
                                    : code == WSAETIMEDOUT    ? TransportFailureKind::Timeout
                                                              : TransportFailureKind::Error;
    return { kind, code };
}
} // namespace

TransportTCP::TransportTCP(const std::string& host, int port, int connectTimeoutMs)
    : m_host(host),
      m_port(port),
      m_connectTimeoutMs(connectTimeoutMs),
      m_socket(INVALID_SOCKET),
      m_isOpen(false),
      m_readThreadRunning(false),
      m_upDelivered(false),
      m_sendFn([](SOCKET s, const char* buf, int len) { return ::send(s, buf, len, 0); })
{
    NEUTRAL_REPORT_DEBUG("TransportTCP", "Создан объект TCP-клиента: " + ServiceTools::WorkAddress(m_host) + ":" + std::to_string(m_port));
    InitializeWinsock();
}

TransportTCP::~TransportTCP()
{
    NEUTRAL_REPORT_DEBUG("TransportTCP",
                       "Уничтожение объекта TCP-клиента: " + ServiceTools::WorkAddress(m_host) + ":" + std::to_string(m_port));
    Close();
    WSACleanup();
}

bool TransportTCP::InitializeWinsock()
{
    WSADATA wsaData;
    int result = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (result != 0)
    {
        std::string errorMsg = "Ошибка инициализации Winsock. Ошибка: " + std::to_string(result);
        NEUTRAL_REPORT_ERROR("TransportTCP", errorMsg);
        
        if (m_errorCallback)
        {
            m_errorCallback(errorMsg, result);
        }
        return false;
    }
    
    return true;
}

bool TransportTCP::Open()
{
    SetFailure({});
    if (m_isOpen)
    {
        NEUTRAL_REPORT_WARN("TransportTCP", "Попытка открыть уже открытое соединение");
        return true;
    }

    TransportFailure failure;
    if (ConnectAsClient(failure)) return true;
    if (m_openCancelled) failure = { TransportFailureKind::Cancelled, 0 };
    SetFailure(failure);
    return false;
}

bool TransportTCP::ResolveWithDeadline(std::vector<ResolvedAddr>& out, ULONGLONG deadline, TransportFailure& failure)
{
    out.clear();
    std::string portStr = std::to_string(m_port);

    for (const sockaddr_in& a : m_testAddrs)
    {
        ResolvedAddr ra{};
        std::memcpy(&ra.addr, &a, sizeof(a));
        ra.addrlen = static_cast<int>(sizeof(a));
        ra.family = AF_INET;
        out.push_back(ra);
    }
    if (!out.empty()) return true;

    // 1) Быстрый numeric-путь (без DNS, мгновенно) — не блокирует поток.
    {
        struct addrinfo hints = {0};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        hints.ai_flags = AI_NUMERICHOST;   // только числовой адрес, без резолва имён

        struct addrinfo* result = nullptr;
        if (getaddrinfo(m_host.c_str(), portStr.c_str(), &hints, &result) == 0)
        {
            for (struct addrinfo* p = result; p != nullptr; p = p->ai_next)
            {
                if (p->ai_addrlen == 0 || p->ai_addrlen > sizeof(sockaddr_storage)) continue;
                ResolvedAddr ra{};
                std::memcpy(&ra.addr, p->ai_addr, p->ai_addrlen);
                ra.addrlen = static_cast<int>(p->ai_addrlen);
                ra.family = p->ai_family;
                out.push_back(ra);
            }
            freeaddrinfo(result);
            if (!out.empty()) return true;
        }
    }

    // 2) Имя хоста → DNS с дедлайном через cancellable GetAddrInfoExW.
    // Корректная конвертация UTF-8 → wide через ServiceTools (наивное
    // widening m_host.begin()..end() ломало non-ASCII/IDN-хосты). Порт — ASCII.
    std::wstring wHost = ServiceTools::U16StringToWString(ServiceTools::SafeMB2WCHAR(m_host.c_str()));
    std::wstring wPort(portStr.begin(), portStr.end());

    ADDRINFOEXW hintsEx = {0};
    hintsEx.ai_family = AF_UNSPEC;
    hintsEx.ai_socktype = SOCK_STREAM;
    hintsEx.ai_protocol = IPPROTO_TCP;

    PADDRINFOEXW resultEx = nullptr;
    OVERLAPPED overlapped = {0};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (overlapped.hEvent == nullptr)
    {
        failure = { TransportFailureKind::Error, static_cast<int>(GetLastError()) };
        NEUTRAL_REPORT_ERROR("TransportTCP", "Не удалось создать событие для DNS-резолва");
        return false;
    }

    HANDLE cancelHandle = nullptr;
    int rc = GetAddrInfoExW(wHost.c_str(), wPort.c_str(), NS_ALL, nullptr,
                            &hintsEx, &resultEx, nullptr, &overlapped,
                            nullptr, &cancelHandle);

    bool ok = false;
    failure = { TransportFailureKind::Address, rc == WSA_IO_PENDING ? 0 : rc };
    if (rc == 0)
    {
        ok = true;   // синхронно завершился
    }
    else if (rc == WSA_IO_PENDING)
    {
        DWORD wr = WAIT_TIMEOUT;
        // За годинником, а не лічбою кроків: кожне очікування триває довше за крок, і похибка накопичувалась би.
        for (ULONGLONG now = GetTickCount64(); now < deadline && wr == WAIT_TIMEOUT && !m_openCancelled; now = GetTickCount64())
            wr = WaitForSingleObject(overlapped.hEvent,
                                     static_cast<DWORD>((std::min)(deadline - now, static_cast<ULONGLONG>(CANCEL_STEP_MS))));
        if (wr == WAIT_OBJECT_0)
        {
            int err = GetAddrInfoExOverlappedResult(&overlapped);
            ok = (err == 0);
            failure.code = err;
        }
        else
        {
            // Дедлайн истёк — отменяем и не «висим».
            failure = { TransportFailureKind::Timeout, 0 };
            if (cancelHandle) GetAddrInfoExCancel(&cancelHandle);
            WaitForSingleObject(overlapped.hEvent, INFINITE);   // дождаться завершения отмены
            GetAddrInfoExOverlappedResult(&overlapped);
            NEUTRAL_REPORT_ERROR("TransportTCP",
                                 "DNS-резолв превысил дедлайн или прерван для: " + ServiceTools::WorkAddress(m_host));
        }
    }

    if (ok && resultEx)
    {
        for (PADDRINFOEXW p = resultEx; p != nullptr; p = p->ai_next)
        {
            if (p->ai_addrlen == 0 || p->ai_addrlen > sizeof(sockaddr_storage)) continue;
            ResolvedAddr ra{};
            std::memcpy(&ra.addr, p->ai_addr, p->ai_addrlen);
            ra.addrlen = static_cast<int>(p->ai_addrlen);
            ra.family = p->ai_family;
            out.push_back(ra);
        }
    }
    if (resultEx) FreeAddrInfoExW(resultEx);
    CloseHandle(overlapped.hEvent);

    if (out.empty())
    {
        std::string errorMsg = "Не удалось получить адрес для: " + ServiceTools::WorkAddress(m_host) + ":" + portStr;
        NEUTRAL_REPORT_ERROR("TransportTCP", errorMsg);
        if (m_errorCallback) m_errorCallback(errorMsg, WSAGetLastError());
        return false;
    }
    return true;
}

bool TransportTCP::ConnectAsClient(TransportFailure& failure)
{
    std::string portStr = std::to_string(m_port);
    NEUTRAL_REPORT_INFO("TransportTCP", "Подключение к " + ServiceTools::WorkAddress(m_host) + ":" + portStr);

    // Одна межа на весь Open: пошук імені й усі адреси разом (#151).
    const ULONGLONG openStart = GetTickCount64();
    const ULONGLONG openDeadline = openStart + static_cast<ULONGLONG>((std::max)(m_connectTimeoutMs, 0));
    const ULONGLONG dnsDeadline = m_connectTimeoutMs > 0 ? (std::min)(openDeadline, openStart + DNS_TIMEOUT_MS)
                                                         : openStart + DNS_TIMEOUT_MS;

    std::vector<ResolvedAddr> addrs;
    if (!ResolveWithDeadline(addrs, dnsDeadline, failure))
    {
        return false;   // сообщение об ошибке уже выдано
    }

    SOCKET sock = INVALID_SOCKET;
    for (size_t i = 0; i < addrs.size(); ++i)
    {
        const ResolvedAddr& ra = addrs[i];
        if (m_openCancelled) break;
        sock = socket(ra.family, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET)
        {
            failure = { TransportFailureKind::Error, WSAGetLastError() };
            NEUTRAL_REPORT_WARN("TransportTCP", "Ошибка создания сокета. Ошибка: " +
                                std::to_string(WSAGetLastError()));
            continue;
        }

        // Неблокирующий режим для connect с дедлайном.
        u_long nonBlocking = 1;
        ioctlsocket(sock, FIONBIO, &nonBlocking);

        // Причина - від останньої спробуваної адреси; код беремо одразу, поки його не змінив інший виклик Winsock.
        int cr = connect(sock, reinterpret_cast<const sockaddr*>(&ra.addr), ra.addrlen);
        const int connectError = cr == 0 ? 0 : WSAGetLastError();
        bool connected = false;
        if (cr == 0)
        {
            connected = true;   // мгновенное подключение (loopback)
        }
        else if (connectError == WSAEWOULDBLOCK)
        {
            // Ждём готовности к записи в пределах дедлайна.
            // Короткими шагами: иначе CancelOpen ждал бы весь дедлайн выключенного терминала (#138).
            fd_set writeFds, exceptFds;
            int sel = 0;
            // Залишок ділимо на адреси, що лишились: мертва перша не з'їдає час решти.
            const ULONGLONG start = GetTickCount64();
            const ULONGLONG deadline = start + (start < openDeadline ? (openDeadline - start) / (addrs.size() - i) : 0);
            do
            {
                FD_ZERO(&writeFds); FD_SET(sock, &writeFds);
                FD_ZERO(&exceptFds); FD_SET(sock, &exceptFds);
                const ULONGLONG now = GetTickCount64();
                const long left = now < deadline ? static_cast<long>(deadline - now) : 0;
                timeval tv{ 0, (std::min)(left, static_cast<long>(CANCEL_STEP_MS)) * 1000 };
                sel = select(0, nullptr, &writeFds, &exceptFds, &tv);
            } while (sel == 0 && !m_openCancelled && GetTickCount64() < deadline);
            if (sel > 0)
            {
                // Отказ приходит в exceptFds, причина - в SO_ERROR; закрытый сокет её уже не отдаст.
                int soErr = 0;
                int soLen = sizeof(soErr);
                if (getsockopt(sock, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&soErr), &soLen) != 0)
                {
                    soErr = WSAGetLastError();
                }
                connected = soErr == 0 && FD_ISSET(sock, &writeFds);
                if (!connected) failure = ConnectFailure(soErr);
            }
            else if (sel == 0)
            {
                failure = { TransportFailureKind::Timeout, 0 };
            }
            else
            {
                failure = ConnectFailure(WSAGetLastError());
            }
        }
        else
        {
            failure = ConnectFailure(connectError);
        }

        // Возврат в блокирующий режим (reader/Send работают синхронно).
        u_long blocking = 0;
        ioctlsocket(sock, FIONBIO, &blocking);

        if (connected)
        {
            break;
        }

        NEUTRAL_REPORT_WARN("TransportTCP", "Не удалось подключиться к адресу. Пробуем следующий.");
        closesocket(sock);
        sock = INVALID_SOCKET;
    }

    if (sock == INVALID_SOCKET)
    {
        std::string errorMsg = "Не удалось подключиться к: " + ServiceTools::WorkAddress(m_host) + ":" + portStr;
        NEUTRAL_REPORT_ERROR("TransportTCP", errorMsg);
        if (m_errorCallback) m_errorCallback(errorMsg, WSAGetLastError());
        return false;
    }

    // TCP keepalive - ЗАВЖДИ, без опції (docs/architecture/ecrprivatjson.md §5.2). Протокол вимагає тримати з'єднання
    // відкритим (еталонна схема, крок 6 «keepalive»), а тихий обрив інакше не виявити:
    // ні FIN, ні RST не буде, reader висітиме в recv. Нуль протокольного трафіку - термінал
    // не турбуємо, працює й під час операції.
    {
        BOOL on = TRUE;
        if (setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE,
                       reinterpret_cast<const char*>(&on), sizeof(on)) == SOCKET_ERROR) {
            NEUTRAL_REPORT_WARN("TransportTCP",
                "Не вдалося увімкнути SO_KEEPALIVE, код " + std::to_string(WSAGetLastError()));
        }
        tcp_keepalive ka{ 1, KEEPALIVE_IDLE_MS, KEEPALIVE_INTERVAL_MS };
        DWORD returned = 0;
        if (WSAIoctl(sock, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0,
                     &returned, nullptr, nullptr) == SOCKET_ERROR) {
            NEUTRAL_REPORT_WARN("TransportTCP",
                "SIO_KEEPALIVE_VALS не застосовано, код " + std::to_string(WSAGetLastError()));
        }
    }

    // Идемпотентность reader-lifecycle. Reader предыдущего соединения при
    // remote-close НЕ сбрасывает m_readThreadRunning; дожинаем завершившийся поток
    // (StopReadThread по m_readThread.joinable() задоинит его и сбросит флаг) ДО
    // запуска нового reader, иначе повторный Open() без Close() увидел бы
    // m_readThreadRunning==true → StartReadThread вернул бы true БЕЗ reader →
    // тихий deadlock приёма. Join также сериализует нас с трейлером старого reader
    // (его EmitStateDown завершится ДО возврата join), поэтому m_upDelivered ниже
    // выставляется поверх уже потреблённого прошлого значения — без гонки.
    StopReadThread();

    // Після розриву без Close тут ще лежить старий сокет: закриваємо, інакше він живе до кінця процесу (#151).
    // Reader уже приєднано, тож закритий дескриптор у його recv не потрапить.
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        const SOCKET old = m_socket.exchange(sock);
        if (old != INVALID_SOCKET) closesocket(old);
    }

    m_isOpen = true;
    m_upAnnounced = false;

    // Запускаем поток чтения. Читать он начнёт после доставки state(true) (m_upAnnounced).
    if (!StartReadThread())
    {
        failure = { TransportFailureKind::Error, -1 };
        NEUTRAL_REPORT_ERROR("TransportTCP", "Не удалось запустить поток чтения");
        Close();
        return false;
    }

    NEUTRAL_REPORT_INFO("TransportTCP", "Успешно подключено к: " + ServiceTools::WorkAddress(m_host) + ":" + portStr);

    // Помечаем «up доставлен» РОВНО перед доставкой state(true), чтобы EmitStateDown эмитил парный state(false)
    // только для реально поднятого соединения: неудачный старт reader выше ушёл в Close ещё до пометки.
    m_upDelivered = true;
    if (m_connectionStateCallback)
    {
        m_connectionStateCallback(true);
    }
    m_upAnnounced = true;

    return true;
}

bool TransportTCP::Close()
{
    // Контракт (device-core.md §3.1): идемпотентный; освобождает ресурсы ПО ВАЛИДНОСТИ (сокет/поток),
    // а НЕ по флагу m_isOpen — чтобы дочистить сокет и после remote-close.

    // 1) Синхронизация с Send (§3.1 п.2): под тем же m_sendMutex обнуляем дескриптор,
    //    чтобы не закрыть сокет посреди активной отправки. Порядок (§3.1 п.3):
    //    exchange(socket→INVALID) → shutdown(SD_BOTH) → closesocket → (потом join).
    //    Абортивне закриття shutdown пропускає: лише SO_LINGER{1,0} і closesocket.
    SOCKET sock;
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        sock = m_socket.exchange(INVALID_SOCKET);
        m_isOpen = false;
    }
    if (sock != INVALID_SOCKET)
    {
        NEUTRAL_REPORT_INFO("TransportTCP", "Закрытие TCP-соединения: " + ServiceTools::WorkAddress(m_host) + ":" + std::to_string(m_port));
        if (m_abortiveClose)
        {
            // Без shutdown: він надіслав би FIN, і другий бік побачив би звичайне закриття.
            // closesocket сам розблоковує recv у reader.
            const linger reset{ 1, 0 };
            if (setsockopt(sock, SOL_SOCKET, SO_LINGER,
                           reinterpret_cast<const char*>(&reset), sizeof(reset)) == SOCKET_ERROR)
            {
                NEUTRAL_REPORT_WARN("TransportTCP",
                    "Не вдалося задати SO_LINGER, код " + std::to_string(WSAGetLastError()));
            }
        }
        else
        {
            shutdown(sock, SD_BOTH);  // разблокировать recv в reader ДО join
        }
        closesocket(sock);
    }

    // 2) Останавливаем reader (recv уже разблокирован закрытием сокета) и join.
    StopReadThread();

    // 3) state(false) ровно один раз (§3.1 п.5): если reader уже сообщил разрыв —
    //    здесь no-op; после возврата Close колбеков больше нет (§3.1 п.4).
    EmitStateDown();

    NEUTRAL_REPORT_INFO("TransportTCP", "TCP-соединение закрыто");
    return true;
}

void TransportTCP::EmitStateDown()
{
    // state(false) ровно один раз И только если ранее доставлен state(true).
    // exchange(false) даёт и гейт «up был доставлен», и exactly-once (лишь один
    // вызывающий увидит true) — симметрия контракта (§3.1 п.5). Неудачный первый
    // Open / reader-fail до пометки m_upDelivered не породит фантомный state(false).
    if (m_upDelivered.exchange(false))
    {
        if (m_connectionStateCallback)
        {
            m_connectionStateCallback(false);
        }
    }
}

bool TransportTCP::IsOpen() const
{
    return m_isOpen;
}

int TransportTCP::Send(const std::vector<uint8_t>& data)
{
    if (data.empty())
    {
        NEUTRAL_REPORT_WARN("TransportTCP", "Попытка отправить пустые данные");
        return 0;
    }

    bool needClose = false;      // фатальный обрыв: Close() ПОСЛЕ снятия m_sendMutex
    // Колбек ошибки НЕ вызываем из-под m_sendMutex (§3.1 п.7 «колбеки не из-под
    // внутреннего лока»), иначе реентрантный Close/Send из колбека → self-deadlock
    // (Close берёт тот же m_sendMutex). Зеркалим needClose-deferral: под локом лишь
    // сохраняем сообщение/код + флаг, вызываем колбек ПОСЛЕ выхода из скоупа.
    bool needErrorCb = false;
    std::string cbErrorMsg;
    int cbErrorCode = 0;
    int result = -1;
    {
        // Блокируем mutex: сериализация Send и синхронизация с Close (§3.1 п.2).
        std::lock_guard<std::mutex> lock(m_sendMutex);

        SOCKET sock = m_socket.load();
        if (!m_isOpen || sock == INVALID_SOCKET)
        {
            cbErrorMsg = "Попытка отправить данные через закрытое соединение";
            NEUTRAL_REPORT_ERROR("TransportTCP", cbErrorMsg);
            needErrorCb = true;
            cbErrorCode = -1;
            // result остаётся -1; колбек — после снятия m_sendMutex (см. ниже).
        }
        else
        {
            // ALL-OR-ERROR (§3.1 п.6): дописываем остаток в цикле; partial → продолжаем,
            // любая ошибка → -1 (никогда не «успех» на частичной записи).
            const char* buf = reinterpret_cast<const char*>(data.data());
            const size_t total = data.size();
            size_t written = 0;
            bool failed = false;
            while (written < total)
            {
                int n = m_sendFn(sock, buf + written, static_cast<int>(total - written));
                if (n == SOCKET_ERROR || n <= 0)
                {
                    int error = (n == SOCKET_ERROR) ? WSAGetLastError() : -1;
                    cbErrorMsg = "Ошибка при отправке данных. Ошибка: " + std::to_string(error);
                    NEUTRAL_REPORT_ERROR("TransportTCP", cbErrorMsg);
                    needErrorCb = true;
                    cbErrorCode = error;

                    if (error == WSAECONNRESET || error == WSAECONNABORTED)
                    {
                        NEUTRAL_REPORT_WARN("TransportTCP", "Соединение разорвано удаленной стороной");
                        needClose = true;   // синхронный обрыв — детект в вызове (precedence вердиктів, device-core.md §5.6 п.3)
                    }
                    failed = true;
                    break;
                }
                written += static_cast<size_t>(n);
            }

            if (!failed)
            {
                NEUTRAL_REPORT_DEBUG("TransportTCP", "Отправлено " + std::to_string(written) + " байт");
                result = static_cast<int>(written);   // == data.size()
            }
        }
    }

    // Колбеки — ВНЕ m_sendMutex (§3.1 п.7). Порядок: сначала errorCallback, затем Close;
    // оба безопасны для реентрантного Close/Send из колбека (лок уже снят).
    if (needErrorCb && m_errorCallback)
    {
        m_errorCallback(cbErrorMsg, cbErrorCode);
    }
    if (needClose)
    {
        Close();
    }
    if (result < 0) SetFailure({ TransportFailureKind::Error, cbErrorCode });
    return result;
}

void TransportTCP::SetSendFunctionForTest(SendFn fn)
{
    m_sendFn = std::move(fn);
}

void TransportTCP::SetDataReceivedCallback(DataReceivedCallback callback)
{
    m_dataReceivedCallback = callback;
}

void TransportTCP::SetErrorCallback(ErrorCallback callback)
{
    m_errorCallback = callback;
}

void TransportTCP::SetConnectionStateCallback(ConnectionStateCallback callback)
{
    m_connectionStateCallback = callback;
}

bool TransportTCP::StartReadThread()
{
    if (m_readThreadRunning)
    {
        return true;
    }

    m_readThreadRunning = true;
    
    try
    {
        m_readThread = std::thread(&TransportTCP::ReadThreadFunction, this);
        NEUTRAL_REPORT_DEBUG("TransportTCP", "Поток чтения запущен");
        return true;
    }
    catch (const std::exception& e)
    {
        m_readThreadRunning = false;
        std::string errorMsg = "Не удалось создать поток чтения: " + ServiceTools::Foreign(e.what());
        NEUTRAL_REPORT_ERROR("TransportTCP", errorMsg);
        
        if (m_errorCallback)
        {
            m_errorCallback(errorMsg, -1);
        }
        return false;
    }
}

void TransportTCP::StopReadThread()
{
    if (!m_readThreadRunning)
    {
        return;
    }

    m_readThreadRunning = false;
    
    if (m_readThread.joinable())
    {
        NEUTRAL_REPORT_DEBUG("TransportTCP", "Ожидание завершения потока чтения");
        m_readThread.join();
    }
    
    NEUTRAL_REPORT_DEBUG("TransportTCP", "Поток чтения остановлен");
}

void TransportTCP::ReadThreadFunction()
{
    std::vector<char> buffer(READ_BUFFER_SIZE);

    // Разрыв может случиться сразу после подключения. Не дождавшись доставки state(true), reader завершился бы без
    // state(false) или выдал бы его раньше, и сессия считала бы мёртвое соединение живым (#137).
    while (!m_upAnnounced && m_readThreadRunning) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    while (m_readThreadRunning && m_isOpen && m_socket != INVALID_SOCKET)
    {
        int bytesReceived = recv(m_socket, buffer.data(), static_cast<int>(buffer.size()), 0);
        
        if (bytesReceived > 0)
        {
            NEUTRAL_REPORT_DEBUG("TransportTCP", "Получено " + std::to_string(bytesReceived) + " байт");
            
            if (m_dataReceivedCallback)
            {
                std::vector<uint8_t> receivedData(buffer.begin(), buffer.begin() + bytesReceived);
                m_dataReceivedCallback(receivedData);
            }
        }
        else if (bytesReceived == 0)
        {
            // Соединение закрыто корректно
            NEUTRAL_REPORT_INFO("TransportTCP", "Соединение закрыто удаленной стороной");
            break;
        }
        else
        {
            // Ошибка приема данных
            int error = WSAGetLastError();
            
            // Игнорируем ошибку, если поток был остановлен извне.
            // TOCTOU: локальный Close закрывает сокет и сбрасывает m_isOpen
            // ПОД m_sendMutex, а m_readThreadRunning — позже (в StopReadThread).
            // recv на уже закрытом сокете вернёт ошибку раньше, чем сбросится
            // m_readThreadRunning → фантомный m_errorCallback(WSAENOTSOCK) для
            // чистого закрытия. Гейтим и по m_isOpen: закрытие уже помечено.
            if (!m_readThreadRunning || !m_isOpen)
            {
                break;
            }
            
            std::string errorMsg = "Ошибка приема данных. Ошибка: " + std::to_string(error);
            NEUTRAL_REPORT_ERROR("TransportTCP", errorMsg);
            
            if (m_errorCallback)
            {
                m_errorCallback(errorMsg, error);
            }
            
            // Любая ошибка recv на блокирующем сокете - соединения больше нет. В том числе WSAETIMEDOUT: таймаут приёма
            // мы не ставим, это ответ keepalive о пропавшей линии. Оставшись в цикле, мы считали бы её живой.
            break;
        }
    }
    
    // Выход из цикла = разрыв/ошибка/локальный Close. Помечаем соединение закрытым
    // и сообщаем state(false) РОВНО один раз (§3.1 п.5): при локальном Close это уже
    // сделал Close (EmitStateDown идемпотентен), при remote-close — здесь.
    m_isOpen = false;
    EmitStateDown();

    NEUTRAL_REPORT_DEBUG("TransportTCP", "Поток чтения завершен");
}