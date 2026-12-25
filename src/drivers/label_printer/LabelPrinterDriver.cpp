#include "../../core/pch.h"
#include "LabelPrinterDriver.h"
#include "LabelZplGenerator.h"
#include "../../transport/Transport.h"
#include "../../transport/Transport_TCP.h"
#include "../../transport/Transport_SpoolerRaw.h"
#include "../../helpers/ServiceTools.h"
#include "../../platform/HidingRules.h"
#include <chrono>
#include <exception>

namespace labelprinter {

namespace {
constexpr const char* kTag = "LabelPrinterDriver";

/// Причина невдалого connect у журналі.
std::string ConnectError(const TransportFailure& failure) {
    switch (failure.kind) {
    case TransportFailureKind::Timeout:   return "timeout";
    case TransportFailureKind::Refused:   return "refused";
    case TransportFailureKind::Address:   return "address";
    case TransportFailureKind::Cancelled: return "cancelled";
    case TransportFailureKind::None:      return "error:-1";   // транспорт причини не назвав
    default:                              return "error:" + std::to_string(failure.code);
    }
}

/// Адреса пристрою тими самими правилами, що PrinterName і Host в args.
Hiding::Json AddressFields(const DeviceProfile& profile) {
    const bool tcp = profile.transport == DeviceProfile::Transport::Tcp;
    const std::string& address = tcp ? profile.host : profile.printerName;
    const Hiding::Rule& rule = tcp ? Hiding::Device::Address() : Hiding::Device::PrintQueue();
    Hiding::Json fields{ { "addr", Hiding::Allows(rule, address) ? Hiding::Json(address) : Hiding::Marker(address) } };
    if (tcp) fields["port"] = profile.port;
    return fields;
}
}

// Конструктор/деструктор — поза класом: unique_ptr<ITransport> у DeviceContext вимагає
// повного типу ITransport при знищенні map, а він відомий лише в цьому TU.
LabelPrinterDriver::LabelPrinterDriver(unsigned journalObject) : exchange_(journalObject) {}

LabelPrinterDriver::~LabelPrinterDriver() {
    // Закриваємо всі транспорти, що лишилися. Реєстр більше ніхто не чіпає (dtor).
    std::lock_guard<std::mutex> lk(registryMutex_);
    for (auto& kv : devices_) {
        auto& ctx = kv.second;
        if (ctx && ctx->transport) CloseChannel(*ctx);
    }
    devices_.clear();
}

void LabelPrinterDriver::SetTransportFactoryForTest(TransportFactory factory) {
    transportFactory_ = std::move(factory);
}

std::unique_ptr<ITransport> LabelPrinterDriver::MakeTransport(const DeviceProfile& profile) const {
    if (profile.transport == DeviceProfile::Transport::Tcp)
        return std::make_unique<TransportTCP>(profile.host, profile.port);
    return std::make_unique<TransportSpoolerRaw>(profile.printerName);
}

std::shared_ptr<LabelPrinterDriver::DeviceContext>
LabelPrinterDriver::Lookup(const std::string& deviceId) const {
    std::lock_guard<std::mutex> lk(registryMutex_);
    auto it = devices_.find(deviceId);
    return it == devices_.end() ? nullptr : it->second;   // shared-копія під замком
}

std::string LabelPrinterDriver::Connect(const DeviceProfile& profile) {
    auto ctx = std::make_shared<DeviceContext>();
    ctx->profile = profile;
    // Фабрику читаємо поза registryMutex_ (тест-хук ставиться до Connect). Створення
    // транспорту не тримає реєстр — щоб паралельні Connect не серіалізувалися на I/O-конструкторах.
    ctx->transport = transportFactory_ ? transportFactory_(profile) : MakeTransport(profile);

    std::lock_guard<std::mutex> lk(registryMutex_);
    std::string id = std::to_string(nextId_++);
    devices_.emplace(id, std::move(ctx));
    NEUTRAL_REPORT_INFO(kTag, "Підключено пристрій: " + ServiceTools::WorkAddress(id));
    return id;
}

void LabelPrinterDriver::Disconnect(const std::string& deviceId) {
    std::shared_ptr<DeviceContext> ctx;
    {
        std::lock_guard<std::mutex> lk(registryMutex_);
        auto it = devices_.find(deviceId);
        if (it == devices_.end()) return;
        ctx = std::move(it->second);   // забираємо shared-власника з реєстру під registryMutex_
        devices_.erase(it);
    }
    // Закриття транспорту — поза registryMutex_ (I/O). Контекст уже вилучено з мапи, але
    // shared_ptr тримає його живим; in-flight операція зі своєю shared-копією теж
    // лишається валідною. lock(ctx->m) серіалізує закриття з будь-яким активним Send.
    if (ctx && ctx->transport) {
        std::lock_guard<std::mutex> lk(ctx->m);
        CloseChannel(*ctx);
    }
    NEUTRAL_REPORT_INFO(kTag, "Відключено пристрій: " + ServiceTools::WorkAddress(deviceId));
}

bool LabelPrinterDriver::IsConnected(const std::string& deviceId) const {
    std::lock_guard<std::mutex> lk(registryMutex_);
    return devices_.count(deviceId) > 0;
}

void LabelPrinterDriver::NoteLostChannel(DeviceContext& ctx) {
    if (!ctx.linked || ctx.transport->IsOpen()) return;
    ctx.linked = false;
    exchange_.Put("close", [] { return Hiding::Json{ { "by", "peer" } }; });
}

bool LabelPrinterDriver::OpenChannel(DeviceContext& ctx) {
    NoteLostChannel(ctx);
    const auto start = std::chrono::steady_clock::now();
    const bool opened = ctx.transport->Open();
    // Причина - thread_local, чинна до наступного звернення до транспорту: забираємо одразу.
    const TransportFailure failure = opened ? TransportFailure{} : ctx.transport->LastFailure();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    ctx.linked = opened;
    exchange_.PutConnect([&] {
        Hiding::Json fields = AddressFields(ctx.profile);
        fields["ms"] = ms;
        fields["error"] = opened ? Hiding::Json() : Hiding::Json(ConnectError(failure));
        return fields;
    });
    return opened;
}

void LabelPrinterDriver::CloseChannel(DeviceContext& ctx) {
    // Стан питаємо раз: між двома запитами потік читання може побачити розрив, і події не було б жодної.
    const bool open = ctx.transport->IsOpen();
    if (!open && !ctx.linked) return;
    ctx.transport->Close();   // і після розриву другим боком: сокет і потік читання звільняє лише Close
    ctx.linked = false;
    exchange_.Put("close", [&] { return Hiding::Json{ { "by", open ? "component" : "peer" } }; });
}

ResultEnvelope LabelPrinterDriver::SendBytes(DeviceContext& ctx, const std::vector<uint8_t>& bytes) {
    // Усі транспортні відмови зводимо до єдиного коду TRANSPORT_ERROR (таксономія §9);
    // конкретику лишаємо в description.
    if (!ctx.transport)
        return ResultEnvelope::Fail("TRANSPORT_ERROR", "Транспорт пристрою не ініціалізовано");
    if (!ctx.transport->IsOpen()) {
        if (!OpenChannel(ctx))
            return ResultEnvelope::Fail("TRANSPORT_ERROR", "Не вдалося відкрити канал до принтера");
    }
    exchange_.Put("tx", [&] {
        const std::string_view zpl(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return Hiding::Json{ { "len", bytes.size() }, { "zpl", Hiding::HideZpl(zpl) } };
    });
    const int sent = ctx.transport->Send(bytes);
    if (sent != static_cast<int>(bytes.size())) {
        // Неповна відправка причини не ставить: LastFailure тоді від попередньої невдачі.
        const TransportFailure failure = sent < 0 ? ctx.transport->LastFailure() : TransportFailure{};
        const int code = failure.kind == TransportFailureKind::None ? -1 : failure.code;
        exchange_.Put("rx", [&] { return Hiding::Json{ { "state", "error:" + std::to_string(code) } }; });
        NoteLostChannel(ctx);
        return ResultEnvelope::Fail("TRANSPORT_ERROR",
            "Транспорт прийняв " + std::to_string(sent) + " з " + std::to_string(bytes.size()) + " байтів");
    }
    return ResultEnvelope::Ok();
}

ResultEnvelope LabelPrinterDriver::Probe(const std::string& deviceId) {
    std::shared_ptr<DeviceContext> ctx = Lookup(deviceId);
    if (!ctx)
        return ResultEnvelope::Fail("NOT_CONNECTED", "Пристрій не підключено: " + ServiceTools::WorkAddress(deviceId));

    std::lock_guard<std::mutex> lk(ctx->m);
    if (!ctx->transport)
        return ResultEnvelope::Fail("TRANSPORT_ERROR", "Транспорт пристрою не ініціалізовано");
    if (ctx->transport->IsOpen()) {
        NEUTRAL_REPORT_INFO(kTag, "Канал до пристрою вже відкритий: " + ServiceTools::WorkAddress(deviceId));
        return ResultEnvelope::Ok();
    }
    if (!OpenChannel(*ctx))
        return ResultEnvelope::Fail("TRANSPORT_ERROR", "Не вдалося відкрити канал до принтера");
    CloseChannel(*ctx);   // повертаємо ліниво-закритий стан
    NEUTRAL_REPORT_INFO(kTag, "Канал до пристрою доступний: " + ServiceTools::WorkAddress(deviceId));
    return ResultEnvelope::Ok();
}

ResultEnvelope LabelPrinterDriver::InitializePrinter(const std::string& deviceId) {
    std::shared_ptr<DeviceContext> ctx = Lookup(deviceId);
    if (!ctx)
        return ResultEnvelope::Fail("NOT_CONNECTED", "Пристрій не підключено: " + ServiceTools::WorkAddress(deviceId));

    std::lock_guard<std::mutex> lk(ctx->m);
    try {
        const std::vector<uint8_t> zpl = LabelZplGenerator::BuildInit(ctx->profile);
        ResultEnvelope res = SendBytes(*ctx, zpl);
        if (!res.ok) {
            NEUTRAL_REPORT_ERROR(kTag, "Помилка ініціалізації принтера " + ServiceTools::WorkAddress(deviceId) + ": " + res.description);
            return res;
        }
        NEUTRAL_REPORT_INFO(kTag, "Ініціалізовано принтер: " + ServiceTools::WorkAddress(deviceId));
        return ResultEnvelope::Ok();
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, "Виняток під час ініціалізації " + ServiceTools::WorkAddress(deviceId) + ": " + ServiceTools::Foreign(e.what()));
        return ResultEnvelope::Fail("EXCEPTION", std::string("Виняток під час ініціалізації: ") + ServiceTools::Foreign(e.what()));
    }
}

ResultEnvelope LabelPrinterDriver::PrintLabels(const std::string& deviceId,
                                               const LabelBatch& batch,
                                               const std::string& packageStatus) {
    std::shared_ptr<DeviceContext> ctx = Lookup(deviceId);
    if (!ctx)
        return ResultEnvelope::Fail("NOT_CONNECTED", "Пристрій не підключено: " + ServiceTools::WorkAddress(deviceId));

    std::lock_guard<std::mutex> lk(ctx->m);

    const bool isFirst = (packageStatus == "first");

    // State machine кешу формату.
    if (isFirst) {
        if (!batch.formatting)
            return ResultEnvelope::Fail("BAD_INPUT", "Пакет 'first' без секції форматування");
        ctx->cachedFormatting = batch.formatting;   // reset старого стану + set нового
    } else {
        // Кеш формату встановлює ЛИШЕ 'first'. Без активного кешу 'regular'/'last' —
        // помилка вхідних даних, навіть якщо пакет несе власне форматування.
        if (!ctx->cachedFormatting)
            return ResultEnvelope::Fail("BAD_INPUT",
                "Пакет '" + ServiceTools::Foreign(packageStatus) + "' без активного форматування (немає попереднього 'first')");
    }

    const LabelFormatting& fmt = ctx->cachedFormatting.value();

    long acceptedInstances = 0;
    long acceptedCopies = 0;
    try {
        for (size_t i = 0; i < batch.labels.size(); ++i) {
            const LabelInstance& inst = batch.labels[i];

            GenResult gr = LabelZplGenerator::BuildLabel(fmt, inst, ctx->profile);
            if (!gr.ok) {
                ResultEnvelope r = ResultEnvelope::Fail(gr.errCode, gr.errDesc);
                r.payload["failedIndex"] = static_cast<int>(i);
                r.payload["acceptedInstances"] = acceptedInstances;
                r.payload["acceptedCopies"] = acceptedCopies;
                r.description += " (прийнято " + std::to_string(acceptedInstances) + " з " +
                                 std::to_string(batch.labels.size()) + " екземплярів; збій на #" + std::to_string(i) + ")";
                NEUTRAL_REPORT_ERROR(kTag, "Помилка генерації етикетки #" + std::to_string(i) +
                                           " на " + ServiceTools::WorkAddress(deviceId) + ": " + gr.errCode + " " + gr.errDesc);
                return r;
            }

            ResultEnvelope sres = SendBytes(*ctx, gr.zpl);
            if (!sres.ok) {
                sres.payload["failedIndex"] = static_cast<int>(i);
                sres.payload["acceptedInstances"] = acceptedInstances;
                sres.payload["acceptedCopies"] = acceptedCopies;
                sres.description += " (прийнято " + std::to_string(acceptedInstances) + " з " +
                                    std::to_string(batch.labels.size()) + " екземплярів; збій на #" + std::to_string(i) + ")";
                NEUTRAL_REPORT_ERROR(kTag, "Помилка відправлення етикетки #" + std::to_string(i) +
                                           " на " + ServiceTools::WorkAddress(deviceId) + ": " + sres.description);
                return sres;
            }

            acceptedInstances += 1;
            acceptedCopies += (inst.quantity > 0 ? inst.quantity : 1);
        }
    } catch (const std::exception& e) {
        NEUTRAL_REPORT_ERROR(kTag, "Виняток під час друку на " + ServiceTools::WorkAddress(deviceId) + ": " + ServiceTools::Foreign(e.what()));
        return ResultEnvelope::Fail("EXCEPTION", std::string("Виняток під час друку: ") + ServiceTools::Foreign(e.what()));
    }

    // "last" завершує пакет — скидаємо кеш формату.
    if (packageStatus == "last")
        ctx->cachedFormatting.reset();

    // MapResult: успіх → Ok({acceptedInstances, acceptedCopies}).
    nlohmann::json payload;
    payload["acceptedInstances"] = acceptedInstances;
    payload["acceptedCopies"] = acceptedCopies;
    NEUTRAL_REPORT_INFO(kTag, "Пакет '" + ServiceTools::Foreign(packageStatus) + "' прийнято на " + ServiceTools::WorkAddress(deviceId) +
                              ": екземплярів " + std::to_string(acceptedInstances) +
                              ", копій " + std::to_string(acceptedCopies));
    return ResultEnvelope::Ok(payload);
}

} // namespace labelprinter
