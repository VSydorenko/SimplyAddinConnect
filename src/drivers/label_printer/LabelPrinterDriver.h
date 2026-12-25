#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include "../../platform/ExchangeJournal.h"
#include "../../platform/ResultEnvelope.h"
#include "LabelModel.h"
#include "LabelRaster.h"

class ITransport;

namespace labelprinter {

// Оркестратор друку етикеток: мульти-DeviceID, batch state machine, concurrency.
// Друк односпрямований і синхронний, тож DeviceSession/JobEngine НЕ використовуються —
// драйвер сам володіє ITransport на кожен зареєстрований пристрій.
//
// Життєвий цикл: Connect(profile) -> DeviceID; InitializePrinter/PrintLabels за DeviceID;
// Disconnect. Пакетний друк іде трьома станами packageStatus:
//   "first"          — скидає старий кеш формату, зберігає новий і друкує;
//   "regular"/"last" — вимагають активного кешу (інакше Fail "BAD_INPUT");
//   "last"           — після друку очищає кеш формату.
class LabelPrinterDriver {
public:
    // journalObject — номер об'єкта компоненти в журналі; 0 — події обміну нічиї.
    explicit LabelPrinterDriver(unsigned journalObject = 0);
    ~LabelPrinterDriver();

    LabelPrinterDriver(const LabelPrinterDriver&) = delete;
    LabelPrinterDriver& operator=(const LabelPrinterDriver&) = delete;

    // Реєструє пристрій за профілем підключення й повертає детермінований DeviceID
    // (лічильник рядком). Транспорт створюється одразу (лінива Open — при першому Send).
    std::string Connect(const DeviceProfile& profile);

    // Надсилає ініціалізаційний блок ZPL (темність/швидкість/розмір) на пристрій.
    ResultEnvelope InitializePrinter(const std::string& deviceId);

    // Друкує пакет етикеток. packageStatus керує кешем формату (див. опис класу).
    // Успіх = усі етикетки пакета прийнято транспортом (у чергу / у сокет), НЕ фізичний друк.
    // Payload при успіху: {acceptedInstances, acceptedCopies}.
    ResultEnvelope PrintLabels(const std::string& deviceId, const LabelBatch& batch, const std::string& packageStatus);

    // Знімає реєстрацію пристрою й закриває його транспорт (best-effort).
    void Disconnect(const std::string& deviceId);

    // Дописує в журнал події обміну всіх пристроїв, чекаючи не довше ExchangeJournal::kFlushLimit. Окремо від
    // Disconnect: той знімає ще й старий пристрій повторного Подключить і тимчасовий пристрій ТестУстройства, а вони
    // чекати на диск і починати серію невдалих connect заново не мають.
    void FlushExchange() noexcept { exchange_.Flush(); }

    // true, якщо DeviceID зареєстровано.
    bool IsConnected(const std::string& deviceId) const;

    // Форсує ліниву Open і одразу закриває — для ТестУстройства БПО. Доводить
    // ДОСЯЖНІСТЬ (TCP: конект на host:port; spooler: OpenPrinter на черзі) і
    // НІЧОГО НЕ ДРУКУЄ: ініт-пакет змінив би стан принтера (темність/швидкість/
    // розмір), а адміністратор, який тисне «тест», на це не підписувався.
    // Уже відкритий транспорт лишається відкритим.
    ResultEnvelope Probe(const std::string& deviceId);

    // Тест-хук: підмінити фабрику транспорту (напр. фейковий ITransport-захоплювач).
    // Задавати ДО Connect. Порожня фабрика → реальний MakeTransport (spooler/tcp).
    using TransportFactory = std::function<std::unique_ptr<ITransport>(const DeviceProfile&)>;
    void SetTransportFactoryForTest(TransportFactory factory);

private:
    // Контекст одного пристрою. Власний m серіалізує генерацію+Send цього пристрою,
    // не блокуючи інші пристрої (registryMutex_ тримається лише навколо map).
    struct DeviceContext {
        std::unique_ptr<ITransport> transport;
        bool linked = false;   // канал відкрили ми, і його закриття ще не в журналі
        std::optional<LabelFormatting> cachedFormatting;
        DeviceProfile profile;
        std::mutex m;
    };

    std::unique_ptr<ITransport> MakeTransport(const DeviceProfile& profile) const;

    // Пошук контексту під registryMutex_; повертає shared_ptr-КОПІЮ (взяту під замком).
    // Ця копія тримає контекст живим на весь час in-flight операції, навіть якщо
    // паралельний Disconnect цього ж DeviceID зробить erase з мапи — тобто UAF неможливий.
    std::shared_ptr<DeviceContext> Lookup(const std::string& deviceId) const;

    // Забезпечує відкритий транспорт і надсилає всі байти (all-or-error).
    ResultEnvelope SendBytes(DeviceContext& ctx, const std::vector<uint8_t>& bytes);

    // Дії з каналом разом з їхніми подіями журналу. Кликати під ctx.m: порядок подій пристрою — порядок дій.
    bool OpenChannel(DeviceContext& ctx);
    void CloseChannel(DeviceContext& ctx);
    // Канал закрився без нас (другий бік або сам транспорт після невдалого Send) — подія close, by = peer.
    void NoteLostChannel(DeviceContext& ctx);

    // GDI+ живе весь час життя драйвера (= час життя компоненти, конструюється поза DllMain),
    // тож растровий шар LabelRaster::Render у продакшн-шляху BuildLabel завжди має ініціалізований
    // GDI+ — без цього члена растр (текст/картинки/рамки) тихо випадав би, лишаючи самі штрихкоди.
    // Перший член: конструюється до реєстру, руйнується після нього.
    GdiplusRuntime gdiplus_;

    // До реєстру: руйнується після пристроїв і в деструкторі дописує їхні останні події.
    ExchangeJournal exchange_;

    mutable std::mutex registryMutex_;                            // лише навколо devices_/nextId_
    std::map<std::string, std::shared_ptr<DeviceContext>> devices_;
    unsigned long long nextId_ = 1;                              // джерело детермінованих DeviceID
    TransportFactory transportFactory_;                          // тест-фабрика; порожня → MakeTransport
};

} // namespace labelprinter
