// ecr_privatjson_selftest — харнес пілотного драйвера ECRPrivatJSON (кодек/класифікатор/
// емулятор/e2e) без 1С і без UAPKI. Свій хенд-ролед раннер (як wire_selftest). pch тут НЕ підключаємо.
#include "support/CrashDump.h"
#include "../src/platform/ResultEnvelope.h"
#include "../src/drivers/ecr_privatjson/EcrJsonCodec.h"
#include "../src/drivers/ecr_privatjson/EcrPrivatJsonClassifier.h"
#include "../src/transport/IFrameClassifier.h"
#include "support/TerminalEmulator.h"
#include "../src/transport/DeviceSession.h"
#include "../src/transport/Transport_TCP.h"
#include "../src/transport/NullTerminatedFramer.h"
#include "../src/drivers/ecr_privatjson/EcrPrivatJsonDriver.h"
#include "../src/drivers/ecr_privatjson/EcrPrivatJsonAcquiring.h"
#include "../src/drivers/AcquiringReference.h"
#include "../src/platform/JobEngine.h"
#include "../src/core/AddInNative.h"   // 1С-фасад: інстанціювання компоненти через CreateObject
#include "../src/components/AcquiringFacadeBase.h"
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <atomic>
#include <chrono>
#include <thread>
#include <regex>
#include <mutex>
#include <functional>

static int g_failed = 0;
#define CHECK(c,n) do{ if(c){std::printf("[PASS] %s\n",n);} else {std::printf("[FAIL] %s\n",n);++g_failed;} }while(0)

static std::vector<uint8_t> Bytes(const std::string& s){ return {s.begin(), s.end()}; }

static void TestResultEnvelope() {
    auto ok = ResultEnvelope::Ok({{"invoiceNumber", "42"}});
    auto j = ok.ToJson();
    CHECK(j["ok"] == true && j["code"] == "OK" && j["payload"]["invoiceNumber"] == "42",
          "ResultEnvelope::Ok → {ok:true, code:OK, payload}");

    auto fail = ResultEnvelope::Fail("TIMEOUT", "Немає відповіді термінала");
    auto jf = fail.ToJson();
    CHECK(jf["ok"] == false && jf["code"] == "TIMEOUT" && jf["description"] == "Немає відповіді термінала",
          "ResultEnvelope::Fail → {ok:false, code, description}");
}

static void TestEcrJsonCodec() {
    // BuildRequest: PingDevice без params → точні байти (nlohmann сортує ключі: method<step)
    auto ping = EcrJsonCodec::BuildRequest("PingDevice", 0, nullptr);
    CHECK(ping == Bytes(R"({"method":"PingDevice","step":0})"),
          "BuildRequest PingDevice → exact bytes, без делімітера");

    // Parse: повна відповідь Purchase
    auto pr = EcrJsonCodec::Parse(Bytes(
        R"({"method":"Purchase","step":0,"params":{"invoiceNumber":"42"},"error":false,"errorDescription":""})"));
    CHECK(pr.valid && pr.method == "Purchase" && pr.error == false && pr.params["invoiceNumber"] == "42",
          "Parse Purchase → поля method/error/params");

    // Parse: ServiceMessage deviceBusy → msgType заповнено
    auto db = EcrJsonCodec::Parse(Bytes(
        R"({"method":"ServiceMessage","step":0,"params":{"msgType":"deviceBusy"},"error":false,"errorDescription":""})"));
    CHECK(db.valid && db.method == "ServiceMessage" && db.msgType == "deviceBusy",
          "Parse ServiceMessage → msgType=deviceBusy");

    // PeekMethod: легкий парс
    std::string m, mt;
    CHECK(EcrJsonCodec::PeekMethod(Bytes(R"({"method":"ServiceMessage","params":{"msgType":"identify"}})"), m, mt)
          && m == "ServiceMessage" && mt == "identify", "PeekMethod → method+msgType");

    // Parse невалідного JSON → valid=false (без винятку)
    CHECK(EcrJsonCodec::Parse(Bytes("{not json")).valid == false, "Parse невалідного → valid=false, без кидка");

    // Parse ВАЛІДНОГО JSON з неправильним ТИПОМ поля (method як число, step як рядок) → valid=false,
    // без винятку: .value<T>() кидав би type_error(302) попри allow_exceptions=false — не має пробити межу 1С.
    CHECK(EcrJsonCodec::Parse(Bytes(R"({"method":123,"step":"x"})")).valid == false,
          "Parse типово-неправильного → valid=false, без кидка");
    { std::string mm, mmt;
      CHECK(EcrJsonCodec::PeekMethod(Bytes(R"({"method":123})"), mm, mmt) == false,
            "PeekMethod типово-неправильного → false, без кидка"); }
}

// Н9 (#103): кадр із надмірною вкладеністю відкидається до побудови дерева й не валить процес.
static void TestDeepJsonFrame() {
    // Корінь і params - два рівні, решту добирають масиви всередині params.
    auto frame = [](std::size_t arrays) {
        return Bytes(R"({"method":"Purchase","step":0,"params":{"a":)" + std::string(arrays, '[') +
                     std::string(arrays, ']') + "}}");
    };
    const auto deep = frame(100000);
    std::string m, mt;
    CHECK(EcrJsonCodec::PeekMethod(deep, m, mt) == false, "Н9: PeekMethod кадру зі 100000 рівнів → false");
    std::fflush(stdout);   // падіння в Parse не має з'їсти вже надруковане
    CHECK(EcrJsonCodec::Parse(deep).valid == false, "Н9: Parse кадру зі 100000 рівнів → valid=false");

    const auto atLimit = frame(kEcrMaxJsonDepth - 2);
    CHECK(EcrJsonCodec::Parse(atLimit).valid, "Н9: Parse кадру рівно на межі вкладення → valid");
    CHECK(EcrJsonCodec::PeekMethod(atLimit, m, mt) && m == "Purchase",
          "Н9: PeekMethod кадру рівно на межі вкладення → method");

    const auto usual = Bytes(R"({"method":"Purchase","step":0,"params":{"responseCode":"0000"},"error":false,"errorDescription":""})");
    CHECK(EcrJsonCodec::Parse(usual).valid, "Н9: Parse звичайного кадру → valid");
    CHECK(EcrJsonCodec::PeekMethod(usual, m, mt) && m == "Purchase", "Н9: PeekMethod звичайного кадру → method");
}

static void TestEcrClassifier() {
    EcrPrivatJsonClassifier clf;
    auto purchaseReq = EcrJsonCodec::BuildRequest("Purchase", 0, {{"amount","1.00"}});
    auto identifyReq = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType","identify"}});
    auto correctReq  = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType","correctTransaction"},{"amount","0.50"}});
    auto interruptReq= EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType","interrupt"}});
    auto statReq     = EcrJsonCodec::BuildRequest("ServiceMessage", 0, {{"msgType","getLastStatMsgCode"}});

    // Один іменований std::string: begin()/end() від ОДНОГО обʼєкта (пара тимчасових
    // std::string(s) давала б несумісні ітератори → UB/heap corruption).
    auto F = [](const char* s){ std::string t(s); return std::vector<uint8_t>(t.begin(), t.end()); };

    // 1) primary-відповідь: method збігається з primary
    { PendingView pv{ &purchaseReq, nullptr };
      auto c = clf.Classify(pv, F(R"({"method":"Purchase","step":0,"params":{},"error":false})"));
      CHECK(c.cls == FrameClass::PrimaryResponse, "Classify: Purchase-відповідь → PrimaryResponse"); }

    // 2) service-відповідь: identify під час identify
    { PendingView pv{ nullptr, &identifyReq };
      auto c = clf.Classify(pv, F(R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX"}})"));
      CHECK(c.cls == FrameClass::ServiceResponse, "Classify: identify-відповідь → ServiceResponse"); }

    // 3) correctionTransmitted — ВІДПОВІДЬ на correctTransaction (service), НЕ Unsolicited
    { PendingView pv{ &purchaseReq, &correctReq };
      auto c = clf.Classify(pv, F(R"({"method":"ServiceMessage","params":{"msgType":"correctionTransmitted"}})"));
      CHECK(c.cls == FrameClass::ServiceResponse, "Classify: correctionTransmitted → ServiceResponse"); }

    // 4) interruptTransmitted — відповідь на interrupt (service)
    { PendingView pv{ &purchaseReq, &interruptReq };
      auto c = clf.Classify(pv, F(R"({"method":"ServiceMessage","params":{"msgType":"interruptTransmitted"}})"));
      CHECK(c.cls == FrameClass::ServiceResponse, "Classify: interruptTransmitted → ServiceResponse"); }

    // 5) deviceBusy за наявного primary → RejectPrimary{Busy}
    { PendingView pv{ &purchaseReq, nullptr };
      auto c = clf.Classify(pv, F(R"({"method":"ServiceMessage","params":{"msgType":"deviceBusy"}})"));
      CHECK(c.cls == FrameClass::RejectPrimary && c.reason == RejectReason::Busy,
            "Classify: deviceBusy+primary → RejectPrimary/Busy"); }

    // 6) methodNotImplemented при ОБОХ pending → RejectBoth (кадр не називає метод)
    { PendingView pv{ &purchaseReq, &statReq };
      auto c = clf.Classify(pv, F(R"({"method":"ServiceMessage","params":{"msgType":"methodNotImplemented"}})"));
      CHECK(c.cls == FrameClass::RejectBoth && c.reason == RejectReason::Unsupported,
            "Classify: methodNotImplemented+обидва → RejectBoth/Unsupported"); }

    // 7) немає відповідного pending → Unsolicited
    { PendingView pv{ nullptr, nullptr };
      auto c = clf.Classify(pv, F(R"({"method":"ServiceMessage","params":{"msgType":"deviceBusy"}})"));
      CHECK(c.cls == FrameClass::Unsolicited, "Classify: deviceBusy без primary → Unsolicited"); }
}

static void TestEmulatorPing() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&) {
        return R"({"method":"PingDevice","step":0,"params":{"code":"00","responseCode":"0000"},"error":false,"errorDescription":""})";
    });
    CHECK(emu.Start(), "Emulator: стартував на ефемерному порту");

    DeviceSession session(std::make_unique<TransportTCP>("127.0.0.1", emu.Port()),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EcrPrivatJsonClassifier>());
    CHECK(session.Start(), "Emulator: DeviceSession підключився");

    auto req = EcrJsonCodec::BuildRequest("PingDevice", 0, nullptr);
    // хендшейк-кадр має провідний 0x00
    RequestResult r = session.RequestPrimary(req, 3000, FrameOptions{/*leadingDelimiter=*/true});
    CHECK(r.status == RequestStatus::Response, "Emulator: PingDevice → Response");
    auto pr = EcrJsonCodec::Parse(r.frame);
    CHECK(pr.valid && pr.method == "PingDevice" && pr.params["responseCode"] == "0000",
          "Emulator: відповідь PingDevice розібрано, responseCode=0000");

    session.Stop();
    emu.Stop();
}

static void TestConnStringParse() {
    EcrConnParams p;
    CHECK(EcrPrivatJsonDriver::ParseConnString("tcp://192.168.0.10:2000", p)
          && p.kind == EcrConnParams::Kind::Tcp && p.host == "192.168.0.10" && p.tcpPort == 2000,
          "ParseConnString: tcp://host:port");
    EcrConnParams c;
    CHECK(EcrPrivatJsonDriver::ParseConnString("COM3:115200,8,N,1", c)
          && c.kind == EcrConnParams::Kind::Com && c.comPort == "COM3" && c.baud == 115200,
          "ParseConnString: COM3:115200,8,N,1");
    EcrConnParams bad;
    CHECK(EcrPrivatJsonDriver::ParseConnString("garbage", bad) == false, "ParseConnString: сміття → false");
}

static void TestConnectReferenceScheme() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&) {
        return R"({"method":"PingDevice","step":0,"params":{"code":"00","responseCode":"0000"},"error":false,"errorDescription":""})";
    });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& req) -> std::string {
        // Identify: відповідь із vendor/model
        if (req.contains("params") && req["params"].value("msgType","") == "identify")
            return R"({"method":"ServiceMessage","step":0,"params":{"msgType":"identify","result":"OK","vendor":"PAX","model":"s800"},"error":false,"errorDescription":""})";
        return "";
    });
    CHECK(emu.Start(), "Connect: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())),
          "Connect: еталонна схема (Ping+dc→Identify+dc→постійний конект) → true");
    CHECK(drv.IsConnected(), "Connect: постійна сесія на зв'язку");
    CHECK(drv.Vendor() == "PAX" && drv.Model() == "s800", "Connect: збережено vendor/model з Identify");

    drv.Disconnect();
    CHECK(!drv.IsConnected(), "Disconnect: сесію закрито");
    emu.Stop();
}

static void TestJobEngine() {
    JobEngine eng;
    CHECK(eng.State() == JobState::Idle, "JobEngine: стартовий стан Idle");

    std::atomic<bool> release{false};
    bool started = eng.Start([&]() -> ResultEnvelope {
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return ResultEnvelope::Ok({{"done", true}});
    });
    CHECK(started && eng.State() == JobState::Running, "JobEngine: Start → Running");
    CHECK(eng.Start([]{ return ResultEnvelope::Ok(); }) == false, "JobEngine: повторний Start під час Running → false");

    eng.RequestCancel();
    CHECK(eng.CancelRequested(), "JobEngine: RequestCancel виставляє прапорець");

    release.store(true);
    eng.Join();
    CHECK(eng.State() == JobState::Done, "JobEngine: після завершення op → Done");
    ResultEnvelope out;
    CHECK(eng.TryGetResult(out) && out.ok && out.payload["done"] == true, "JobEngine: результат op збережено");

    // op кидає → Error
    JobEngine eng2;
    eng2.Start([]() -> ResultEnvelope { throw std::runtime_error("boom"); });
    eng2.Join();
    CHECK(eng2.State() == JobState::Error, "JobEngine: виняток у op → Error");
}

// Два викликачі Start (OnPending і dispatcher-хук) на завершеному джобі.
// Без startMutex_ обидва пройдуть перевірку стану, обидва зроблять join того самого
// потоку й присвоєння joinable-потоку -> std::terminate (ecrprivatjson.md §6.1).
static void TestJobEngineStartRace() {
    for (int iter = 0; iter < 100; ++iter) {
        JobEngine eng;
        eng.Start([]{ return ResultEnvelope::Ok(); });
        eng.Join();                      // джоб завершений; Join() уже приєднав worker_
        eng.ResetToIdle();
        // Гонка, яку ловить цей сценарій: обидва потоки проходять перевірку стану під m_,
        // обидва доходять до worker_ = std::thread(...) — присвоєння в уже-joinable потік
        // (другий переможець) дає std::terminate. Подвійний join покриває сценарій нижче.

        std::atomic<int> wins{ 0 };
        std::atomic<bool> go{ false };
        // release тримає worker переможця в Running, доки ОБИДВА racer-и не віддали вердикт:
        // Start() лишає легітимний повторний запуск із Done (не лише з Idle/Error), тож
        // миттєвий op ([]{ return Ok(); }) міг би завершитись і перевести стан назад у Done
        // ще ДО виклику Start() другим потоком - другий Start() тоді теж чесно повернув би
        // true (це не гонка double-join, а звичайний послідовний рестарт) і wins==2 без
        // жодного terminate. Блокуючи op до release, тримаємо стан Running на весь час
        // виконання racer-ів - програвший гарантовано бачить Running і отримує false.
        std::atomic<bool> release{ false };
        auto racer = [&]{
            while (!go.load()) std::this_thread::yield();
            if (eng.Start([&release]{
                    while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    return ResultEnvelope::Ok();
                })) wins.fetch_add(1);
        };
        std::thread t1(racer), t2(racer);
        go.store(true);
        t1.join(); t2.join();
        release.store(true);   // обидва вердикти вже є - дозволити worker-у завершитись
        eng.Join();
        if (wins.load() != 1) {
            CHECK(false, "JobEngineStartRace: рівно один Start повернув true");
            return;
        }
    }
    CHECK(true, "JobEngineStartRace: 100 ітерацій, рівно один переможець, без terminate");

    // Другий сценарій - БЕЗ попереднього Join: worker_ завершеного джоба лишається joinable,
    // тож без startMutex_ обидва потоки роблять join(worker_) того самого потоку (теж terminate).
    for (int iter = 0; iter < 100; ++iter) {
        JobEngine eng;
        eng.Start([]{ return ResultEnvelope::Ok(); });
        while (eng.State() == JobState::Running) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        eng.ResetToIdle();               // Done -> Idle, worker_ НЕ приєднано

        std::atomic<int> wins{ 0 };
        std::atomic<bool> go{ false };
        // Той самий прийом, що в першому сценарії вище: блокуємо op переможця до вердикту
        // ОБОХ racer-ів, інакше миттєвий op дав би легітимний послідовний рестарт (Done -> Running)
        // і wins==2 без жодної реальної гонки-помилки.
        std::atomic<bool> release{ false };
        auto racer = [&]{
            while (!go.load()) std::this_thread::yield();
            if (eng.Start([&release]{
                    while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    return ResultEnvelope::Ok();
                })) wins.fetch_add(1);
        };
        std::thread t1(racer), t2(racer);
        go.store(true);
        t1.join(); t2.join();
        release.store(true);
        eng.Join();
        if (wins.load() != 1) {
            CHECK(false, "JobEngineStartRace: без Join - рівно один Start повернув true");
            return;
        }
    }
    CHECK(true, "JobEngineStartRace: 100 ітерацій без попереднього Join, без подвійного join");
}

// Спільний стан емулятора для сценаріїв життєвого циклу: лічильники й керований статус.
struct EmuBase {
    std::atomic<int> pings{ 0 };
    std::atomic<int> purchases{ 0 };
    std::atomic<int> receipts{ 0 };
    std::atomic<int> statusCode{ 0 };   // що віддавати на getLastStatMsgCode
    std::atomic<bool> silentPing{ false };
    std::atomic<int> statusPolls{ 0 };   // скільки разів питали getLastStatMsgCode
};

static void BaseHandlers(TerminalEmulator& emu, EmuBase& st) {
    emu.OnRequest("PingDevice", [&st](const nlohmann::json&) -> std::string {
        st.pings.fetch_add(1);
        if (st.silentPing.load()) return "";      // монополія: термінал тримає стару сесію
        return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})";
    });
    emu.OnRequest("ServiceMessage", [&st](const nlohmann::json& q) -> std::string {
        const auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") {
            st.statusPolls.fetch_add(1);
            return std::string(R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":")")
                 + std::to_string(st.statusCode.load()) + R"("},"error":false})";
        }
        return "";
    });
    emu.OnRequest("GetReceiptInfo", [&st](const nlohmann::json&) {
        st.receipts.fetch_add(1);
        return R"({"method":"GetReceiptInfo","params":{"responseCode":"0000","invoiceNumber":"77","rrn":"555000111","amount":"100.51","txnType":"1"},"error":false})";
    });
}

// Дочекатися умови (мс) - щоб тести не спали фіксовано.
template <class F>
static bool WaitFor(F cond, int timeoutMs = 15000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}

// Безпечний доступ до payload.outcome (діагностованість гейта нової оплати).
// Прямий OutcomeObj(env).value(...) на конверті БЕЗ ключа "outcome" кидає
// nlohmann::json::type_error 306, і main() його не ловить: процес падає ДО того, як
// CHECK надрукує [FAIL] з іменем перевірки. Тобто регресія, що прибирає ключ, у гейті
// виглядає як краш із порожнім виводом замість читаного «яка саме перевірка не пройшла».
// Порожній об'єкт тут дає дефолтні значення у .value(), тож CHECK падає нормально.
static nlohmann::json OutcomeObj(const ResultEnvelope& env) {
    return (env.payload.is_object() && env.payload.contains("outcome") &&
            env.payload["outcome"].is_object())
               ? env.payload["outcome"] : nlohmann::json::object();
}

// Знімок долі як JSON-об'єкт outcome.
static nlohmann::json OutcomeOf(EcrPrivatJsonDriver& drv) {
    return OutcomeObj(drv.InquireLastOutcome());
}

// Після реконекту Ready дає лише протокольний Ping, а не відкритий сокет.
static void TestPingAfterReconnect() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    CHECK(emu.Start(), "PingReconnect: емулятор стартував");

    EcrPrivatJsonDriver drv;
    std::mutex evMutex; std::vector<std::string> states;
    drv.SetEventHandler([&](const std::string& ev, const std::string& data) {
        if (ev != "connection") return;
        auto j = nlohmann::json::parse(data, nullptr, false);
        if (j.is_discarded()) return;
        std::lock_guard<std::mutex> lk(evMutex);
        states.push_back(j.value("state", std::string{}));
    });
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "PingReconnect: Connect");
    const int pingsAfterConnect = st.pings.load();

    emu.DropConnection();
    CHECK(WaitFor([&]{ return !drv.IsReady(); }), "PingReconnect: після обриву Подключен=Ложь");
    CHECK(WaitFor([&]{ return drv.IsReady(); }), "PingReconnect: після Ping зв'язок знову Ready");
    CHECK(st.pings.load() == pingsAfterConnect + 1,
          "PingReconnect: рівно один PingDevice на новому з'єднанні");

    drv.Disconnect();
    std::lock_guard<std::mutex> lk(evMutex);
    // ready(Connect) -> connecting(dropped) -> ready(Ping) -> disconnected(closed)
    CHECK(states.size() >= 4 && states[0] == "ready" && states[1] == "connecting" &&
          states[2] == "ready" && states.back() == "disconnected",
          "PingReconnect: послідовність подій connection правильна");
    emu.Stop();
}

// Silence монополії - Подключен=Ложь весь час, операції відбиваються 18, Ping повторюється.
static void TestSilenceAfterReconnect() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [&st](const nlohmann::json&) {
        st.purchases.fetch_add(1);
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"1"},"error":false})";
    });
    CHECK(emu.Start(), "Silence: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "Silence: Connect");

    st.silentPing.store(true);       // термінал ще вважає стару сесію живою
    const int pingsBefore = st.pings.load();
    const int purchasesBefore = st.purchases.load();
    emu.DropConnection();
    CHECK(WaitFor([&]{ return !drv.IsReady(); }), "Silence: Ready знято");
    // ⚠️ Між обривом і Purchase() недостатньо лише очікування !IsReady() (~20 мс): DeviceSession-супервізор
    // (ReconnectLoop, DeviceSession.cpp) робить БЕЗУМОВНИЙ backoff-сон
    // (cfg.reconnectDelayMs=1000 мс, DeviceSession.h:37) ПЕРЕД самою першою спробою Close->Open —
    // це не ретрай після невдачі, а затримка перед першою спробою. У момент виклику Purchase()
    // сокет фізично ще закритий (IsConnected()=false), тож RefuseByLink віддав би
    // NOT_CONNECTED замість RECONNECTING - тест перевіряв би не той стан. Той самий механізм,
    // що вже врахований у TestThreeStatesThreeCodes (сценарій в) - тут застосовано той самий
    // рецепт: дочекатися реального перепідключення сокета, тоді перевіряти RECONNECTING.
    // Доказ стану - ПАРА предикатів (testing-rules.md, правило 2): один лише !IsReady() правдивий і в
    // Connecting, і в Disconnected - для Connecting потрібні ОБИДВА: IsConnected()==true
    // (сокет перепідключився) і !IsReady() (термінал мовчить, монополія).
    for (int i = 0; i < 1000 && !drv.IsConnected(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(drv.IsConnected() && !drv.IsReady(),
          "Silence: сокет перепідключився, Ready лишається false (Connecting)");

    ResultEnvelope p = drv.Purchase("10.00");
    CHECK(!p.ok && p.code == "RECONNECTING", "Silence: операція під silence -> RECONNECTING");
    CHECK(st.purchases.load() == purchasesBefore, "Silence: Purchase на дріт не пішов");

    CHECK(WaitFor([&]{ return st.pings.load() >= pingsBefore + 2; }, 20000),
          "Silence: Ping повторюється з backoff (>=2 спроби)");
    st.silentPing.store(false);      // термінал відпустив стару сесію
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "Silence: після першої відповіді -> Ready");
    drv.Disconnect();
    emu.Stop();
}

// DeviceBusy на Ping = «живий, зайнятий нашою операцією» -> теж Ready.
static void TestPingBusyIsReady() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    // Перший Ping після реконекту отримує deviceBusy (термінал веде операцію).
    emu.OnRequest("PingDevice", [&st](const nlohmann::json&) -> std::string {
        const int n = st.pings.fetch_add(1);
        if (n >= 1) return R"({"method":"ServiceMessage","params":{"msgType":"deviceBusy"},"error":false})";
        return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})";
    });
    CHECK(emu.Start(), "PingBusy: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "PingBusy: Connect");
    emu.DropConnection();
    CHECK(WaitFor([&]{ return !drv.IsReady(); }), "PingBusy: Ready знято після обриву");
    CHECK(WaitFor([&]{ return drv.IsReady(); }), "PingBusy: deviceBusy на Ping -> Ready (живий, зайнятий)");
    drv.Disconnect();
    emu.Stop();
}

// Хендшейк Connect() приймає deviceBusy нарівні з Response - те саме рішення, що в EnsureReady
// Сценарій оператора: каса дістала код 17, касир тисне
// Отключить/Подключить, поки термінал ще тримає нерозв'язану транзакцію. EnsureReady такий
// стан приймав («живий, зайнятий»), а Connect - ні, і ручне перепідключення провалювалось
// цілком, хоча автоматичний реконект той самий стан проходив.
static void TestConnectAcceptsBusyHandshake() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("PingDevice", [&st](const nlohmann::json&) -> std::string {
        st.pings.fetch_add(1);
        return R"({"method":"ServiceMessage","params":{"msgType":"deviceBusy"},"error":false})";
    });
    CHECK(emu.Start(), "ConnectBusy: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())),
          "ConnectBusy: deviceBusy на хендшейк-Ping -> Connect успішний");
    CHECK(st.pings.load() >= 1, "ConnectBusy: хендшейк-Ping справді пішов");
    CHECK(drv.IsConnected(), "ConnectBusy: постійна сесія відкрита");
    drv.Disconnect();
    emu.Stop();
}

// Ready з мертвої епохи не записується - інакше прапорець завис би на мертвому сокеті.
//
// ⚠️ Предикат «немає двох ready підряд» не годиться: він істинний і З дефектом епохи, і без
// нього - із дефектом Ready на мертвому сокеті просто ЗАСТРЯГАЄ (жодного НОВОГО ready взагалі
// не буде, up=true побачить needReady==false і Ping на новому сокеті не зробить), тому «двох
// підряд» і не траплялось: такий предикат не розрізняв би нічого.
//
// Правильний предикат: після обриву Ready настає ЛИШЕ ПІСЛЯ НОВОГО Ping НА НОВОМУ сокеті -
// емулятор бачить >= 2 PingDevice, і фінальний ready іде СТРОГО після другого. Перший Ping отримує
// відповідь і одразу вмирає (DropAfterNextResponse) - якщо Ready застряг би одразу після нього
// (дефект епохи), другого Ping ніколи не буде, і ready лишиться "після першого" назавжди.
//
// Це переплетення двох потоків - джоб (пише Ready) і хук (пише Connecting) - тест НЕ контролює:
// обидва порядки легальні. У порядку «джоб першим» обидва (старий і новий код) поводяться
// однаково (короткий ready перед connecting, епоха коректно росте на виході з Ready - це НІКОЛИ
// не було дефектом). Дефект проявляється ЛИШЕ в порядку «хук першим»: Connecting->Connecting
// без інкременту епохи дає застряглий Ready. Тому негативна верифікація тут ІМОВІРНІСНА;
// детермінований варіант - TestLinkEpochStaleReadyDeterministic (шов SetBeforeReadyHookForTest).
static void TestLinkEpochRejectsStaleReady() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    CHECK(emu.Start(), "LinkEpoch: емулятор стартував");

    EcrPrivatJsonDriver drv;
    std::mutex evMutex; std::vector<std::string> states;
    drv.SetEventHandler([&](const std::string& ev, const std::string& data) {
        if (ev != "connection") return;
        auto j = nlohmann::json::parse(data, nullptr, false);
        if (j.is_discarded()) return;
        std::lock_guard<std::mutex> lk(evMutex);
        states.push_back(j.value("state", std::string{}));
    });
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "LinkEpoch: Connect");
    const int pingsAfterConnect = st.pings.load();

    emu.DropAfterNextResponse();   // відповість на Ping реконекту й одразу зникне
    emu.DropConnection();
    CHECK(WaitFor([&]{ return !drv.IsReady(); }), "LinkEpoch: Ready знято після першого обриву");
    // Другий обрив стався одразу після відповіді на Ping: Ready з тієї епохи має бути відкинутий,
    // а зв'язок відновитись лише наступним Ping - на живому сокеті.
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "LinkEpoch: зрештою Ready на живому сокеті");
    // Новий предикат: фінальний ready настав СТРОГО після ДРУГОГО PingDevice (перший на живому
    // з'єднанні відповів і одразу зник разом із DropAfterNextResponse), не одразу після першого.
    // Якщо Ready застряг на мертвому сокеті одразу після першого - саме той дефект, що ловить ця
    // перевірка (гонка «хук пише Connecting раніше за джоб Ready» - не в кожному прогоні).
    CHECK(st.pings.load() >= pingsAfterConnect + 2,
          "LinkEpoch: фінальний ready настав після ДРУГОГО PingDevice, не першого (мертвий сокет)");

    // Інваріант - те, що ГАРАНТУЄ серіалізація linkEmitMutex_ (ecrprivatjson.md §6.1): порядок
    // подій connection = порядок переходів, тож стан ОСТАННЬОЇ отриманої події відповідає
    // ПОТОЧНОМУ стану - інверсія журналу (ready останнім при фактичному Connecting) неможлива.
    // Негативна верифікація (без linkEmitMutex_) - імовірнісна.
    {
        std::lock_guard<std::mutex> lk(evMutex);
        CHECK(!states.empty() && ((states.back() == "ready") == drv.IsReady()),
              "LinkEpoch: стан останньої події connection відповідає IsReady() (без інверсії журналу)");
    }

    drv.Disconnect();
    emu.Stop();
}

// Епоха зв'язку, ДЕТЕРМІНОВАНО (шов SetBeforeReadyHookForTest).
//
// TestLinkEpochRejectsStaleReady ловить дефект епохи лише в переплетенні потоків «хук пише
// Connecting РАНІШЕ за джоб Ready» - це один із ДВОХ легальних порядків, тест його не контролює
// (негативна верифікація дефекту давала лише частину червоних прогонів). Тут переплетення
// ПРИМУШУЄМО хуком: SetBeforeReadyHookForTest кличеться в EnsureReady МІЖ отриманням Response на
// Ping і SetLinkState(Ready, "", epoch) - точнісінько у вікні, де код без інкременту епохи
// на транзиції Connecting->Connecting пропустив би застарілий Ready.
static void TestLinkEpochStaleReadyDeterministic() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    CHECK(emu.Start(), "LinkEpochBis: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "LinkEpochBis: Connect");

    // Перший обрив: Ready -> Connecting. Ця транзиція НІКОЛИ не була дефектною (епоха коректно
    // росте на виході з Ready і в старій, і в новій редакції) - вона лише готує стан Connecting,
    // з якого стартує дефектна ДРУГА транзиція нижче.
    emu.DropConnection();
    CHECK(WaitFor([&]{ return !drv.IsReady(); }), "LinkEpochBis: Ready знято після першого обриву");

    // Хук: точно в момент, коли відновлювальний Ping ЩОЙНО отримав відповідь (стан УСЕ ЩЕ
    // Connecting - SetLinkState(Ready, epoch) іще не викликано), тест сам рве з'єднання ЗНОВУ.
    // Це друга, дефектна транзиція: Connecting -> Connecting (стан не змінюється, подія не
    // емітується - тому спостерігати її напряму через events нічим, лише через побічний ефект
    // на epoch).
    //
    // ⚠️ Чекаємо ЗМІНИ drv.LinkEpoch() - ТОГО САМОГО значення, яке guard у SetLinkState
    // звіряє - а НЕ !drv.IsConnected() (інакше в детермінізмі лишається щілина).
    // IsConnected() відбиває СИНХРОННИЙ стан DeviceSession (reader-потік), тоді як виклик
    // нашого хука стану (а отже й ++linkEpoch_ у SetLinkState(Connecting)) лише СТАВИТЬСЯ
    // в чергу й виконується АСИНХРОННО на dispatcher-потоці. Запас у 3-4 порядки практично
    // робив стару синхронізацію надійною, але формальної гарантії не давав - синхронізація
    // МАЄ бути на тому самому значенні, яке перевіряє код під тестом.
    const std::uint64_t epochBeforeSecondDrop = drv.LinkEpoch();
    std::atomic<bool> hookFired{ false };
    drv.SetBeforeReadyHookForTest([&]{
        hookFired.store(true);
        emu.DropConnection();
        for (int i = 0; i < 250 && drv.LinkEpoch() == epochBeforeSecondDrop; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    });

    CHECK(WaitFor([&]{ return hookFired.load(); }, 20000), "LinkEpochBis: хук спрацював (Ping отримав відповідь)");
    // Хук (виконаний синхронно на потоці джоба) уже дочекався зміни епохи ВСЕРЕДИНІ себе -
    // до цього моменту (виходу з EnsureReady, що йде одразу після виклику хука) вона гарантовано
    // інша, без жодного вікна гонки.
    CHECK(drv.LinkEpoch() != epochBeforeSecondDrop,
          "LinkEpochBis: епоха з'єднання просунулась (друга транзиція зареєстрована)");
    // Ключова перевірка: одразу після виходу з ЦЬОГО циклу EnsureReady, Ready НЕ повинен
    // бути записаний зі старою (знятою ДО хука) епохою - guard має її відкинути. Це дефект
    // епохи, зловлений детерміновано: без інкременту епоха не зрушила б, і Ready записався б
    // на вже мертвому сокеті.
    CHECK(!drv.IsReady(), "LinkEpochBis: Ready НЕ записано зі старою епохою (дефекту епохи немає)");

    // Зрештою (після реального реконекту й НОВОГО Ping на НОВОМУ сокеті) зв'язок відновлюється.
    drv.SetBeforeReadyHookForTest(nullptr);   // прибрати хук - далі звичайний потік без утручань
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "LinkEpochBis: зрештою Ready на живому сокеті");

    drv.Disconnect();
    emu.Stop();
}

// SendFailed при ЖИВОМУ з'єднанні - з'ясування одразу, факти в тому ж виклику.
// Шов ламає рівно відправку Purchase (кодом, що НЕ закриває сокет), тож реконекту не буде
// й хук стану ніколи б не спрацював - саме цей шлях і перевіряємо.
static void TestSendFailedResolvesInline() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [&st](const nlohmann::json&) {
        st.purchases.fetch_add(1);
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"1"},"error":false})";
    });
    CHECK(emu.Start(), "SendFailed: емулятор стартував");

    EcrPrivatJsonDriver drv;
    std::atomic<bool> breakPurchase{ false };
    drv.SetTransportFactoryForTest([&breakPurchase](const EcrConnParams& p) -> std::unique_ptr<ITransport> {
        auto t = std::make_unique<TransportTCP>(p.host, p.tcpPort);
        t->SetSendFunctionForTest([&breakPurchase](SOCKET s, const char* buf, int len) -> int {
            const std::string data(buf, static_cast<std::size_t>(len));
            if (breakPurchase.load() && data.find("\"Purchase\"") != std::string::npos) {
                // WSAENOBUFS, а НЕ CONNRESET/ABORTED: Send має провалитись БЕЗ закриття сокета.
                WSASetLastError(WSAENOBUFS);
                return -1;
            }
            return ::send(s, buf, len, 0);
        });
        return t;
    });
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "SendFailed: Connect");

    breakPurchase.store(true);
    ResultEnvelope env = drv.Purchase("100.51");
    breakPurchase.store(false);

    CHECK(!env.ok && env.code == "UNKNOWN_OUTCOME", "SendFailed: операція -> код 17");
    const auto oc = OutcomeObj(env);
    CHECK(oc.value("reason", std::string{}) == "SEND_FAILED", "SendFailed: reason=SEND_FAILED");
    CHECK(oc.value("state", std::string{}) == "resolved", "SendFailed: знімок з'явився в тому ж виклику");
    CHECK(oc.value("channelConnected", false) == true, "SendFailed: channelConnected=true (сокет живий)");
    CHECK(oc["facts"].is_object() && oc["facts"].value("rrn", std::string{}) == "555000111",
          "SendFailed: факти чека у знімку");
    CHECK(st.purchases.load() == 0, "SendFailed: Purchase на термінал не дійшов");
    drv.Disconnect();
    emu.Stop();
}

// Термінал не звільнився до ліміту - чесний TERMINAL_BUSY, канал усе одно відкрито.
static void TestTerminalBusyUntilLimit() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);                     // «виконується» - і так завжди
    emu.OnRequest("Purchase", [](const nlohmann::json&) -> std::string { return ""; });   // мовчить -> Timeout
    emu.OnRequest("Audit", [](const nlohmann::json&) {
        return R"({"method":"Audit","params":{"responseCode":"0000","receipt":"X"},"error":false})";
    });
    CHECK(emu.Start(), "TerminalBusy: емулятор стартував");

    EcrPrivatJsonDriver drv;
    drv.SetOutcomeTimingForTest(/*idleWaitMs=*/2000, /*syncWaitMs=*/8000);
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "TerminalBusy: Connect");

    ResultEnvelope env = drv.Execute("Purchase",
        nlohmann::json{{"amount","100.51"},{"discount",""},{"merchantId","0"},{"facepay","false"}}, 1500);
    CHECK(!env.ok && env.code == "UNKNOWN_OUTCOME", "TerminalBusy: операція -> код 17");
    CHECK(OutcomeObj(env).value("reason", std::string{}) == "TIMEOUT", "TerminalBusy: reason=TIMEOUT");

    // Знімок читаємо ОКРЕМО, а не з env: Timeout ставить desync, тож за повним критерієм (ecrprivatjson.md §6.7)
    // синхронного очікування немає - 17 повертається негайно, а з'ясування йде після реконекту
    // (крок 0 Ping -> крок 1 полінг). Ліміт спокою скорочено швом до 2 с.
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }, 30000),
          "TerminalBusy: знімок зроблено після реконекту");
    const auto oc = OutcomeOf(drv);
    CHECK(oc.value("terminalIdle", true) == false, "TerminalBusy: terminalIdle=false");
    CHECK(oc.value("factsCode", std::string{}) == "TERMINAL_BUSY", "TerminalBusy: factsCode=TERMINAL_BUSY");
    CHECK(oc["facts"].is_object() && oc["facts"].empty(), "TerminalBusy: фактів чека немає");
    CHECK(st.receipts.load() == 0, "TerminalBusy: GetReceiptInfo не питали (термінал зайнятий)");

    // Канал відкрито попри те, що спокою не дочекались: інакше desync не зняв би ніхто.
    ResultEnvelope a = drv.Audit("0");
    CHECK(a.code != "DESYNC", "TerminalBusy: після ліміту сесія не лишилась у desync");
    drv.Disconnect();
    emu.Stop();
}

// Самозцілення - намір є, джоба немає, зв'язок живий; InquireLastOutcome запускає роботу.
static void TestSelfHealingFromInquire() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    CHECK(emu.Start(), "SelfHeal: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "SelfHeal: Connect");

    // Вікно (ecrprivatjson.md §6.6): намір без старту джоба (шов) - Pending, з якого нікому вийти.
    drv.MarkPendingForTest("Purchase", "100.51", "TIMEOUT");
    CHECK(OutcomeOf(drv).value("state", std::string{}) != "none", "SelfHeal: намір зафіксовано");

    ResultEnvelope snap = drv.InquireLastOutcome();   // має САМ стартувати відновлення
    CHECK(!snap.ok && snap.code == "UNKNOWN_OUTCOME", "SelfHeal: InquireLastOutcome -> конверт 17");
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }),
          "SelfHeal: джоб стартував сам і довів справу до resolved");
    CHECK(st.receipts.load() >= 1, "SelfHeal: чек справді запитано");
    drv.Disconnect();
    emu.Stop();
}

// Джоб відновлення з'ясовує НАМІР, ЩО ІСНУЄ НА МОМЕНТ ГОТОВНОСТІ. Гонка: обрив посеред оплати -> RAII-join поллера забирає до ~3.5 с ->
// супервізор устигає реконектитись раніше, і хук up=true стартує джоб ЩЕ ДО OnPending. Джоб
// стартує з поколінням 0 (наміру ще немає); потік операції фіксує намір поколінням 1, а його
// EnsureRecoveryRunning() повертає false - джоб уже йде. Джоб, що звіряв би покоління,
// ЗАХОПЛЕНЕ НА СТАРТІ, бачив би 1 != 0 і виходив Ok(): Pending лишався без виконавця, і каса
// діставала 17 зі state:"pending" замість готового знімка.
//
// Відтворюємо ДЕТЕРМІНОВАНО, без гонки потоків: хук SetBeforeReadyHookForTest виконується
// СИНХРОННО на потоці джоба МІЖ відповіддю на Ping і SetLinkState(Ready) - тобто гарантовано
// ПІСЛЯ старту джоба й ДО того, як той читає намір. Саме там і фіксуємо намір швом
// MarkPendingForTest (він НЕ стартує джоба - як і реальний OnPending, чий
// EnsureRecoveryRunning у цій гонці впирається в «джоб уже йде»).
static void TestRecoveryJobTakesCurrentIntent() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    CHECK(emu.Start(), "FreshIntent: емулятор стартував");

    EcrPrivatJsonDriver drv;
    drv.SetOutcomeTimingForTest(/*idleWaitMs=*/2000, /*syncWaitMs=*/2000);
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "FreshIntent: Connect");

    std::atomic<bool> marked{ false };
    drv.SetBeforeReadyHookForTest([&]{
        if (marked.exchange(true)) return;          // рівно один раз
        drv.MarkPendingForTest("Purchase", "100.51", "TIMEOUT");
    });

    const int receiptsBefore = st.receipts.load();
    emu.DropConnection();          // -> Connecting -> реконект -> хук up=true стартує джоб БЕЗ наміру
    CHECK(WaitFor([&]{ return marked.load(); }, 20000),
          "FreshIntent: джоб стартував без наміру й дійшов до готовності");

    // Ключова перевірка. Чек у цьому тесті запитує ЛИШЕ CaptureOutcome (інших викликів немає),
    // тож лічильник емулятора - прямий доказ, що джоб узявся за СВІЖИЙ намір. Спостерігаємо
    // саме його, а не InquireLastOutcome: той САМ запускає самозцілення (TestSelfHealingFromInquire) і замаскував би
    // дефект. Якщо джоб виходить Ok(), лічильник не рухається - CHECK падає.
    CHECK(WaitFor([&]{ return st.receipts.load() >= receiptsBefore + 1; }, 20000),
          "FreshIntent: джоб з'ясував долю свіжого наміру (чек запитано)");
    drv.SetBeforeReadyHookForTest(nullptr);
    // Лічильник росте ДО відправки чека, тож драйвер міг його ще не дістати. Чек один: самозцілення з Inquire не спрацювало.
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; })
              && st.receipts.load() == receiptsBefore + 1, "FreshIntent: знімок готовий (resolved)");
    const auto oc = OutcomeOf(drv);
    CHECK(oc["facts"].is_object() && oc["facts"].value("rrn", std::string{}) == "555000111",
          "FreshIntent: у знімку факти чека");

    drv.Disconnect();
    emu.Stop();
}

// Отключить під backoff-сном джоба. Без SleepInterruptible Disconnect висів би на
// recoveryJob_.Join() до кінця інтервалу (до 15 с) - саме в центральному сценарії монополії.
//
// ⚠️ Тест мусить зловити джоб САМЕ У СНІ. Якщо кликати Отключить одразу після першого Ping,
// джоб стоїть у DeviceSession::DoRequest (cv_.wait_for на відповідь), і Stop() завершує його
// миттєво незалежно від SleepInterruptible - тест зеленів би й без фіксу. Тому Ping-таймаут
// скорочено швом, і Отключить кличеться, коли ДРУГИЙ Ping уже таймаутнув.
static void TestDisconnectInterruptsBackoff() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    CHECK(emu.Start(), "DisconnectBackoff: емулятор стартував");

    constexpr int kPingMs = 200;
    EcrPrivatJsonDriver drv;
    drv.SetOutcomeTimingForTest(/*idleWaitMs=*/2000, /*syncWaitMs=*/2000, /*pingTimeoutMs=*/kPingMs);
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "DisconnectBackoff: Connect");

    st.silentPing.store(true);                       // термінал мовчить -> кожен Ping таймаутить
    const int pingsBefore = st.pings.load();
    emu.DropConnection();
    // pings >= 2: перший Ping таймаутнув (200 мс), джоб проспав backoff, відправив другий.
    // ⚠️ Це НЕ друга ітерація ОДНОГО EnsureReady з backoff, подвоєним до 2000 мс, як
    // припускав план. Кожен Timeout Ping усередині EnsureReady сам по собі вмикає примусовий
    // реконект DeviceSession-супервізора (DoRequest виставляє reconnectRequested_=true на
    // БУДЬ-ЯКОМУ primary-таймауті, включно з нашим власним Ping - DeviceSession::DoRequest).
    // Цей реконект рве з'єднання ПОСЕРЕД сну першого виклику: умова циклу IsConnected()
    // провалюється, виклик виходить (EXIT loop-cond false), а наступний up=true від хука
    // стартує СВІЖИЙ EnsureReady із backoff, знову скинутим на kReconnectDelayMs=1000 мс.
    // Тому й другий Ping - це перша ітерація ДРУГОГО виклику, а не друга ітерація першого.
    CHECK(WaitFor([&]{ return st.pings.load() >= pingsBefore + 2; }, 20000),
          "DisconnectBackoff: джоб зробив другий Ping (перший цикл backoff пройдено)");
    // Даємо другому Ping таймаутнути - після цього джоб (свіжий виклик EnsureReady, backoff=1000)
    // щойно увійшов у сон і перебуватиме в ньому ще ~1000 мс, коли ми покличемо Отключить нижче.
    std::this_thread::sleep_for(std::chrono::milliseconds(kPingMs + 50));

    const auto t0 = std::chrono::steady_clock::now();
    drv.Disconnect();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count();
    // Поріг 300 мс, а не 1000: Отключить кличеться приблизно на 60-й мс свіжого
    // 1000-мілісекундного сну (див. коментар вище), тож БЕЗ SleepInterruptible лишається
    // чекати ще ~940 мс - це МЕНШЕ за 1000, і старий поріг тому не ловив дефект узагалі
    // (тест зеленів в обох станах). Виміряно емпірично (2026-09-14): з SleepInterruptible
    // elapsed~=38 мс, без нього (голий sleep_for) elapsed~=940 мс - восьмикратний запас
    // з обох боків порогу 300 мс.
    CHECK(elapsed < 300, "DisconnectBackoff: Отключить повернувся < 300 мс, не чекав backoff");
    emu.Stop();
}

// Обрив у польоті -> 17 негайно (pending, facts=null); після реконекту фоновий
// джоб дочікується спокою й робить знімок -> resolved, рівно одна подія outcome.
static void TestOutcomeAfterReconnect() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);                       // термінал іще веде операцію
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        emu.DropConnection();                      // прийняв оплату й зник
        return "";
    });
    CHECK(emu.Start(), "OutcomeReconnect: емулятор стартував");

    EcrPrivatJsonDriver drv;
    std::atomic<int> outcomeEvents{ 0 };
    drv.SetEventHandler([&](const std::string& ev, const std::string& data) {
        if (ev != "outcome") return;
        outcomeEvents.fetch_add(1);
        auto j = nlohmann::json::parse(data, nullptr, false);
        CHECK(!j.is_discarded() && j.contains("state") && !j.contains("code"),
              "Подія outcome несе сам знімок, без конверта ok/code");
    });
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "OutcomeReconnect: Connect");

    ResultEnvelope env = drv.Purchase("100.51");
    CHECK(!env.ok && env.code == "UNKNOWN_OUTCOME", "OutcomeReconnect(до реконекту): 17 повернуто до реконекту");
    {
        const auto oc = OutcomeObj(env);
        CHECK(oc.value("state", std::string{}) == "pending", "OutcomeReconnect(до реконекту): state=pending");
        CHECK(oc["facts"].is_null(), "OutcomeReconnect(до реконекту): facts=null, поки доля невідома");
        CHECK(oc.value("reason", std::string{}) == "DISCONNECTED", "OutcomeReconnect(до реконекту): reason=DISCONNECTED");
        CHECK(oc.value("channelConnected", true) == false, "OutcomeReconnect(до реконекту): channelConnected=false");
    }

    // Реконект -> Ping -> Ready -> полінг статусу. Відпускаємо термінал після кількох полінгів.
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "OutcomeReconnect(після реконекту): зв'язок відновлено Ping-ом");
    const int pollsAtReady = st.statusPolls.load();
    CHECK(WaitFor([&]{ return st.statusPolls.load() >= pollsAtReady + 2; }),
          "OutcomeReconnect(після реконекту): джоб полить статус");
    st.statusCode.store(0);                        // термінал звільнився

    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }),
          "OutcomeReconnect(після реконекту): знімок зроблено (resolved)");
    const auto oc = OutcomeOf(drv);
    CHECK(oc.value("terminalIdle", false) == true, "OutcomeReconnect(після реконекту): terminalIdle=true");
    CHECK(oc["facts"].is_object() && oc["facts"].value("rrn", std::string{}) == "555000111",
          "OutcomeReconnect(після реконекту): факти чека у знімку");
    CHECK(oc.value("generation", 0ull) == 1ull, "OutcomeReconnect(після реконекту): generation=1 (перше питання)");
    CHECK(outcomeEvents.load() == 1, "OutcomeReconnect(після реконекту): подія outcome рівно одна");
    drv.Disconnect();
    emu.Stop();
}

// Id каси проходить у знімок прозоро й забирається ОДНОРАЗОВО - друга операція
// без сеттера не має успадкувати чужий ключ (інакше 1С зшила б не ту транзакцію).
static void TestRequestIdIsOneShot() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        emu.DropConnection();
        return "";
    });
    CHECK(emu.Start(), "RequestId: емулятор стартував");

    EcrPrivatJsonDriver drv;
    const std::string conn = std::string("tcp://127.0.0.1:") + std::to_string(emu.Port());
    CHECK(drv.Connect(conn), "RequestId: Connect");

    drv.SetRequestId("abc-123", false);
    ResultEnvelope first = drv.Purchase("100.51");
    CHECK(first.code == "UNKNOWN_OUTCOME", "RequestId: перша оплата -> 17");
    CHECK(first.payload["outcome"]["intent"].value("requestId", std::string{}) == "abc-123",
          "RequestId: id каси у знімку операції");
    CHECK(OutcomeOf(drv)["intent"].value("requestId", std::string{}) == "abc-123",
          "RequestId: той самий id у ИсходПоследнейОперацииJSON");
    CHECK(OutcomeOf(drv)["intent"].value("amount", std::string{}) == "100.51",
          "RequestId: сума у знімку - рядком, як пішла на дріт");
    // linkState при живій сесії - НЕ "disconnected": саме цим 1С відрізняє «чекати» від
    // «кликати Подключить». Після обриву це "connecting" або вже "ready" (супервізор міг
    // устигнути), але не "disconnected" - сесію ніхто не закривав.
    {
        const std::string ls = OutcomeOf(drv).value("linkState", std::string{});
        CHECK(ls == "connecting" || ls == "ready",
              "RequestId: linkState при живій сесії - connecting або ready, не disconnected");
    }
    CHECK(!OutcomeOf(drv)["intent"].value("startedAt", std::string{}).empty(),
          "RequestId: startedAt заповнено (ISO 8601 UTC)");

    // Друга оплата БЕЗ сеттера: id має бути порожнім, а не успадкованим.
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "RequestId: реконект");
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }),
          "RequestId: перший знімок готовий (гейт знято)");
    ResultEnvelope second = drv.Purchase("55.00");
    CHECK(second.code == "UNKNOWN_OUTCOME", "RequestId: друга оплата теж обірвалась");
    CHECK(second.payload["outcome"]["intent"].value("requestId", std::string{}).empty(),
          "RequestId: без сеттера id порожній (одноразовість)");
    drv.Disconnect();
    emu.Stop();
}

// Отключить посеред Pending з активним джобом - без падінь і зависань; знімок переживає
// перепідключення (Connect НЕ скидає знімка: факти належать операції, не сесії).
static void TestDisconnectDuringPending() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);                       // джоб застрягне в полінгу
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        emu.DropConnection();
        return "";
    });
    CHECK(emu.Start(), "DisconnectPending: емулятор стартував");

    EcrPrivatJsonDriver drv;
    const std::string conn = std::string("tcp://127.0.0.1:") + std::to_string(emu.Port());
    CHECK(drv.Connect(conn), "DisconnectPending: Connect");
    ResultEnvelope env = drv.Purchase("100.51");
    CHECK(env.code == "UNKNOWN_OUTCOME", "DisconnectPending: 17 отримано");
    CHECK(WaitFor([&]{ return st.statusPolls.load() > 0 && drv.IsReady(); }, 20000),
          "DisconnectPending: джоб працює (Ready + полінг)");

    const auto beforeGen = OutcomeOf(drv).value("generation", 0ull);
    drv.Disconnect();                              // посеред роботи джоба
    CHECK(!drv.IsReady(), "DisconnectPending: після Отключить зв'язку немає");

    CHECK(drv.Connect(conn), "DisconnectPending: повторний Connect");
    const auto oc = OutcomeOf(drv);
    CHECK(oc.value("state", std::string{}) != "none" && oc.value("generation", 0ull) == beforeGen,
          "DisconnectPending: знімок долі переживає Отключить/Подключить");
    drv.Disconnect();
    emu.Stop();
}

// Повторний обрив УЖЕ під час з'ясування. Перший джоб виходить ABORTED саме через
// Disconnected від PollStatusOnce (покоління не мінялось, closing_ не ставився); після
// другого реконекту хук бачить Pending -> джоб знову з кроку 0. Знімок один.
static void TestSecondDropDuringCapture() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        emu.DropConnection();
        return "";
    });
    CHECK(emu.Start(), "SecondDrop: емулятор стартував");

    EcrPrivatJsonDriver drv;
    std::atomic<int> outcomeEvents{ 0 };
    drv.SetEventHandler([&](const std::string& ev, const std::string&) {
        if (ev == "outcome") outcomeEvents.fetch_add(1);
    });
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "SecondDrop: Connect");
    ResultEnvelope env = drv.Purchase("100.51");
    CHECK(env.code == "UNKNOWN_OUTCOME", "SecondDrop: 17 отримано (gen=1)");

    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "SecondDrop: перший реконект, Ready");
    const int polls = st.statusPolls.load();
    CHECK(WaitFor([&]{ return st.statusPolls.load() > polls; }), "SecondDrop: джоб полить статус");
    emu.DropConnection();                          // другий обрив ПОСЕРЕД з'ясування
    CHECK(WaitFor([&]{ return !drv.IsReady(); }), "SecondDrop: Ready знято вдруге");
    CHECK(OutcomeOf(drv).value("state", std::string{}) == "pending",
          "SecondDrop: намір лишився Pending (перший джоб вийшов без запису)");

    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "SecondDrop: другий реконект, Ready");
    st.statusCode.store(0);
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }),
          "SecondDrop: знімок зроблено після другого реконекту");
    CHECK(OutcomeOf(drv).value("generation", 0ull) == 1ull, "SecondDrop: покоління те саме (1)");
    CHECK(outcomeEvents.load() == 1, "SecondDrop: подія outcome одна, не дві");
    drv.Disconnect();
    emu.Stop();
}

// Stopped як тригер. Сесію зупиняє інший потік під час синхронної операції -
// FinishPendingLocked завершує запит статусом Stopped, а термінал МІГ устигнути.
static void TestStoppedIsTrigger() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [&st](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::seconds(5));    // «касир вводить пін»
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"5"},"error":false})";
    });
    CHECK(emu.Start(), "Stopped: емулятор стартував");

    EcrPrivatJsonDriver drv;
    const std::string conn = std::string("tcp://127.0.0.1:") + std::to_string(emu.Port());
    CHECK(drv.Connect(conn), "Stopped: Connect");

    std::thread stopper([&]{
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        drv.StopSessionForTest();
    });
    ResultEnvelope env = drv.Purchase("100.51");
    stopper.join();

    CHECK(!env.ok && env.code == "UNKNOWN_OUTCOME", "Stopped: операція -> код 17");
    CHECK(OutcomeObj(env).value("reason", std::string{}) == "STOPPED", "Stopped: reason=STOPPED");
    CHECK(OutcomeObj(env).value("state", std::string{}) == "pending", "Stopped: state=pending");

    // Ручний реконект із 1С (ecrprivatjson.md §6.6): Connect бачить Pending і запускає з'ясування сам.
    drv.Disconnect();
    CHECK(drv.Connect(conn), "Stopped: повторний Connect");
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }),
          "Stopped: після Connect джоб зробив знімок");
    drv.Disconnect();
    emu.Stop();
}

static void TestDriverPurchaseHappy() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","step":0,"params":{"responseCode":"0000"},"error":false,"errorDescription":""})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    emu.OnRequest("Purchase", [](const nlohmann::json&){
        return R"({"method":"Purchase","step":0,"params":{"responseCode":"0000","invoiceNumber":"42","rrn":"123"},"error":false,"errorDescription":""})";
    });
    emu.OnRequest("Refund", [](const nlohmann::json&){
        return R"({"method":"Refund","step":0,"params":{"responseCode":"1002"},"error":true,"errorDescription":"EMV Decline"})";
    });
    CHECK(emu.Start(), "DriverPurchase: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "DriverPurchase: Connect");

    auto pr = drv.Purchase("100.00");
    CHECK(pr.ok && pr.code == "OK" && pr.payload["invoiceNumber"] == "42",
          "Purchase happy → ok, code OK, invoiceNumber");

    auto rf = drv.Refund("50.00", "123");
    CHECK(!rf.ok && rf.code == "TERMINAL_ERROR" && rf.description == "EMV Decline",
          "Refund declined → !ok, code TERMINAL_ERROR (rc 1002), description");

    drv.Disconnect();
    emu.Stop();
}

// ---- Реальний термінал строгий до складу params (Newland N950) ----
// Перша оплата на реальному N950 → {"code":"1000","description":"Введіть discount"}:
// драйвер слав лише amount. Протокол §5.1.1: запит Purchase містить amount+discount+
// merchantId+facepay; §5.2.1: Refund — amount+discount+merchantId+rrn. subMerchant
// дозволено слати ЛИШЕ після реєстрації субмерчанта в банку — за замовчуванням
// поля НЕ має бути. Емулятор тут валідує запит так само строго, як термінал.
static void TestDriverStrictTerminalParams() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","step":0,"params":{"responseCode":"0000"},"error":false,"errorDescription":""})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"NEWLAND","model":"N950"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    // Строга перевірка як у прошивці N950: бракує поля → responseCode 1000.
    auto strict = [](const nlohmann::json& q, const char* method, bool needFacepay, bool needRrn) -> std::string {
        auto p = q.value("params", nlohmann::json::object());
        auto reject = [&](const std::string& what) {
            return std::string(R"({"method":")") + method +
                   R"(","step":0,"params":{"responseCode":"1000"},"error":true,"errorDescription":"Введіть )" + what + R"("})";
        };
        if (!p.contains("amount"))      return reject("amount");
        if (!p.contains("discount"))    return reject("discount");
        if (!p.contains("merchantId"))  return reject("merchantId");
        if (needFacepay && !p.contains("facepay")) return reject("facepay");
        if (needRrn && !p.contains("rrn"))         return reject("rrn");
        if (p.contains("subMerchant"))  return reject("subMerchant НЕ дозволено без реєстрації");
        return std::string(R"({"method":")") + method +
               R"(","step":0,"params":{"responseCode":"0000","invoiceNumber":"42"},"error":false,"errorDescription":""})";
    };
    emu.OnRequest("Purchase", [&](const nlohmann::json& q){ return strict(q, "Purchase", /*facepay*/true,  /*rrn*/false); });
    emu.OnRequest("Refund",   [&](const nlohmann::json& q){ return strict(q, "Refund",   /*facepay*/false, /*rrn*/true);  });
    CHECK(emu.Start(), "StrictParams: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "StrictParams: Connect");

    auto pr = drv.Purchase("1.00");
    CHECK(pr.ok && pr.code == "OK",
          "Purchase проти строгого термінала → ok (дефолти discount/merchantId/facepay)");

    auto rf = drv.Refund("1.00", "123456");
    CHECK(rf.ok && rf.code == "OK",
          "Refund проти строгого термінала → ok (дефолти discount/merchantId)");

    drv.Disconnect();
    emu.Stop();
}

// ---- Звіти для звірки з обліковою системою: Audit (X-баланс) і Verify (Звірка/Z) ----
// Протокол §5.17/§5.18: обидва запити — {merchantId}; відповідь — {receipt, responseCode}.
static void TestDriverReports() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","step":0,"params":{"responseCode":"0000"},"error":false,"errorDescription":""})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"NEWLAND","model":"N950"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    // Ехо merchantId у відповідь — щоб перевірити і дефолт "0", і явне значення.
    auto report = [](const nlohmann::json& q, const char* method) -> std::string {
        auto p = q.value("params", nlohmann::json::object());
        if (!p.contains("merchantId"))
            return std::string(R"({"method":")") + method + R"(","step":0,"params":{"responseCode":"1000"},"error":true,"errorDescription":"Введіть merchantId"})";
        nlohmann::json r = {
            {"method", method}, {"step", 0},
            {"params", {{"receipt", std::string("[ ") + method + " OK ]"},
                        {"merchantId", p["merchantId"]},
                        {"responseCode", "0000"}}},
            {"error", false}, {"errorDescription", ""}
        };
        return r.dump();
    };
    emu.OnRequest("Audit",  [&](const nlohmann::json& q){ return report(q, "Audit");  });
    emu.OnRequest("Verify", [&](const nlohmann::json& q){ return report(q, "Verify"); });
    CHECK(emu.Start(), "Reports: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "Reports: Connect");

    auto x = drv.Audit();
    CHECK(x.ok && x.code == "OK" && x.payload["merchantId"] == "0"
              && x.payload["receipt"] == "[ Audit OK ]",
          "Audit (X-звіт) → ok, merchantId дефолт 0, receipt");

    auto x2 = drv.Audit("2");
    CHECK(x2.ok && x2.payload["merchantId"] == "2", "Audit з явним merchantId");

    auto v = drv.Verify();
    CHECK(v.ok && v.code == "OK" && v.payload["merchantId"] == "0"
              && v.payload["receipt"] == "[ Verify OK ]",
          "Verify (Звірка) → ok, merchantId дефолт 0, receipt");

    drv.Disconnect();
    emu.Stop();
}

// Серійний номер іде у фіскальний чек ПРРО: вгадане значення - тиха помилка в документі ДПС.
// Тому розбір перевіряється насамперед на тому, що він ВІДХИЛЯЄ (docs/architecture/ecrprivatjson.md §7.2).
static void TestTerminalSerialParse() {
    using A = EcrPrivatJsonAcquiring;
    const std::vector<std::string> masks = A::MasksFromPayload(nlohmann::json::parse(
        R"({"1":"TESTKKM0","2":"TESTKKM1","3":"X1110B6L","5":"REFUND","msgType":"getMaskList","7":""})"));
    CHECK(masks.size() == 4 && std::find(masks.begin(), masks.end(), "getMaskList") == masks.end(),
          "SerialParse: маски - лише рядки під числовими ключами, без msgType і порожніх");

    CHECK(A::ExtractSerialNumber("TE7E132 TESTKKM000CT22927302", masks) == "00CT22927302",
          "SerialParse: приклад §5.8 - хвіст після маски TESTKKM0");
    CHECK(A::ExtractSerialNumber("T5PRVa_03K TKASPRBK80321-922-618", {"TKASPRBK"}) == "80321-922-618",
          "SerialParse: приклад §4 - межа за маскою, не за фіксованою шириною");
    CHECK(A::ExtractSerialNumber("TE7E132 TESTKKM000CT22927302", {"TESTKKM0", "TESTKKM0"}) == "00CT22927302",
          "SerialParse: однакова маска під двома індексами - одна маска");

    CHECK(A::ExtractSerialNumber("emu-1.0", masks).empty(),          "SerialParse: один токен - не розібрано");
    CHECK(A::ExtractSerialNumber("", masks).empty(),                 "SerialParse: порожній version - не розібрано");
    CHECK(A::ExtractSerialNumber("TE7E132 TESTKKM000CT22927302", {}).empty(),
          "SerialParse: без масок межу не вгадуємо");
    CHECK(A::ExtractSerialNumber("TE7E132 ZZZZZZZZ00CT22927302", masks).empty(),
          "SerialParse: жодна маска не збіглась - не розібрано");
    CHECK(A::ExtractSerialNumber("TE7E132 TESTKKM000CT22927302", {"TESTKKM", "TESTKKM0"}).empty(),
          "SerialParse: дві різні маски-префікси - межа неоднозначна, не розібрано");
    CHECK(A::ExtractSerialNumber("TE7E132 TESTKKM0", masks).empty(), "SerialParse: хвіст = маска, номера немає");
    CHECK(A::ExtractSerialNumber("TE7E132 TESTKKM0", {"TESTKKM", "TESTKKM0"}).empty(),
          "SerialParse: хвіст = одна маска, коротша сусідня - теж префікс: неоднозначно, не \"0\"");
    CHECK(A::ExtractSerialNumber("TE7E132 TESTKKM000CT22927302 X", masks).empty(),
          "SerialParse: три токени - формат не той, не розібрано");
}

static void TestDriverStatusPoll() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"3"},"error":false})";
        return "";
    });
    // Purchase відповідає не одразу — даємо poller-у шанс завершити хоча б один цикл (>kPollIntervalMs).
    emu.OnRequest("Purchase", [](const nlohmann::json&)->std::string{
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"7"},"error":false})";
    });
    CHECK(emu.Start(), "StatusPoll: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "StatusPoll: Connect");
    auto pr = drv.Purchase("10.00");
    CHECK(pr.ok && pr.code == "OK", "StatusPoll: Purchase завершився ok");
    CHECK(drv.LastStatus() == 3, "StatusPoll: poller зафіксував LastStatMsgCode=3 під час операції");
    drv.Disconnect();
    emu.Stop();
}

static void TestDriverInterrupt() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    std::atomic<bool> interruptSeen{false};
    emu.OnRequest("ServiceMessage", [&](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"6"},"error":false})";
        if (mt == "interrupt") { interruptSeen.store(true); return R"({"method":"ServiceMessage","params":{"msgType":"interruptTransmitted"},"error":false})"; }
        return "";
    });
    // Purchase «висить», доки не прийде interrupt: емулятор чекає прапорець, тоді віддає 1001.
    emu.OnRequest("Purchase", [&](const nlohmann::json&)->std::string{
        for (int i = 0; i < 100 && !interruptSeen.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return R"({"method":"Purchase","params":{"responseCode":"1001"},"error":true,"errorDescription":"Oперація скасов."})";
    });
    CHECK(emu.Start(), "Interrupt: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "Interrupt: Connect");

    std::thread canceller([&]{ std::this_thread::sleep_for(std::chrono::milliseconds(300)); drv.RequestInterrupt(); });
    auto pr = drv.Purchase("10.00");
    canceller.join();
    CHECK(interruptSeen.load(), "Interrupt: термінал отримав interrupt");
    CHECK(!pr.ok && pr.code == "CANCELLED_ON_TERMINAL", "Interrupt: Purchase завершився CANCELLED_ON_TERMINAL (rc 1001)");
    drv.Disconnect();
    emu.Stop();
}

static void TestDriverAsync() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    emu.OnRequest("Purchase", [](const nlohmann::json&)->std::string{
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"9"},"error":false})";
    });
    CHECK(emu.Start(), "Async: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "Async: Connect");
    CHECK(drv.StartPurchase("25.00"), "Async: StartPurchase → true (запущено)");
    CHECK(drv.StartPurchase("25.00") == false, "Async: повторний StartPurchase під час виконання → false");

    AcquiringReply out;
    for (int i = 0; i < 200 && drv.OperationState() == JobState::Running; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(drv.OperationState() == JobState::Done, "Async: операція завершилась (Done)");
    CHECK(drv.TryGetOperationResult(out) && out.ok && out.payload["invoiceNumber"] == "9",
          "Async: результат доступний (ok, invoiceNumber=9)");
    drv.Disconnect();
    emu.Stop();
}

// Скасування асинхронної операції ОДРАЗУ після StartPurchase: перевіряє, що cancel,
// виставлений негайно після Start, НЕ губиться (fix E — робочий потік не ре-ресетить
// ознаку скасування) і НЕ зависає.
static void TestDriverAsyncCancel() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    std::atomic<bool> interruptSeen{false};
    emu.OnRequest("ServiceMessage", [&](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"6"},"error":false})";
        if (mt == "interrupt") { interruptSeen.store(true); return R"({"method":"ServiceMessage","params":{"msgType":"interruptTransmitted"},"error":false})"; }
        return "";
    });
    emu.OnRequest("Purchase", [&](const nlohmann::json&)->std::string{
        for (int i = 0; i < 100 && !interruptSeen.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return R"({"method":"Purchase","params":{"responseCode":"1001"},"error":true,"errorDescription":"Oперація скасов."})";
    });
    CHECK(emu.Start(), "AsyncCancel: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "AsyncCancel: Connect");
    CHECK(drv.StartPurchase("10.00"), "AsyncCancel: StartPurchase → true");
    drv.CancelOperation();   // ОДРАЗУ після Start — cancel не має загубитись (fix E)

    // Після CancelOperation стан — Interrupting (гардований перехід із Running); чекаємо,
    // доки worker не завершиться (Done/Error), тому умова — «поки Running АБО Interrupting».
    for (int i = 0; i < 300 && (drv.OperationState() == JobState::Running
                             || drv.OperationState() == JobState::Interrupting); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(interruptSeen.load(), "AsyncCancel: термінал отримав interrupt (cancel не загубився)");
    CHECK(drv.OperationState() == JobState::Done, "AsyncCancel: операція завершилась (Done)");
    AcquiringReply out;
    CHECK(drv.TryGetOperationResult(out) && out.code == "CANCELLED_ON_TERMINAL", "AsyncCancel: результат code=CANCELLED_ON_TERMINAL (скасовано)");
    drv.Disconnect();
    emu.Stop();
}

// CancelOperation з Idle (без активної операції) і після Done НЕ повинен «заклинити» драйвер:
// наступний StartPurchase має стартувати (fix A — RequestCancel гардовано, не тягне у Interrupting).
static void TestDriverCancelNoWedge() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    emu.OnRequest("Purchase", [](const nlohmann::json&){ return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"1"},"error":false})"; });
    CHECK(emu.Start(), "NoWedge: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "NoWedge: Connect");

    drv.CancelOperation();   // з Idle — без активної операції
    CHECK(drv.StartPurchase("5.00"), "NoWedge: StartPurchase після Cancel(Idle) → true (не завис)");
    for (int i = 0; i < 200 && drv.OperationState() == JobState::Running; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(drv.OperationState() == JobState::Done, "NoWedge: перша операція завершилась (Done)");
    AcquiringReply first;         // непрочитаний успіх зупинив би наступну фінансову операцію (#105)
    CHECK(drv.TryGetOperationResult(first) && first.ok, "NoWedge: результат першої операції прочитано");

    drv.CancelOperation();   // після Done
    CHECK(drv.StartPurchase("5.00"), "NoWedge: StartPurchase після Cancel(Done) → true (не завис)");
    for (int i = 0; i < 200 && drv.OperationState() == JobState::Running; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(drv.OperationState() == JobState::Done, "NoWedge: друга операція завершилась (Done)");
    drv.Disconnect();
    emu.Stop();
}

// Після desync результат ЧУЖОГО чека не повинен ставати результатом нашої операції.
// Емулятор: Purchase мовчить (-> Timeout+desync), GetReceiptInfo віддає завідомо
// іншу суму/RRN. Каса має отримати код 17, а не «успішну» чужу транзакцію.
static void TestForeignReceiptNotCredited() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    // Purchase не відповідає ніколи -> primary Timeout при живому сокеті -> desync.
    emu.OnRequest("Purchase", [](const nlohmann::json&)->std::string{ return ""; });
    // Чужий чек: інша сума, інший RRN - саме він раніше видавався за наш результат.
    emu.OnRequest("GetReceiptInfo", [](const nlohmann::json&){
        return R"({"method":"GetReceiptInfo","params":{"responseCode":"0000","invoiceNumber":"11","rrn":"999000111","amount":"777.77"},"error":false})";
    });
    CHECK(emu.Start(), "ForeignReceipt: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "ForeignReceipt: Connect");

    // Рахуємо події: рівно ОДНА подія result на операцію, і в ній немає чужого payload.
    std::atomic<int> resultEvents{ 0 };
    std::string lastResultData;
    std::mutex evMutex;
    drv.SetEventHandler([&](const std::string& ev, const std::string& data) {
        if (ev != "result") return;
        resultEvents.fetch_add(1);
        std::lock_guard<std::mutex> lk(evMutex);
        lastResultData = data;
    });

    ResultEnvelope env = drv.Execute("Purchase",
        nlohmann::json{{"amount","100.51"},{"discount",""},{"merchantId","0"},{"facepay","false"}}, 2000);

    CHECK(!env.ok && env.code == "UNKNOWN_OUTCOME", "ForeignReceipt: операція -> ok=false, code=UNKNOWN_OUTCOME");
    CHECK(env.payload.contains("outcome") && env.payload["outcome"].is_object(),
          "ForeignReceipt: payload.outcome присутній");
    const auto& oc = env.payload["outcome"];
    // reason за таблицею тригера (ecrprivatjson.md §6.7): статус Timeout має пріоритет над
    // IsDesynchronized(), тож "TIMEOUT".
    const std::string state = oc.value("state", std::string{});
    CHECK((state == "resolved" || state == "pending") && oc.value("reason", std::string{}) == "TIMEOUT",
          "ForeignReceipt: outcome.state заповнено, outcome.reason=TIMEOUT");
    // Гонка з супервізором (див. шапку завдання): факти - АБО чужий чек (запит виграв гонку),
    // АБО невдача запиту. Обидва виходи легітимні; тест перевіряє не їх, а відсутність підміни.
    const bool gotForeign = oc["facts"].is_object() && oc["facts"].value("rrn", std::string{}) == "999000111";
    const bool gotFailure = oc.value("factsOk", true) == false;
    CHECK(gotForeign || gotFailure,
          "ForeignReceipt: outcome.facts описує САМЕ запит чека (чужий чек або чесна невдача)");
    if (gotForeign)
        CHECK(oc.value("factsOk", false) == true && oc.value("factsCode", std::string{}) == "OK",
              "ForeignReceipt: чужий чек прийшов - factsOk/factsCode це відображають");
    // Головне: жодне поле чужого чека НЕ на топ-рівні payload - там раніше стояли rrn/amount.
    CHECK(!env.payload.contains("rrn") && !env.payload.contains("amount") && !env.payload.contains("invoiceNumber"),
          "ForeignReceipt: поля чужого чека НЕ на топ-рівні payload операції");
    CHECK(resultEvents.load() == 1, "ForeignReceipt: рівно одна подія result на операцію");
    {
        std::lock_guard<std::mutex> lk(evMutex);
        auto j = nlohmann::json::parse(lastResultData, nullptr, false);
        CHECK(!j.is_discarded() && j.value("code", std::string{}) == "UNKNOWN_OUTCOME",
              "ForeignReceipt: подія result несе код 17, не чужий чек");
    }
    drv.Disconnect();
    emu.Stop();
}

// Нефінансовий метод при збої НЕ створює наміру - каса нічого не з'ясовує.
static void TestNonFinancialNotTracked() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    emu.OnRequest("Audit", [](const nlohmann::json&)->std::string{ return ""; });   // мовчить -> Timeout
    CHECK(emu.Start(), "NonFinancial: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "NonFinancial: Connect");

    ResultEnvelope env = drv.Execute("Audit", nlohmann::json{{"merchantId","0"}}, 1500);
    CHECK(!env.ok && env.code == "TIMEOUT", "NonFinancial: Audit при мовчанні -> TIMEOUT, не 17");

    ResultEnvelope oc = drv.InquireLastOutcome();
    CHECK(oc.ok && oc.code == "OK" && OutcomeObj(oc).value("state", std::string{}) == "none",
          "NonFinancial: намір не створено (state=none)");
    drv.Disconnect();
    emu.Stop();
}

// ИсходПоследнейОперацииJSON без жодної операції - не помилка, а «нема про що питати».
static void TestInquireNone() {
    EcrPrivatJsonDriver drv;                       // навіть без Connect
    ResultEnvelope env = drv.InquireLastOutcome();
    CHECK(env.ok && env.code == "OK", "InquireNone: ok=true, code=OK");
    CHECK(env.payload.contains("outcome") &&
          OutcomeObj(env).value("state", std::string{}) == "none",
          "InquireNone: outcome.state=none");
    CHECK(OutcomeObj(env).value("channelConnected", true) == false,
          "InquireNone: channelConnected=false без сесії");
    // linkState має бути в КОЖНОМУ знімку, включно зі state=none: 1С полить той самий знімок
    // і для індикатора зв'язку, тож поле не може з'являтися лише при Pending (ecrprivatjson.md §6.7).
    CHECK(OutcomeObj(env).value("linkState", std::string{}) == "disconnected",
          "InquireNone: linkState=disconnected без сесії (поле є навіть при state=none)");
}

// Ручний Отключить під час Connecting -> подія disconnected(closed), не dropped.
static void TestLinkStateOnDisconnect() {
    TerminalEmulator emu;
    emu.OnRequest("PingDevice", [](const nlohmann::json&){ return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})"; });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        return "";
    });
    CHECK(emu.Start(), "LinkDisconnect: емулятор стартував");

    EcrPrivatJsonDriver drv;
    std::mutex evMutex;
    std::vector<std::pair<std::string, std::string>> conn;   // (state, reason)
    drv.SetEventHandler([&](const std::string& ev, const std::string& data) {
        if (ev != "connection") return;
        auto j = nlohmann::json::parse(data, nullptr, false);
        if (j.is_discarded()) return;
        std::lock_guard<std::mutex> lk(evMutex);
        conn.emplace_back(j.value("state", std::string{}), j.value("reason", std::string{}));
    });
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "LinkDisconnect: Connect");
    CHECK(drv.IsReady(), "LinkDisconnect: після Connect зв'язок Ready");

    emu.DropConnection();
    for (int i = 0; i < 100 && drv.IsReady(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!drv.IsReady(), "LinkDisconnect: після обриву Ready знято");

    drv.Disconnect();
    std::lock_guard<std::mutex> lk(evMutex);
    CHECK(conn.size() >= 3, "LinkDisconnect: події connection надійшли");
    CHECK(conn.front().first == "ready", "LinkDisconnect: перша подія - ready (Connect)");
    bool sawDropped = false, sawClosed = false;
    for (const auto& e : conn) {
        if (e.first == "connecting"   && e.second == "dropped") sawDropped = true;
        if (e.first == "disconnected" && e.second == "closed")  sawClosed  = true;
    }
    CHECK(sawDropped, "LinkDisconnect: обрив -> connecting(dropped)");
    CHECK(sawClosed,  "LinkDisconnect: Отключить -> disconnected(closed), не dropped");
    emu.Stop();
}

// Три стани - три різні коди. Без правильного порядку перевірок (а) і (б) дали б 18.
static void TestThreeStatesThreeCodes() {
    TerminalEmulator emu;
    // Після реконекту термінал МОВЧИТЬ на Ping (модель монополії, ecrprivatjson.md §5.1): інакше
    // фоновий джоб підняв би Ready за ~1 с після обриву, і крок (в) став би флакі -
    // оплата встигала б пройти замість RECONNECTING. Хендшейк кроку 1 Connect() при цьому
    // відповідає нормально: прапорець вмикається вже після успішного Connect.
    std::atomic<bool> silentPing{ false };
    emu.OnRequest("PingDevice", [&silentPing](const nlohmann::json&) -> std::string {
        if (silentPing.load()) return "";
        return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})";
    });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        return "";
    });
    std::atomic<int> purchaseSeen{ 0 };
    emu.OnRequest("Purchase", [&](const nlohmann::json&)->std::string{
        purchaseSeen.fetch_add(1);
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"1"},"error":false})";
    });
    CHECK(emu.Start(), "ThreeStates: емулятор стартував");

    EcrPrivatJsonDriver drv;
    // (а) без жодного Connect
    ResultEnvelope a = drv.Purchase("10.00");
    CHECK(!a.ok && a.code == "NOT_CONNECTED", "ThreeStates(а): Purchase без Connect -> NOT_CONNECTED");

    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "ThreeStates: Connect");
    // (в) під Connecting: рвемо з'єднання й одразу пробуємо платити
    silentPing.store(true);          // термінал ще тримає стару сесію - Ready не повернеться
    emu.DropConnection();
    for (int i = 0; i < 100 && drv.IsReady(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    // Ready падає МИТТЄВО (хук на дроп), а IsConnected() ще ні: DeviceSession-супервізор
    // тримає ФІКСОВАНИЙ backoff (SessionConfig::reconnectDelayMs=1000мс, DeviceSession.h)
    // ПЕРЕД будь-якою спробою Close->Open, навіть для щойно виявленого обриву. Без цього
    // очікування Purchase() застав би сокет ще закритим і дав би NOT_CONNECTED замість
    // RECONNECTING - не тому що порядок перевірок неправильний, а тому що TCP-реконект
    // фізично не встиг. Чекаємо саме той стан, який тестує (в): сокет уже перепідключився
    // (IsConnected()=true), термінал мовчить на Ping (silentPing) - Ready лишається false.
    for (int i = 0; i < 200 && !drv.IsConnected(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(drv.IsConnected() && !drv.IsReady(),
          "ThreeStates(в): сокет перепідключився, Ready лишається false (Connecting)");
    const int before = purchaseSeen.load();
    ResultEnvelope c = drv.Purchase("10.00");
    CHECK(!c.ok && c.code == "RECONNECTING", "ThreeStates(в): Purchase під Connecting -> RECONNECTING");
    CHECK(purchaseSeen.load() == before, "ThreeStates(в): на дріт нічого не пішло");

    // (б) одразу після Отключить
    drv.Disconnect();
    ResultEnvelope b = drv.Purchase("10.00");
    CHECK(!b.ok && b.code == "NOT_CONNECTED", "ThreeStates(б): Purchase після Отключить -> NOT_CONNECTED, не 18");
    emu.Stop();
}

// Повторний Connect() мусить давати Ready. Дефолтна епоха 0 у SetLinkState зробила б
// це мовчазним no-op (linkEpoch_ уже >= 1 після першого Отключить) - Ready не став би,
// хук up=true запустив би зайвий Ping, і перша оплата зміни отримала б CONCURRENT.
static void TestReconnectByHandKeepsReady() {
    TerminalEmulator emu;
    std::atomic<int> pings{ 0 };
    std::atomic<int> purchases{ 0 };
    emu.OnRequest("PingDevice", [&pings](const nlohmann::json&) {
        pings.fetch_add(1);
        return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})";
    });
    emu.OnRequest("ServiceMessage", [](const nlohmann::json& q)->std::string{
        auto mt = q.contains("params") ? q["params"].value("msgType","") : std::string{};
        if (mt == "identify") return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode") return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    emu.OnRequest("Purchase", [&purchases](const nlohmann::json&) {
        purchases.fetch_add(1);
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"3"},"error":false})";
    });
    CHECK(emu.Start(), "ReconnectByHand: емулятор стартував");

    EcrPrivatJsonDriver drv;
    const std::string conn = std::string("tcp://127.0.0.1:") + std::to_string(emu.Port());
    CHECK(drv.Connect(conn), "ReconnectByHand: перший Connect");
    drv.Disconnect();
    CHECK(drv.Connect(conn), "ReconnectByHand: другий Connect");
    CHECK(drv.IsReady(), "ReconnectByHand: Подключен=Истина одразу після другого Connect");

    const int pingsAfterConnect = pings.load();      // лише хендшейки кроку 1 (по одному на Connect)
    ResultEnvelope p = drv.Purchase("10.00");
    CHECK(p.ok && p.code == "OK", "ReconnectByHand: перша оплата після Connect проходить");
    CHECK(p.code != "CONCURRENT", "ReconnectByHand: не CONCURRENT");
    CHECK(pings.load() == pingsAfterConnect,
          "ReconnectByHand: на персистентній сесії нуль зайвих PingDevice");
    CHECK(purchases.load() == 1, "ReconnectByHand: оплата дійшла до термінала");
    drv.Disconnect();
    emu.Stop();
}

// --- 1С-фасад: смоук через AddInNative::CreateObject ------------------------
// Мінімальний мок платформи 1С (IMemoryManager/IAddInDefBase) для інстанціювання
// компоненти в процесі — достатньо для реєстрації методів і смоук-виклику.
class MockMem : public IMemoryManager {
public:
    bool ADDIN_API AllocMemory(void** p, unsigned long n) override { *p = malloc(n); return *p != nullptr; }
    void ADDIN_API FreeMemory(void** p) override { if (p && *p) { free(*p); *p = nullptr; } }
};
class MockConn : public IAddInDefBase {
public:
    bool ADDIN_API AddError(unsigned short, const WCHAR_T*, const WCHAR_T*, long) override { return true; }
    bool ADDIN_API Read(WCHAR_T*, tVariant*, long*, WCHAR_T**) override { return false; }
    bool ADDIN_API Write(WCHAR_T*, tVariant*) override { return true; }
    bool ADDIN_API RegisterProfileAs(WCHAR_T*) override { return true; }
    bool ADDIN_API SetEventBufferDepth(long) override { return true; }
    long ADDIN_API GetEventBufferDepth() override { return 0; }
    bool ADDIN_API ExternalEvent(WCHAR_T*, WCHAR_T*, WCHAR_T*) override { return true; }
    void ADDIN_API CleanEventBuffer() override {}
    bool ADDIN_API SetStatusLine(WCHAR_T*) override { return true; }
    void ADDIN_API ResetStatusLine() override {}
};

static void TestFacadeSmoke() {
    AddInNative* comp = AddInNative::CreateObject(u"ECRPrivatJSON");
    CHECK(comp != nullptr, "Facade: CreateObject(ECRPrivatJSON) → не null");
    if (!comp) return;
    MockMem mem; MockConn conn;
    comp->Init(&conn);
    comp->setMemManager(&mem);
    long n = comp->GetNMethods();
    CHECK(n >= 10, "Facade: зареєстровано >=10 методів");
    delete comp;
}

// ==================== RunVoid: відкат на повернення лише при UNSUPPORTED ====================
//
// ⚠️ Це про гроші. TIMEOUT/DISCONNECTED/DESYNC/SEND_FAILED/BAD_RESPONSE означають
// «невідомо, чи виконалось»: термінал МІГ скасувати операцію, а відповідь не дійшла.
// Відкат на Refund після такого зрушив би гроші ДВІЧІ. UNSUPPORTED — єдина відповідь,
// що гарантує: команда термінала не досягла й нічого не сталося.

namespace {

/// Лічильники викликів фейкового драйвера — саме їх перевіряє тест.
struct FakeAcquiringState {
    ResultEnvelope voidResult = AcquiringUnsupported("Скасування");
    int voidCalls = 0;
    int refundCalls = 0;
    OriginalRef voidRef, refundRef;      ///< що саме дійшло до драйвера
    std::function<AcquiringReply()> command;   ///< відповідь оплати, а якщо задано - і скасування
    std::function<AcquiringReply()> reversal;  ///< відповідь автоскасування
    int inquiries = 0;
    bool repeated = false;               ///< ознака повтору, з якою прийшов останній ідентифікатор
};

class FakeAcquiring : public IAcquiringDriver {
public:
    explicit FakeAcquiring(FakeAcquiringState* s) : s_(s) {}
    ResultEnvelope Open(const std::map<std::string, std::string>&) override { return ResultEnvelope::Ok(); }
    void Close() override {}
    bool IsConnected() const override { return true; }
    bool HasSomethingToClose() const override { return true; }
    std::string Vendor() const override { return "FAKE"; }
    std::string Model() const override { return "FAKE-1"; }
    std::string DriverName() const override { return "Фейковий драйвер"; }
    std::string DriverDescription() const override { return "Лише для тесту"; }
    std::string SettingsXml() const override { return "<Settings/>"; }
    AcquiringCapabilities Capabilities() const override { return {}; }
    std::string ReferenceProtocol() const override { return "fake"; }
    std::string TargetKey(const std::map<std::string, std::string>&) const override {
        return "fake://void-probe";   // ціль фіксована: тест перевіряє RunVoid, не ProbeDevice
    }
    ResultEnvelope Probe() override { return ResultEnvelope::Ok(); }
    AcquiringReply Void(double, const OriginalRef& orig) override {
        ++s_->voidCalls;
        s_->voidRef = orig;
        if (s_->command) return s_->command();
        return s_->voidResult;
    }
    AcquiringReply Refund(double, const OriginalRef& orig) override {
        ++s_->refundCalls;
        s_->refundRef = orig;
        return ResultEnvelope::Ok({ { "rrn", "R-1" } });
    }
    AcquiringReply Purchase(double) override { return s_->command(); }
    AcquiringReply CancelByReceipt(const std::string&, const std::string&) override { return s_->reversal(); }
    std::optional<AcquiringReply> InquireOutcomeOf(std::uint64_t) override { ++s_->inquiries; return std::nullopt; }
    void SetRequestId(const std::string& id, bool repeated) override { if (!id.empty()) s_->repeated = repeated; }
private:
    FakeAcquiringState* s_;
};

/// Мінімальний конкретний фасад: методів у 1С не реєструє (RegisterSystemMethods не
/// кличеться), потрібен лише щоб дістати RunVoid із фейковим драйвером під ним.
class VoidProbeFacade : public AcquiringFacadeBase {
public:
    explicit VoidProbeFacade(FakeAcquiringState* s) : s_(s) {}
    using AcquiringFacadeBase::RunVoid;   // відкриваємо protected-методи для тесту
    using AcquiringFacadeBase::ResolveOriginalRef;
    using AcquiringFacadeBase::RunPayment;
    using AcquiringFacadeBase::PaymentCommand;
    using AcquiringFacadeBase::OperationSummary;
    using AcquiringFacadeBase::LastErrorCode;
    using AcquiringFacadeBase::DeviceId;

    /// Подключить так, як 1С: без нього вхід платіжної команди відмовить на ИДУстройства.
    void Connect() {
        RegisterSystemMethods();
        RegisterAcquiringMethods();
        setMemManager(&memory_);
        tVariant id, ret; tVarInit(&id); tVarInit(&ret);
        CallAsFunc(FindMethod((const WCHAR_T*)L"Connect"), &ret, &id, 1);
        memory_.FreeMemory((void**)&id.pwstrVal);
    }
    nlohmann::json Summary(const std::string& requestId) { return nlohmann::json::parse(OperationSummary(requestId)); }
    void SetId(const std::string& requestId) {
        const std::wstring w(requestId.begin(), requestId.end());   // лише ASCII
        tVariant id; tVarInit(&id);
        id.vt = VTYPE_PWSTR; id.wstrLen = (uint32_t)w.size();
        memory_.AllocMemory((void**)&id.pwstrVal, (unsigned long)((w.size() + 1) * sizeof(wchar_t)));
        memcpy(id.pwstrVal, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        CallAsProc(FindMethod((const WCHAR_T*)L"SetRequestId"), &id, 1);
        memory_.FreeMemory((void**)&id.pwstrVal);
    }
protected:
    int InterfaceRevision() const override { return 3004; }
    std::unique_ptr<IAcquiringDriver> MakeDriver() const override {
        return std::make_unique<FakeAcquiring>(s_);
    }
private:
    struct Memory : IMemoryManager {
        bool ADDIN_API AllocMemory(void** p, unsigned long size) override { *p = malloc(size); return *p != nullptr; }
        void ADDIN_API FreeMemory(void** p) override { free(*p); *p = nullptr; }
    };
    FakeAcquiringState* s_;
    Memory memory_;
};

} // namespace

static void TestVoidFallbackOnlyOnUnsupported() {
    // 1) Власної операції void протокол не має -> штатний шлях: повернення за RRN.
    {
        FakeAcquiringState st;
        st.voidResult = AcquiringUnsupported("Скасування");
        VoidProbeFacade f(&st);
        ResultEnvelope r = f.RunVoid(100.50, OriginalRef{ "555000111", "A1", "77" });
        CHECK(r.ok, "Void=UNSUPPORTED + VoidAsRefund -> скасування виконано поверненням");
        CHECK(st.voidCalls == 1 && st.refundCalls == 1,
              "Void=UNSUPPORTED -> Void спитано, Refund викликано рівно раз");
        CHECK(st.voidRef.rrn == "555000111" && st.voidRef.approvalCode == "A1" && st.voidRef.invoiceNumber == "77",
              "Void отримав усі три вихідні реквізити");
        CHECK(st.refundRef.rrn == "555000111" && st.refundRef.approvalCode == "A1" && st.refundRef.invoiceNumber == "77",
              "відкатний Refund отримав той самий OriginalRef");
    }
    // 2) TIMEOUT: термінал МІГ скасувати. Відкату бути НЕ МОЖЕ — інакше подвійний рух грошей.
    {
        FakeAcquiringState st;
        st.voidResult = ResultEnvelope::Fail("TIMEOUT", "Термінал не відповів");
        VoidProbeFacade f(&st);
        ResultEnvelope r = f.RunVoid(100.50, OriginalRef{ "555000111", "A1", "77" });
        CHECK(!r.ok && r.code == "TIMEOUT", "Void=TIMEOUT -> відмова з тим самим кодом");
        CHECK(st.refundCalls == 0, "Void=TIMEOUT -> Refund НЕ викликано (подвійний рух грошей)");
    }
    // 3) Решта «невідомо, чи виконалось» — так само без відкату.
    for (const char* code : { "DISCONNECTED", "DESYNC", "SEND_FAILED", "BAD_RESPONSE" }) {
        FakeAcquiringState st;
        st.voidResult = ResultEnvelope::Fail(code, "Збій зв'язку");
        VoidProbeFacade f(&st);
        ResultEnvelope r = f.RunVoid(100.50, OriginalRef{ "555000111", "A1", "77" });
        const std::string name =
            std::string("Void=") + code + " -> відмова без відкату на повернення";
        CHECK(!r.ok && r.code == code && st.refundCalls == 0, name.c_str());
    }
}

// Вхід платіжної команди (спека стандарту §5.2). Справжні адаптери винятків назовні не дають, а факти в тій самій
// відповіді 17 через емулятор не відтворити: перепідключення триває довше за завершення команди. Тож драйвер підставний.
static void TestPaymentEntryVerdicts() {
    using Command = VoidProbeFacade::PaymentCommand;
    const auto thrown = []() -> AcquiringReply { throw std::runtime_error("збій"); };
    const auto caught = []() -> AcquiringReply { return ResultEnvelope::Fail("EXCEPTION", "збій"); };
    const auto unjudged = []() -> AcquiringReply { return ResultEnvelope::Ok(); };
    const struct { const char* what; Command::Kind kind; std::function<AcquiringReply()> command; int number; } rows[] = {
        { "виняток оплати",            Command::Kind::Sale, thrown, 11 },
        { "виняток скасування",        Command::Kind::Void, thrown, 11 },
        { "EXCEPTION адаптера",        Command::Kind::Sale, caught, 11 },
        { "успіх без вердикту",        Command::Kind::Sale, unjudged, 23 },
    };
    for (const auto& row : rows) {
        FakeAcquiringState st;
        st.command = row.command;
        VoidProbeFacade f(&st);
        f.Connect();
        f.SetId("id-1");
        const bool ok = f.RunPayment({ row.kind, f.DeviceId(), 100.50 }, [](const AcquiringReply&) {});
        const nlohmann::json s = f.Summary("id-1");
        CHECK(!ok && f.LastErrorCode() == row.number && s.value("verdict", "") == "review" && !s.value("cashierMayConfirm", true),
              (std::string("вхід: ") + row.what + " -> Ложь, " + std::to_string(row.number) + ", review, а не rejected").c_str());
    }

    FakeAcquiringState st;
    st.command = [] {
        AcquiringReply reply = ResultEnvelope::Fail("UNKNOWN_OUTCOME", "обрив");
        reply.generation = 7;
        reply.judgement.cashierMayConfirm = true;
        reply.judgement.amount = 10050;
        reply.judgement.rrn = "555000333";
        return reply;
    };
    VoidProbeFacade f(&st);
    f.Connect();
    f.SetId("id-2");
    const bool ok = f.RunPayment({ Command::Kind::Sale, f.DeviceId(), 100.50 }, [](const AcquiringReply&) {});
    const nlohmann::json s = f.Summary("id-2");
    CHECK(!ok && f.LastErrorCode() == 17 && st.inquiries == 0 && s.value("verdict", "") == "review"
              && s.value("cashierMayConfirm", false) && s.value("amount", 0.0) == 100.50 && s.value("rrn", "") == "555000333",
          "вхід: факти встигли в тій самій відповіді 17 -> підсумок читає їх і драйвера не питає");

    // 24 зі знімком скасування: з'ясованим одразу або потім заміненим іншим (драйвер віддає nullopt).
    const struct { const char* what; AcquiringVerdict reversal; const char* verdict; int inquiries; } settled[] = {
        { "скасування одразу підтверджено", AcquiringVerdict::Approved, "rejected", 0 },
        { "скасування одразу відхилено", AcquiringVerdict::Rejected, "review", 0 },
        { "знімок скасування зник", AcquiringVerdict::Pending, "review", 1 },
    };
    for (const auto& row : settled) {
        FakeAcquiringState state;
        state.command = [] {
            AcquiringReply reply = ResultEnvelope::Ok({ { "invoiceNumber", "91" }, { "amount", "30.00" } });
            reply.judgement.requested = 10050;
            reply.judgement.amount = 3000;
            reply.judgement.rrn = "555000333";
            reply.judgement.otherAmountConfirmed = true;
            return reply;
        };
        state.reversal = [&row] {
            AcquiringReply reply = ResultEnvelope::Fail("UNKNOWN_OUTCOME", "обрив");
            reply.generation = 9;
            reply.judgement.verdict = row.reversal;
            return reply;
        };
        VoidProbeFacade facade(&state);
        facade.Connect();
        facade.SetId("id-3");
        const bool paid = facade.RunPayment({ Command::Kind::Sale, facade.DeviceId(), 100.50 }, [](const AcquiringReply&) {});
        const int number = facade.LastErrorCode();
        const nlohmann::json summary = facade.Summary("id-3");
        const bool rejected = std::string(row.verdict) == "rejected";
        CHECK(!paid && number == 24 && state.inquiries == row.inquiries && summary.value("verdict", "") == row.verdict
                  && !summary.value("cashierMayConfirm", true) && summary["amount"].is_null() == rejected
                  && summary.value("rrn", "") == (rejected ? "" : "555000333"),
              (std::string("вхід: 24, ") + row.what + " -> " + row.verdict + ": " + summary.dump()).c_str());
        facade.SetId("id-3");
        facade.RunPayment({ Command::Kind::Sale, facade.DeviceId(), 100.50 }, [](const AcquiringReply&) {});
        CHECK(state.repeated, (std::string("вхід: 24, ") + row.what + ": повтор ідентифікатора позначено").c_str());
    }
}

// Зведення сеттера з параметрами команди (ADR-0017): порожнє береться з іншого джерела, різні - відмова.
static void TestResolveOriginalRef() {
    FakeAcquiringState st;
    VoidProbeFacade f(&st);
    OriginalRef out;
    using Command = VoidProbeFacade::PaymentCommand;
    CHECK(f.ResolveOriginalRef(Command::Kind::Refund, { { "", "A1", "77" } }, { "R1", "", "77 " }, out)
              && out.rrn == "R1" && out.approvalCode == "A1" && out.invoiceNumber == "77 ",
          "реквізити: порожні поля доповнено, крайні пробіли - не суперечність");
    out = OriginalRef{};
    CHECK(!f.ResolveOriginalRef(Command::Kind::Refund, { { "R2", "", "" } }, { "R1", "", "" }, out) && out.rrn.empty(),
          "реквізити: різні непорожні значення - відмова");
}

// Посилання на оплату, формат 1 (AcquiringReference.h). Контрольні суми рядків пораховано zlib, а не цим кодеком.
static void TestReferenceCodec() {
    using R = AcquiringJudgement::Reference;
    using Status = AcquiringDecodedReference::Status;
    const auto same = [](const R& a, const R& b) {
        return a.rrn == b.rrn && a.approvalCode == b.approvalCode && a.invoiceNumber == b.invoiceNumber && a.terminalId == b.terminalId;
    };

    // ⚠️ Перші два рядки - еталони: такі лежать у базах 1С. Розійшлись - зламано формат, а не тест.
    const std::string privat = "SA1.privat.r=555000111.185D539D";
    const std::string ssi = "SA1.ssi.r=900000000001.a=A00001.i=000101.t=TERM0001.EC01EB17";
    const struct { const char* what; const char* protocol; R requisites; std::string text; } valid[] = {
        { "еталон ПриватБанку", "privat", { "555000111", "", "", "" }, privat },
        { "еталон SSI", "ssi", { "900000000001", "A00001", "000101", "TERM0001" }, ssi },
        { "крапка, пробіл, кирилиця, коса риска", "ssi", { "a.b ї", "", "x/y", "" }, "SA1.ssi.r=a%2Eb%20%D1%97.i=x%2Fy.04AC7994" },
    };
    for (const auto& v : valid) {
        const auto back = AcquiringDecodeReference("  " + v.text + " \r\n");
        CHECK(AcquiringEncodeReference(v.protocol, v.requisites) == v.text && back.status == Status::Usable
                  && back.protocol == v.protocol && same(back.requisites, v.requisites),
              (std::string("посилання, запис і читання: ") + v.what).c_str());
    }

    std::string changed = ssi;
    changed[changed.find("000101") + 5] = '2';
    const struct { const char* what; std::string text; Status status; } rows[] = {
        { "порожнє", "", Status::Empty },
        { "самі пробіли", " \t ", Status::Empty },
        { "обрізане", ssi.substr(0, ssi.size() - 1), Status::Damaged },
        { "обрізане до пари", ssi.substr(0, ssi.rfind(".t=")), Status::Damaged },
        { "змінений символ", changed, Status::Damaged },
        { "сторонній текст", "555000111", Status::Damaged },
        { "версія 2", "SA2.ssi.r=900000000001.F0C3B220", Status::NewerVersion },
        { "версія 2 іншої будови", "SA2.ssi:anything.A9784200", Status::NewerVersion },
        { "версія 2, сума хибна", "SA2.ssi.r=900000000002.F0C3B220", Status::Damaged },
        { "версія 01", "SA01.ssi.r=1.72092223", Status::Damaged },
        { "невідомий ключ", "SA1.ssi.x=1.CB38CB26", Status::Damaged },
        { "повторений ключ", "SA1.ssi.r=1.r=2.3319D3DF", Status::Damaged },
        { "порожнє значення", "SA1.ssi.r=.ACFD322D", Status::Damaged },
        { "немає реквізитів", "SA1.ssi.F1329966", Status::Damaged },
        { "%X наприкінці", "SA1.ssi.r=%4.6063913F", Status::Damaged },
        { "%XX не цифри", "SA1.ssi.r=%4g.B7D255DA", Status::Damaged },
        { "не ASCII", "SA1.ssi.r=ї.5F6C47D4", Status::Damaged },
    };
    for (const auto& r : rows) {
        const auto d = AcquiringDecodeReference(r.text);
        CHECK(d.status == r.status && d.protocol.empty() && same(d.requisites, {}),
              (std::string("посилання, читання: ") + r.what).c_str());
    }

    const std::size_t frame = std::string("SA1.privat.r=").size() + std::string(".185D539D").size();
    const auto longest = AcquiringEncodeReference("privat", { std::string(255 - frame, '1'), "", "", "" });
    CHECK(longest.size() == 255 && AcquiringDecodeReference(longest).status == Status::Usable
              && AcquiringEncodeReference("privat", { std::string(256 - frame, '1'), "", "", "" }).empty(),
          "посилання: 255 символів вміщується, 256 - порожнє, а не обрізане");
    CHECK(AcquiringEncodeReference("privat", {}).empty() && AcquiringEncodeReference("ssi", { " ", "", "", "" }).empty(),
          "посилання: реквізитів немає або самі пробіли - порожнє");
}

// Під Pending друга оплата не йде на дріт; після Resolved гейт знято.
static void TestGateBlocksSecondPurchase() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);                         // термінал зайнятий -> Pending триває
    std::atomic<bool> firstDone{ false };
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        const int n = st.purchases.fetch_add(1);
        if (n == 0) { emu.DropConnection(); return ""; }        // перша - обрив
        firstDone.store(true);
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"2"},"error":false})";
    });
    CHECK(emu.Start(), "Gate: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "Gate: Connect");
    CHECK(drv.Purchase("100.51").code == "UNKNOWN_OUTCOME", "Gate: перша оплата -> 17");
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "Gate: зв'язок відновлено");

    // Доля ще не з'ясована (термінал тримає 10) - друга оплата відбивається гейтом нової оплати.
    CHECK(OutcomeOf(drv).value("state", std::string{}) == "pending", "Gate: стан ще pending");
    const int purchasesBefore = st.purchases.load();
    ResultEnvelope second = drv.Purchase("100.51");
    CHECK(!second.ok && second.code == "UNKNOWN_OUTCOME", "Gate(відбито): друга оплата -> 17, не на дріт");
    CHECK(second.description.find("попередньої") != std::string::npos,
          "Gate(відбито): опис пояснює, що з'ясовується доля попередньої операції");
    CHECK(st.purchases.load() == purchasesBefore, "Gate(відбито): емулятор другого Purchase не бачив");

    // Термінал звільнився -> знімок -> гейт знято.
    st.statusCode.store(0);
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }),
          "Gate: знімок зроблено");
    ResultEnvelope third = drv.Purchase("100.51");
    CHECK(third.ok && third.code == "OK", "Gate(після resolved): оплата проходить");
    CHECK(firstDone.load() && st.purchases.load() == purchasesBefore + 1,
          "Gate(після resolved): саме ця оплата дійшла до термінала");
    drv.Disconnect();
    emu.Stop();
}

// Pending і Connecting одночасно -> код 17 (гейт перший), а не 18.
static void TestGateBeforeReconnecting() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        emu.DropConnection();
        return "";
    });
    CHECK(emu.Start(), "GateOrder: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "GateOrder: Connect");
    st.silentPing.store(true);                       // після реконекту термінал мовчить -> Connecting
    CHECK(drv.Purchase("100.51").code == "UNKNOWN_OUTCOME", "GateOrder: перша оплата -> 17");
    // ⚠️ Той самий механізм, що в TestSilenceAfterReconnect і TestThreeStatesThreeCodes:
    // !IsReady() сам по собі правдивий і в Disconnected, і в Connecting - супервізор DeviceSession
    // чекає reconnectDelayMs=1000мс ПЕРЕД першою спробою Close->Open (DeviceSession::ReconnectLoop,
    // SessionConfig у DeviceSession.h), тож одразу після обриву стан - Disconnected, не
    // Connecting. Доказ Connecting - ПАРА предикатів (testing-rules.md, правило 2):
    // IsConnected()==true (сокет реально перепідключився) І !IsReady() (термінал мовчить).
    for (int i = 0; i < 200 && !drv.IsConnected(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(drv.IsConnected() && !drv.IsReady(), "GateOrder: сокет перепідключився, Ready лишається false (Connecting)");
    CHECK(OutcomeOf(drv).value("state", std::string{}) == "pending", "GateOrder: намір Pending");

    ResultEnvelope p = drv.Purchase("100.51");
    CHECK(!p.ok && p.code == "UNKNOWN_OUTCOME",
          "GateOrder: Pending+Connecting -> 17 (гейт нової оплати першим), не RECONNECTING");
    drv.Disconnect();
    emu.Stop();
}

// Гейт СПОЖИВАЄ requestId відбитого виклику - id не прилипає до наступної операції без сеттера.
// Червоний у двох дефектних станах: без гейта (виклик 2.00 іде на дріт) і з гейтом при заборі
// requestId ПІСЛЯ нього ("B" прилипає до оплати 3.00).
static void TestGateConsumesRequestId() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(0);                          // термінал у спокої - з'ясування миттєве
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        emu.DropConnection();                        // кожна оплата, що дійшла, обривається -> 17
        return "";
    });
    CHECK(emu.Start(), "GateRid: емулятор стартував");

    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "GateRid: Connect");
    drv.MarkPendingForTest("Purchase", "1.00", "TIMEOUT");   // Pending без джоба (як у TestSelfHealingFromInquire)
    drv.SetRequestId("B", false);
    const int before = st.purchases.load();
    CHECK(drv.Purchase("2.00").code == "UNKNOWN_OUTCOME", "GateRid: виклик із id B відбито гейтом");
    CHECK(st.purchases.load() == before, "GateRid: на дріт не пішло");
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }),
          "GateRid: самозцілення з гейта довело попередній намір до resolved");

    CHECK(drv.Purchase("3.00").code == "UNKNOWN_OUTCOME", "GateRid: оплата без сеттера обірвалась -> 17");
    CHECK(WaitFor([&]{ return OutcomeOf(drv).value("state", std::string{}) == "resolved"; }, 20000),
          "GateRid: знімок другого обриву готовий (після реконекту й Ping)");
    const auto oc = OutcomeOf(drv);
    CHECK(oc["intent"].value("amount", std::string{}) == "3.00", "GateRid: знімок про нову операцію");
    CHECK(oc["intent"].value("requestId", std::string{}).empty(),
          "GateRid: id відбитого виклику НЕ прилип - requestId порожній, не \"B\"");
    drv.Disconnect();
    emu.Stop();
}

// Матриця правила успіху й категорій (docs/architecture/ecrprivatjson.md §6.5): сім рядків таблиці, нормалізація rc,
// гілка GetReceiptInfo. Інваріанти: ok:true неможливий при rc поза {0, 10, порожній}; сирий код у code не потрапляє.
static RequestResult Frame(const std::string& rc, bool error, const std::string& desc = std::string{},
                           bool withRc = true) {
    nlohmann::json params = nlohmann::json::object();
    if (withRc) params["responseCode"] = rc;
    params["amount"] = "7.00";
    nlohmann::json j = { {"method", "Purchase"}, {"params", params}, {"error", error}, {"errorDescription", desc} };
    const std::string t = j.dump();
    return RequestResult{ RequestStatus::Response, std::vector<uint8_t>(t.begin(), t.end()) };
}

static void TestMapResultMatrix() {
    // 1. rc 0 / порожній, error:false -> OK (bank / terminal); "00" == "0000"
    auto r = EcrPrivatJsonDriver::MapResult(Frame("0000", false), "Purchase");
    CHECK(r.ok && r.code == "OK" && r.source == "bank" && r.deviceCode == "0000", "MapResult р.1: 0000 -> OK/bank");
    r = EcrPrivatJsonDriver::MapResult(Frame("00", false), "Purchase");
    CHECK(r.ok && r.code == "OK", "MapResult р.1: нормалізація 00 == 0000");
    r = EcrPrivatJsonDriver::MapResult(Frame("", false, "", false), "Purchase");
    CHECK(r.ok && r.code == "OK" && r.source == "terminal" && r.deviceCode.empty(), "MapResult р.1: без rc -> OK/terminal");
    // 2. rc 10, error:false -> PARTIAL_APPROVED + partial/approvedAmount
    r = EcrPrivatJsonDriver::MapResult(Frame("0010", false), "Purchase");
    CHECK(r.ok && r.code == "PARTIAL_APPROVED" && r.source == "bank" && r.payload.value("partial", false)
          && r.payload.value("approvedAmount", std::string{}) == "7.00", "MapResult р.2: 0010 -> PARTIAL_APPROVED, partial, approvedAmount");
    // 3. rc 1001 -> CANCELLED_ON_TERMINAL
    r = EcrPrivatJsonDriver::MapResult(Frame("1001", true, "Cancelled"), "Purchase");
    CHECK(!r.ok && r.code == "CANCELLED_ON_TERMINAL" && r.source == "terminal" && r.deviceCode == "1001",
          "MapResult р.3: 1001 -> CANCELLED_ON_TERMINAL");
    // 4. rc >= 1000 -> TERMINAL_ERROR
    r = EcrPrivatJsonDriver::MapResult(Frame("1004", true), "Purchase");
    CHECK(!r.ok && r.code == "TERMINAL_ERROR" && r.source == "terminal" && r.deviceCode == "1004"
          && r.description == "Помилка термінала (код 1004)", "MapResult р.4: 1004 -> TERMINAL_ERROR, текст компонента");
    // 5. rc 1..999 -> BANK_DECLINED; 10 при error:true теж; "05" == "0005"
    r = EcrPrivatJsonDriver::MapResult(Frame("05", true), "Purchase");
    CHECK(!r.ok && r.code == "BANK_DECLINED" && r.source == "bank" && r.deviceCode == "05"
          && !r.payload.contains("protocolViolation") && r.description == "Банк відхилив операцію (код 05)",
          "MapResult р.5: 05 + error:true -> BANK_DECLINED без protocolViolation");
    r = EcrPrivatJsonDriver::MapResult(Frame("0010", true), "Purchase");
    CHECK(!r.ok && r.code == "BANK_DECLINED", "MapResult р.5: 0010 при error:true -> BANK_DECLINED (не часткове)");
    // 5б. порушення протоколу: error:false з відмовою -> ok:false, protocolViolation
    r = EcrPrivatJsonDriver::MapResult(Frame("0005", false), "Purchase");
    CHECK(!r.ok && r.code == "BANK_DECLINED" && r.payload.value("protocolViolation", false),
          "MapResult р.5б: 0005 + error:false -> !ok, BANK_DECLINED, protocolViolation:true");
    // 6. rc нечисловий, error:false -> BAD_RESPONSE / component
    r = EcrPrivatJsonDriver::MapResult(Frame("ABCD", false), "Purchase");
    CHECK(!r.ok && r.code == "BAD_RESPONSE" && r.source == "component" && r.deviceCode.empty(),
          "MapResult р.6: нечисловий rc + error:false -> BAD_RESPONSE/component");
    // 7. error:true, rc порожній / нечисловий / 0 -> TERMINAL_ERROR
    r = EcrPrivatJsonDriver::MapResult(Frame("", true, "", false), "Purchase");
    CHECK(!r.ok && r.code == "TERMINAL_ERROR" && r.source == "terminal", "MapResult р.7: error:true без rc -> TERMINAL_ERROR");
    r = EcrPrivatJsonDriver::MapResult(Frame("0000", true), "Purchase");
    CHECK(!r.ok && r.code == "TERMINAL_ERROR", "MapResult р.7: error:true + rc 0 -> TERMINAL_ERROR (не OK)");
    r = EcrPrivatJsonDriver::MapResult(Frame("ABCD", true), "Purchase");
    CHECK(!r.ok && r.code == "TERMINAL_ERROR", "MapResult р.7: error:true + нечисловий rc -> TERMINAL_ERROR");
    // Інваріант 2: сирий код пристрою ніколи не в code
    r = EcrPrivatJsonDriver::MapResult(Frame("0005", true), "Purchase");
    CHECK(r.code != "0005" && r.deviceCode == "0005", "MapResult: сирий код у deviceCode, не в code");

    // GetReceiptInfo: rc - факт чека, error - самого методу
    r = EcrPrivatJsonDriver::MapResult(Frame("0005", false), "GetReceiptInfo");
    CHECK(r.ok && r.code == "OK" && r.deviceCode.empty() && r.payload.value("responseCode", std::string{}) == "0005",
          "GetReceiptInfo ok: rc старої відмови -> OK, rc лише в payload");
    r = EcrPrivatJsonDriver::MapResult(Frame("0005", true), "GetReceiptInfo");
    CHECK(!r.ok && r.code == "TERMINAL_ERROR" && r.deviceCode.empty() && r.source == "terminal",
          "GetReceiptInfo !ok, rc 1..999 -> TERMINAL_ERROR без deviceCode (не BANK_DECLINED)");
    r = EcrPrivatJsonDriver::MapResult(Frame("1004", true), "GetReceiptInfo");
    CHECK(!r.ok && r.code == "TERMINAL_ERROR" && r.deviceCode == "1004", "GetReceiptInfo !ok, rc >= 1000 -> deviceCode = rc");
}

// requestedAmount дописує Purchase після Execute (суми запиту MapResult не бачить)
static void TestPurchasePartialRequestedAmount() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [](const nlohmann::json&) {
        return R"({"method":"Purchase","params":{"responseCode":"0010","amount":"3.00","invoiceNumber":"9"},"error":false})";
    });
    CHECK(emu.Start(), "PartialAmount: емулятор стартував");
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "PartialAmount: Connect");
    auto pr = drv.Purchase("10.00");
    CHECK(pr.ok && pr.code == "PARTIAL_APPROVED" && pr.payload.value("approvedAmount", std::string{}) == "3.00"
          && pr.payload.value("requestedAmount", std::string{}) == "10.00",
          "PartialAmount: Purchase віддає approvedAmount 3.00 і requestedAmount 10.00");
    drv.Disconnect();
    emu.Stop();
}

// Withdrawal (docs/architecture/ecrprivatjson.md §6.8): на дріт іде invoiceNumber; порожній номер - BAD_INPUT без дроту.
static void TestWithdrawalWire() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    std::atomic<int> withdrawals{ 0 };
    std::mutex invMutex; std::string seenInvoice;
    emu.OnRequest("Withdrawal", [&](const nlohmann::json& q) {
        withdrawals.fetch_add(1);
        {
            std::lock_guard<std::mutex> lk(invMutex);
            seenInvoice = (q.contains("params") && q["params"].is_object())
                              ? q["params"].value("invoiceNumber", std::string{}) : std::string{};
        }
        return R"({"method":"Withdrawal","params":{"responseCode":"0000","invoiceNumber":"77"},"error":false})";
    });
    CHECK(emu.Start(), "Withdrawal: емулятор стартував");
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "Withdrawal: Connect");

    ResultEnvelope w = drv.Withdrawal("77");
    {
        std::lock_guard<std::mutex> lk(invMutex);
        CHECK(w.ok && w.code == "OK" && withdrawals.load() == 1 && seenInvoice == "77",
              "Withdrawal: метод пішов на дріт з params.invoiceNumber");
    }
    ResultEnvelope e = drv.Withdrawal("");
    CHECK(!e.ok && e.code == "BAD_INPUT" && withdrawals.load() == 1,
          "Withdrawal: порожній invoiceNumber -> BAD_INPUT, на дріт нічого не пішло");
    drv.Disconnect();
    emu.Stop();
}

// RejectBoth під час Withdrawal (docs/architecture/ecrprivatjson.md §6.8): poller getLastStatMsgCode отримує
// methodNotImplemented, поки Withdrawal pending, і класифікатор завершує обидві доріжки з Unsupported +
// desync. Withdrawal уже був на дроті - доля скасування невідома, тож DESYNC (24 у фасаді), а не
// UNSUPPORTED (23, «X списано»). Детерміновано: термінал відповідає на Withdrawal пізніше за poller.
static void TestWithdrawalRejectBothIsDesync() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    std::atomic<bool> withdrawalPending{ false };
    std::atomic<bool> withdrawalAnswered{ false };
    std::atomic<int> rejectsDuringWithdrawal{ 0 };
    emu.OnRequest("Withdrawal", [&](const nlohmann::json&) {
        withdrawalPending.store(true);
        // Довше за інтервал poller'а (500 мс) з запасом: RejectBoth приходить раніше за відповідь.
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        withdrawalAnswered.store(true);
        return std::string(R"({"method":"Withdrawal","params":{"responseCode":"0000","invoiceNumber":"77"},"error":false})");
    });
    emu.OnRequest("ServiceMessage", [&](const nlohmann::json& q) -> std::string {
        const auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode" && withdrawalPending.load() && !withdrawalAnswered.load()) {
            rejectsDuringWithdrawal.fetch_add(1);
            return R"({"method":"ServiceMessage","params":{"msgType":"methodNotImplemented"},"error":false})";
        }
        if (mt == "getLastStatMsgCode")
            return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"0"},"error":false})";
        return "";
    });
    CHECK(emu.Start(), "WithdrawalRejectBoth: емулятор стартував");
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "WithdrawalRejectBoth: Connect");

    ResultEnvelope w = drv.Withdrawal("77");
    // Доказ стану (правило 2): Withdrawal завершився RejectBoth, а не відповіддю термінала - тією парою, якою
    // код розрізняє гілку: кадр methodNotImplemented пішов, поки Withdrawal pending (обидві доріжки зайняті),
    // і виклик повернувся ДО відповіді на Withdrawal (тобто primary завершив саме reject).
    const bool answeredAtReturn = withdrawalAnswered.load();
    CHECK(rejectsDuringWithdrawal.load() > 0 && !answeredAtReturn,
          "WithdrawalRejectBoth: стан - methodNotImplemented на poller при pending Withdrawal, відповіді ще не було");
    CHECK(!w.ok && w.code == "DESYNC",
          ("WithdrawalRejectBoth: RejectBoth під час Withdrawal -> DESYNC, не UNSUPPORTED (code=" + w.code + ")").c_str());
    drv.Disconnect();
    emu.Stop();
}

// Самозцілення Connecting без виконавця (docs/architecture/ecrprivatjson.md §6.8). Connecting, що ліг
// ПІСЛЯ того, як джоб відновлення поставив Ready і вийшов, сам себе не лікує: хук up уже
// відпрацював. У живому коді це гонка (таймаут Withdrawal проти Ping джоба), тут вікно
// відтворюється детерміновано швом MarkConnectingForTest. Ліки - гілка RECONNECTING в
// RefuseByLink: одна команда -> RECONNECTING -> Ready без нових команд.
static void TestConnectingSelfHeals() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    CHECK(emu.Start(), "SelfHealConnecting: емулятор стартував");
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(std::string("tcp://127.0.0.1:") + std::to_string(emu.Port())), "SelfHealConnecting: Connect");

    // Обрив -> джоб відновлення робить Ping -> Ready -> джоб виходить. Це «вже завершений джоб».
    emu.DropConnection();
    // Доказ кожного кроку підготовки (правило 2): без них «джоб уже завершився» лише припущення.
    CHECK(WaitFor([&]{ return !drv.IsReady(); }), "SelfHealConnecting: обрив зняв Ready");
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 20000), "SelfHealConnecting: джоб відновлення повернув Ready");
    const auto jobIdle = [&]{
        const JobState js = drv.RecoveryJobStateForTest();
        return js != JobState::Running && js != JobState::Interrupting;
    };
    CHECK(WaitFor(jobIdle), "SelfHealConnecting: джоб відновлення завершився");

    const int pingsBefore = st.pings.load();
    drv.MarkConnectingForTest();   // Connecting ліг запізно: виконавця немає
    // Доказ стану (testing-rules, правило 2): Connecting, а не Disconnected - тією парою, якою код
    // розрізняє стани в RefuseByLink (IsConnected() і IsReady()); «виконавця немає» - тим, на
    // чому відбивається EnsureRecoveryRunning (JobEngine::Start: Running/Interrupting).
    CHECK(drv.IsConnected() && !drv.IsReady() && jobIdle(),
          "SelfHealConnecting: стан Connecting при завершеному джобі відновлення");

    ResultEnvelope c = drv.CheckConnection();
    CHECK(!c.ok && c.code == "RECONNECTING", "SelfHealConnecting: команда під Connecting -> RECONNECTING");
    CHECK(WaitFor([&]{ return drv.IsReady(); }, 10000) && st.pings.load() > pingsBefore,
          "SelfHealConnecting: Ready відновлено Ping-ом без нових команд");
    drv.Disconnect();
    emu.Stop();
}

// Відповідність мерчанта (docs/architecture/ecrprivatjson.md §6.9). Поповнюється лише з успішних Purchase/StartPurchase,
// Refund її не поповнює, розбіжність видаляє запис (не перезаписує), відповідність переживає Close/Open.
// Захищає гроші: чек іншої каси спільного термінала не має зараховуватись як наш (match лише за збігу номера).
static void TestMerchantCheck() {
    struct Shared { std::mutex m; std::string purchaseMerchant = "TSTTTTTT"; std::string factsMerchant = "TSTTTTTT"; } sh;
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    std::atomic<bool> silentPurchase{ false };   // Purchase мовчить -> Timeout -> знімок долі зі справжнім наміром
    emu.OnRequest("Purchase", [&sh, &silentPurchase](const nlohmann::json&) {
        if (silentPurchase.load()) return std::string{};
        std::lock_guard<std::mutex> lk(sh.m);
        return std::string(R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"1","rrn":"1","merchant":")")
             + sh.purchaseMerchant + R"("},"error":false})";
    });
    emu.OnRequest("Refund", [](const nlohmann::json&) {
        return std::string(R"({"method":"Refund","params":{"responseCode":"0000","invoiceNumber":"2","rrn":"2","merchant":"REFMERCH"},"error":false})");
    });
    emu.OnRequest("GetReceiptInfo", [&sh](const nlohmann::json&) {
        std::lock_guard<std::mutex> lk(sh.m);
        return std::string(R"({"method":"GetReceiptInfo","params":{"responseCode":"0000","invoiceNumber":"9","rrn":"9","amount":"10.00","merchant":")")
             + sh.factsMerchant + R"("},"error":false})";
    });
    CHECK(emu.Start(), "MerchantCheck: емулятор стартував");
    const std::string conn = std::string("tcp://127.0.0.1:") + std::to_string(emu.Port());
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(conn), "MerchantCheck: Connect");
    drv.SetTargetKey(conn);

    auto setServer = [&](const std::string& purchaseMerchant, const std::string& factsMerchant) {
        std::lock_guard<std::mutex> lk(sh.m);
        sh.purchaseMerchant = purchaseMerchant; sh.factsMerchant = factsMerchant;
    };
    // Зафіксувати намір з індексом і дочекатися знімка resolved; повертає outcome.
    auto resolveFor = [&](const std::string& idx) -> nlohmann::json {
        drv.MarkPendingForTest("Purchase", "10.00", "TIMEOUT", idx);
        nlohmann::json oc;
        WaitFor([&]{ oc = OutcomeOf(drv); return oc.value("state", std::string{}) == "resolved"; });
        return oc;
    };
    const auto check = [](const nlohmann::json& oc) { return oc.value("merchantCheck", std::string{}); };
    const auto factsMerchant = [](const nlohmann::json& oc) {
        return (oc.contains("facts") && oc["facts"].is_object()) ? oc["facts"].value("merchant", std::string{}) : std::string{};
    };

    // unknown: відповідності ще немає. Доказ стану (правило 2): знімок resolved, facts.merchant є, індекс у наміру "2".
    auto oc = resolveFor("2");
    CHECK(oc.value("state", std::string{}) == "resolved" && factsMerchant(oc) == "TSTTTTTT"
          && oc["intent"].value("merchantIndex", std::string{}) == "2",
          "MerchantCheck: стан для unknown - resolved, facts.merchant є, intent.merchantIndex=2");
    CHECK(check(oc) == "unknown", "MerchantCheck: перша оплата за життя драйвера ще не було -> unknown");

    // match: успішна Purchase з merchantId 2 поповнює відповідність.
    auto pr = drv.Purchase("10.00", nlohmann::json{{"merchantId", "2"}});
    CHECK(pr.ok && pr.payload.value("merchant", std::string{}) == "TSTTTTTT", "MerchantCheck: Purchase merchantId 2 успішна, merchant=TSTTTTTT");
    oc = resolveFor("2");
    CHECK(factsMerchant(oc) == "TSTTTTTT" && check(oc) == "match", "MerchantCheck: facts.merchant збігся -> match");

    // mismatch: чек іншого мерчанта на тому ж індексі.
    setServer("TSTTTTTT", "OTHER000");
    oc = resolveFor("2");
    CHECK(factsMerchant(oc) == "OTHER000" && check(oc) == "mismatch", "MerchantCheck: facts.merchant інший -> mismatch");

    // Refund відповідність не поповнює: індекс 3 знає лише повернення, номер REFMERCH збігся б, якби поповнило.
    setServer("TSTTTTTT", "REFMERCH");
    auto rf = drv.Refund("5.00", "2", nlohmann::json{{"merchantId", "3"}});
    CHECK(rf.ok && rf.payload.value("merchant", std::string{}) == "REFMERCH", "MerchantCheck: Refund merchantId 3 успішне, merchant=REFMERCH");
    oc = resolveFor("3");
    CHECK(factsMerchant(oc) == "REFMERCH" && check(oc) == "unknown", "MerchantCheck: Refund не поповнює відповідність -> unknown");

    // Розбіжність номера видаляє запис: другий номер для індексу 2 не стає «правдою».
    setServer("CHANGED0", "CHANGED0");
    pr = drv.Purchase("10.00", nlohmann::json{{"merchantId", "2"}});
    CHECK(pr.ok && pr.payload.value("merchant", std::string{}) == "CHANGED0", "MerchantCheck: Purchase merchantId 2 віддала інший номер CHANGED0");
    oc = resolveFor("2");
    CHECK(factsMerchant(oc) == "CHANGED0" && check(oc) == "unknown", "MerchantCheck: розбіжність видалила запис, не перезаписала -> unknown");

    // Наступна Purchase (асинхронна) повертає номер у відповідність.
    CHECK(drv.StartPurchase("10.00", nlohmann::json{{"merchantId", "2"}}), "MerchantCheck: StartPurchase merchantId 2 стартувала");
    CHECK(WaitFor([&]{ return drv.OperationState() == JobState::Done; }), "MerchantCheck: StartPurchase завершилась");
    AcquiringReply asyncResult;   // непрочитаний успіх зупинив би наступну фінансову операцію (#105)
    CHECK(drv.TryGetOperationResult(asyncResult) && asyncResult.ok, "MerchantCheck: результат StartPurchase прочитано");
    oc = resolveFor("2");
    CHECK(factsMerchant(oc) == "CHANGED0" && check(oc) == "match", "MerchantCheck: StartPurchase поповнила відповідність -> match");

    // Відповідність переживає Close/Open (Подключить її не скидає).
    drv.Disconnect();
    CHECK(!drv.IsConnected(), "MerchantCheck: Disconnect виконано");
    CHECK(drv.Connect(conn), "MerchantCheck: повторний Connect");
    drv.SetTargetKey(conn);
    oc = resolveFor("2");
    CHECK(factsMerchant(oc) == "CHANGED0" && check(oc) == "match", "MerchantCheck: відповідність пережила Close/Open -> match");

    // Ключ відповідності прив'язаний до ОПЕРАЦІЇ, а не до поточної цілі: знімок наміру,
    // створеного під ціллю conn, після зміни цілі лишається match. Доказ стану - попередній CHECK: знімок
    // resolved, match, намір під conn.
    drv.SetTargetKey("tcp://other-terminal:2000");
    oc = OutcomeOf(drv);
    CHECK(oc.value("state", std::string{}) == "resolved" && check(oc) == "match",
          "MerchantCheck: зміна цілі після операції не міняє знімок наміру (ключ з наміру) -> match");
    drv.SetTargetKey(conn);

    // Робочий шлях intent.merchantIndex: справжня Purchase з merchantId 2, що обривається, без MarkPendingForTest.
    silentPurchase.store(true);
    auto lost = drv.Execute("Purchase",
        nlohmann::json{{"amount","10.00"},{"discount",""},{"merchantId","2"},{"facepay","false"}}, 1500);
    CHECK(!lost.ok && lost.code == "UNKNOWN_OUTCOME"
          && OutcomeObj(lost).value("intent", nlohmann::json::object()).value("merchantIndex", std::string{}) == "2",
          "MerchantCheck: обірвана Purchase merchantId 2 -> intent.merchantIndex=2 у знімку");

    drv.Disconnect();
    emu.Stop();
}

// ==================== Гроші на класі AcquiringOperation (план #100, Н1-Н6 і Н10) ====================
// Знімок тут чекаємо подією outcome або станом операції, а не InquireLastOutcome: той позначає факти
// відданими касі й сам відкриває гейт, тобто замаскував би саме ті дефекти, які тут ловимо.

static std::string EmuConn(const TerminalEmulator& emu) { return "tcp://127.0.0.1:" + std::to_string(emu.Port()); }

static bool WaitDone(EcrPrivatJsonDriver& drv) {
    return WaitFor([&]{ return drv.OperationState() == JobState::Done; });
}

// Н1 (#90): поки йде асинхронна оплата, жодна команда не доходить до доріжок і нічого не скидає.
static void TestCommandsDuringAsyncPurchase() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    std::atomic<bool> interrupted{ false };
    std::atomic<int> foreign{ 0 };       // чужі команди на дроті
    emu.OnRequest("ServiceMessage", [&](const nlohmann::json& q) -> std::string {
        const auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode")
            return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"6"},"error":false})";
        if (mt == "getMaskList") foreign.fetch_add(1);
        if (mt == "interrupt") {
            interrupted.store(true);
            return R"({"method":"ServiceMessage","params":{"msgType":"interruptTransmitted"},"error":false})";
        }
        return "";
    });
    // Клієнт устиг прикласти картку раніше за interrupt: оплату схвалено.
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        WaitFor([&]{ return interrupted.load(); }, 5000);
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"9","amount":"10.00"},"error":false})";
    });
    const auto other = [&foreign](const char* method) {
        return [&foreign, method](const nlohmann::json&) {
            foreign.fetch_add(1);
            return std::string(R"({"method":")") + method + R"(","params":{"responseCode":"0000"},"error":false})";
        };
    };
    emu.OnRequest("GetTerminalInfo", other("GetTerminalInfo"));
    emu.OnRequest("Audit", other("Audit"));
    CHECK(emu.Start(), "DuringAsync: емулятор стартував");

    EcrPrivatJsonDriver drv;
    std::atomic<int> states{ 0 }, results{ 0 };
    drv.SetEventHandler([&](const std::string& ev, const std::string&) {
        if (ev == "state")  states.fetch_add(1);
        if (ev == "result") results.fetch_add(1);
    });
    CHECK(drv.Connect(EmuConn(emu)) && drv.StartPurchase("10.00"), "DuringAsync: оплата стартувала");
    CHECK(WaitFor([&]{ return drv.LastStatus() == 6; }) && drv.OperationState() == JobState::Running,
          "DuringAsync: стан - оплата йде, статус 6 прочитано");

    drv.CancelOperation();
    const std::string info  = drv.Execute("GetTerminalInfo", nlohmann::json::object(), 3000).code;
    const std::string masks = drv.GetMaskList().code;
    const std::string audit = drv.Audit("0").code;
    const int status = drv.LastStatus();
    CHECK(info == "CONCURRENT" && masks == "CONCURRENT" && audit == "CONCURRENT",
          "DuringAsync: GetTerminalInfo, GetMaskList і Audit -> CONCURRENT");
    CHECK(status == 6 && states.load() == 1 && results.load() == 0,
          "DuringAsync: подій від них немає, СтатусТерминала цілий");
    CHECK(WaitDone(drv) && interrupted.load() && foreign.load() == 0,
          "DuringAsync: interrupt дійшов, чужих команд на дроті немає");

    CHECK(drv.Execute("GetTerminalInfo", nlohmann::json::object(), 3000).ok && drv.OperationState() == JobState::Done,
          "DuringAsync: після завершення звичайна команда проходить, непрочитаний результат лишається");
    AcquiringReply out;
    CHECK(drv.TryGetOperationResult(out) && out.ok && out.payload.value("invoiceNumber", std::string{}) == "9",
          "DuringAsync: результат саме асинхронної оплати");
    CHECK(drv.Execute("GetTerminalInfo", nlohmann::json::object(), 3000).ok && drv.OperationState() == JobState::Idle,
          "DuringAsync: прочитаний результат після звичайної команди не повертається, стан 0");
    drv.Disconnect();
    emu.Stop();
}

// Н2: факти з'ясовано у фоні, каса про них не знає - наступна оплата зупиняється рівно раз.
static void TestGateHoldsUnseenOutcome() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        if (st.purchases.fetch_add(1) > 0)
            return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"78"},"error":false})";
        emu.DropConnection();
        return "";
    });
    CHECK(emu.Start(), "UnseenOutcome: емулятор стартував");
    EcrPrivatJsonDriver drv;
    std::atomic<int> outcomes{ 0 };
    drv.SetEventHandler([&](const std::string& ev, const std::string&) { if (ev == "outcome") outcomes.fetch_add(1); });
    CHECK(drv.Connect(EmuConn(emu)), "UnseenOutcome: Connect");
    CHECK(OutcomeObj(drv.Purchase("100.51")).value("state", std::string{}) == "pending", "UnseenOutcome: обрив -> 17, доля «очікує»");
    CHECK(WaitFor([&]{ return outcomes.load() == 1; }, 20000), "UnseenOutcome: стан - фонове з'ясування завершене (подія outcome)");

    const ResultEnvelope held = drv.Purchase("5.00");
    const auto oc = OutcomeObj(held);
    CHECK(held.code == "UNKNOWN_OUTCOME" && oc.value("state", std::string{}) == "resolved"
          && oc["facts"].is_object() && oc["facts"].value("rrn", std::string{}) == "555000111" && st.purchases.load() == 1,
          "UnseenOutcome: перша оплата -> 17 з фактами, на дріт не пішла");
    const auto says = [&](const char* text) { return held.description.find(text) != std::string::npos; };
    CHECK(says("попередньої") && says("100.51") && says("77") && says("0000")
          && !says("завершен") && !says("завершил") && !says("схвален") && !says("відхилен"),
          "UnseenOutcome: текст дає дані термінала й не каже, чим скінчилась операція");
    CHECK(drv.Purchase("5.00").ok && st.purchases.load() == 2, "UnseenOutcome: друга оплата проходить");
    drv.Disconnect();
    emu.Stop();
}

// Н3 (#105): незабраний схвалений результат зупиняє наступну оплату рівно раз, також після Отключить/Подключить.
static void TestUnreadResultHoldsGate() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [&st](const nlohmann::json&) {
        st.purchases.fetch_add(1);
        return R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"42","amount":"100.51"},"error":false})";
    });
    CHECK(emu.Start(), "UnreadResult: емулятор стартував");
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(EmuConn(emu)), "UnreadResult: Connect");
    for (const bool reconnect : { false, true }) {
        for (const bool async : { false, true }) {
            const std::string how = std::string(reconnect ? " (перепідключення, " : " (")
                                  + (async ? "StartPurchase)" : "Purchase)");
            const std::string id = "unread" + how;
            const int before = st.purchases.load();
            drv.SetRequestId(id, false);
            CHECK(drv.StartPurchase("100.51") && WaitDone(drv) && st.purchases.load() == before + 1,
                  ("UnreadResult: стан - оплата завершена, результат не прочитано" + how).c_str());
            if (reconnect) {
                drv.Disconnect();
                CHECK(drv.Connect(EmuConn(emu)) && drv.OperationState() == JobState::Done,
                      ("UnreadResult: результат переживає перепідключення" + how).c_str());
            }
            drv.SetRequestId("next", false);
            AcquiringReply held;
            if (!async) held = drv.Purchase("100.51");
            else if (drv.StartPurchase("100.51") && WaitDone(drv)) drv.TryGetOperationResult(held);
            const auto oc = OutcomeObj(held);
            CHECK(held.code == "UNKNOWN_OUTCOME" && oc.value("state", std::string{}) == "resolved"
                  && oc.value("factsOk", false) && oc.value("reason", std::string("?")).empty()
                  && oc.value("intent", nlohmann::json::object()).value("requestId", std::string{}) == id
                  && st.purchases.load() == before + 1,
                  ("UnreadResult: наступна оплата -> 17 з фактами першої, на дріт не пішла" + how).c_str());
            if (!async) CHECK(drv.OperationState() == JobState::Idle,
                              ("UnreadResult: факти віддано з 17, старий результат не повертається" + how).c_str());
            CHECK(drv.Purchase("100.51").ok && st.purchases.load() == before + 2,
                  ("UnreadResult: далі оплата проходить" + how).c_str());
        }
    }
    drv.Disconnect();
    emu.Stop();
}

// Н4: «конверт -> розв'язка». Чи могли рухатись гроші (розв'язка є) і чи можна факти зарахувати (factsOk).
static void TestResolutionMatrix() {
    using D = EcrPrivatJsonDriver;
    const auto answer = [](const nlohmann::json& params, bool error) {
        const std::string frame = nlohmann::json{ { "method", "Purchase" }, { "params", params }, { "error", error } }.dump();
        return D::MapResult(RequestResult{ RequestStatus::Response, Bytes(frame) }, "Purchase");
    };
    const auto rejected = [](RequestStatus status) { return D::MapResult(RequestResult{ status, {} }, "Purchase"); };
    const auto withAmount = [](const char* rc) { return nlohmann::json{ { "responseCode", rc }, { "amount", "7.00" } }; };

    enum Expect { Refused, Credit, Review };   // розв'язки немає; factsOk:true; factsOk:false
    const struct { const char* name; ResultEnvelope env; Expect expect; const char* code; } answers[] = {
        { "0000 із сумою",               answer(withAmount("0000"), false), Credit, "OK" },
        { "0000 без суми",               answer({ { "responseCode", "0000" } }, false), Review, "OK" },
        { "0000 з іншою сумою",          answer({ { "responseCode", "0000" }, { "amount", "6.00" } }, false), Review, "OK" },
        { "без коду",                    answer({ { "amount", "7.00" } }, false), Review, "OK" },
        { "0010",                        answer(withAmount("0010"), false), Review, "PARTIAL_APPROVED" },
        { "0010 з error:true",           answer(withAmount("0010"), true),  Review, "BANK_DECLINED" },
        { "0000 з error:true",           answer(withAmount("0000"), true),  Review, "TERMINAL_ERROR" },
        { "0005 з error:false",          answer(withAmount("0005"), false), Review, "BANK_DECLINED" },
        { "нечисловий код",              answer(withAmount("OK"), false),   Review, "BAD_RESPONSE" },
        { "нечисловий код, error:true",  answer(withAmount("OK"), true),    Review, "TERMINAL_ERROR" },
        { "нерозібраний кадр",           D::MapResult(RequestResult{ RequestStatus::Response, Bytes("{не json") }, "Purchase"),
                                                                            Review, "BAD_RESPONSE" },
        { "1008",                        answer(withAmount("1008"), true),  Review, "TERMINAL_ERROR" },
        { "0005",                        answer(withAmount("0005"), true),  Refused, "" },
        { "1001",                        answer(withAmount("1001"), true),  Refused, "" },
        { "1004",                        answer(withAmount("1004"), true),  Refused, "" },
        { "DEVICE_BUSY",                 rejected(RequestStatus::Busy),        Refused, "" },
        { "UNSUPPORTED",                 rejected(RequestStatus::Unsupported), Refused, "" },
        { "CONCURRENT",                  rejected(RequestStatus::Concurrent),  Refused, "" },
    };
    for (const auto& c : answers) {
        const auto r = D::ResolutionOf(c.env, D::FactsOrigin::Answer, "7.00", true);
        CHECK(c.expect == Refused ? !r.has_value()
                                  : r.has_value() && r->factsOk == (c.expect == Credit) && r->factsCode == c.code
                                    && r->facts == c.env.payload,
              (std::string("Resolution: відповідь ") + c.name
               + (c.expect == Refused ? " -> розв'язки немає" : c.expect == Credit ? " -> factsOk:true" : " -> factsOk:false")).c_str());
    }

    const struct { const char* rc; bool ok; const char* code; } receipts[] = {
        { "0010", false, "PARTIAL_APPROVED" }, { "10", false, "PARTIAL_APPROVED" },
        { "0000", true, "OK" }, { "0005", true, "OK" } };
    for (const auto& c : receipts) {
        const auto env = D::MapResult(Frame(c.rc, false), "GetReceiptInfo");
        const auto r = D::ResolutionOf(env, D::FactsOrigin::Receipt, {}, true);
        CHECK(r.has_value() && r->factsOk == c.ok && r->factsCode == c.code && r->facts == env.payload,
              (std::string("Resolution: чек фону ") + c.rc + (c.ok ? " -> factsOk:true" : " -> factsOk:false, PARTIAL_APPROVED")).c_str());
    }
}

// ==================== Вердикт (спека стандарту §5.1.2-§5.1.3) ====================

static bool NoResultFields(const AcquiringJudgement& j) {
    for (const std::string* s : { &j.rrn, &j.invoiceNumber, &j.approvalCode, &j.pan, &j.dateTime, &j.terminalId,
                                  &j.merchantId, &j.receiptText, &j.reference.rrn, &j.reference.approvalCode,
                                  &j.reference.invoiceNumber, &j.reference.terminalId })
        if (!s->empty()) return false;
    return !j.amount;
}

// Усі поля - зі зразка ReceiptParams; посилання - лише в оплати й лише RRN (§5.3.2). Суму звіряє рядок таблиці.
static bool HasResultFields(const AcquiringJudgement& j, bool sale) {
    return j.rrn == "555000111" && j.invoiceNumber == "77" && j.approvalCode == "A12345" && j.pan == "473100******9838"
        && j.dateTime == "2026-12-24T12:00:30" && j.terminalId == "TSTSALE2" && j.merchantId == "TSTTTTTT"
        && j.receiptText == "текст чека" && j.reference.rrn == (sale ? j.rrn : "")
        && j.reference.approvalCode.empty() && j.reference.invoiceNumber.empty() && j.reference.terminalId.empty();
}

static nlohmann::json ReceiptParams(const nlohmann::json& changes) {
    nlohmann::json p = { { "responseCode", "0000" }, { "amount", "100.50" }, { "rrn", "555000111" }, { "invoiceNumber", "77" },
        { "approvalCode", "A12345" }, { "pan", "4731001234569838" }, { "date", "24.12.2026" }, { "time", "12:00:30" },
        { "terminalId", "TSTSALE2" }, { "merchant", "TSTTTTTT" }, { "receipt", "текст чека" }, { "txnType", "1" } };
    for (const auto& [key, value] : changes.items()) {
        if (value.is_discarded()) p.erase(key);
        else p[key] = value;
    }
    return p;
}

static AcquiringIntent JudgedIntent(const char* method, const char* amount, const char* merchantIndex = "") {
    AcquiringIntent intent;
    intent.method = method;
    intent.amount = amount;
    intent.fields = { { "merchantIndex", merchantIndex } };
    std::tm started{};
    started.tm_year = 126; started.tm_mon = 11; started.tm_mday = 24; started.tm_hour = 12; started.tm_isdst = -1;
    intent.startedAt = std::chrono::system_clock::from_time_t(std::mktime(&started));
    return intent;
}

static ResultEnvelope AnswerEnvelope(const char* method, const nlohmann::json& params, bool error) {
    const std::string frame = nlohmann::json{ { "method", method }, { "params", params }, { "error", error } }.dump();
    return EcrPrivatJsonDriver::MapResult(RequestResult{ RequestStatus::Response, Bytes(frame) }, method);
}

static AcquiringJudgement JudgeAnswerOf(const AcquiringIntent& intent, const ResultEnvelope& env) {
    using D = EcrPrivatJsonDriver;
    const AcquiringOutcome outcome = D::AnswerOutcome(env, intent.amount);
    AcquiringMarks marks;
    marks.moneyUntouched = outcome.refused;   // так ознаку ставить клас
    return D::JudgementOf({ AcquiringEvidence::Source::Answer, intent, &env, outcome.resolution ? &*outcome.resolution : nullptr,
                            marks, true }, "unknown", {});
}

static void TestJudgeAnswer() {
    constexpr auto Approved = AcquiringVerdict::Approved;
    constexpr auto Rejected = AcquiringVerdict::Rejected;
    constexpr auto Review = AcquiringVerdict::Review;

    const nlohmann::json missing(nlohmann::json::value_t::discarded);
    enum Sum { Same, Other, Garbage, Unnamed };   // усе, крім Same, - автоскасування
    const struct { const char* name; nlohmann::json amount; const char* requested; Sum sum; long long kopecks; } sums[] = {
        { "100.50", "100.50", "100.50", Same, 10050 },
        { "кома", "100,50", "100.50", Same, 10050 },
        { "пробіли", " 1 000.50 ", "1000.50", Same, 100050 },
        { "нерозривний пробіл", "1\xC2\xA0" "000.50", "1000.50", Same, 100050 },
        { "вузький нерозривний пробіл", "1\xE2\x80\xAF" "000.50", "1000.50", Same, 100050 },
        { "один знак дробу", "1000.0", "1000.00", Same, 100000 },
        { "ціле у гривнях", "350", "350.00", Same, 35000 },
        { "число JSON", 100.5, "100.50", Same, 10050 },
        { "без цілої частини", ".50", "0.50", Same, 50 },
        { "без дробової частини", "100.", "100.00", Same, 10000 },
        { "сам роздільник", ".", "100.50", Garbage, 0 },
        { "поля немає", missing, "100.50", Unnamed, 0 },
        { "порожньо", "", "100.50", Unnamed, 0 },
        { "самі пробіли", " \xC2\xA0 ", "100.50", Unnamed, 0 },
        { "null", nullptr, "100.50", Unnamed, 0 },
        { "менша", "50.00", "100.50", Other, 5000 },
        { "більша", "200,00", "100.50", Other, 20000 },
        { "інше ціле", "5000", "100.50", Other, 500000 },
        { "копійки без роздільника", "10050", "100.50", Other, 1005000 },
        { "копійки з роздільником", "10050.00", "100.50", Other, 1005000 },
        { "копійки числом JSON", 10050.0, "100.50", Other, 1005000 },
        { "нуль", "0", "100.50", Garbage, 0 },
        { "три знаки дробу", "100.505", "100.50", Garbage, 0 },
        { "крапка між тисячами", "1.000", "1000.00", Garbage, 0 },
        { "від'ємна", "-100.50", "100.50", Garbage, 0 },
        { "сміття", "100.50 грн", "100.50", Garbage, 0 },
        { "true", true, "100.50", Garbage, 0 },
        { "об'єкт", nlohmann::json::object(), "100.50", Garbage, 0 },
        { "масив", nlohmann::json::array({ "100.50" }), "100.50", Garbage, 0 },
    };
    for (const auto& s : sums) {
        const AcquiringJudgement j = JudgeAnswerOf(JudgedIntent("Purchase", s.requested),
            AnswerEnvelope("Purchase", ReceiptParams({ { "amount", s.amount } }), false));
        CHECK(j.verdict == (s.sum == Same ? Approved : Review) && !j.cashierMayConfirm
              && j.amount.value_or(0) == s.kopecks && HasResultFields(j, true)
              && j.otherAmountConfirmed == (s.sum != Same) && j.amountText.empty() == (s.sum != Garbage),
              (std::string("Вердикт, сума: ") + s.name + ": " + j.description).c_str());
    }

    const auto purchase = [](const nlohmann::json& changes, bool error = false) {
        return AnswerEnvelope("Purchase", ReceiptParams(changes), error);
    };
    const auto status = [](RequestStatus s) { return EcrPrivatJsonDriver::MapResult(RequestResult{ s, {} }, "Purchase"); };
    const struct {
        const char* name; const char* method; ResultEnvelope env;
        AcquiringVerdict verdict; long long kopecks; const char* text;   // 0 - поля й посилання порожні
        bool confirmed = false;
    } rows[] = {
        { "повернення", "Refund", AnswerEnvelope("Refund", ReceiptParams({ { "txnType", "2" } }), false), Approved, 10050, "Повернення проведено" },
        { "повернення на іншу суму", "Refund", AnswerEnvelope("Refund", ReceiptParams({ { "amount", "50.00" } }), false), Review, 5000, "50.00 грн, запитано 100.50", true },
        { "0010", "Purchase", purchase({ { "responseCode", "0010" }, { "amount", "50.00" } }), Review, 5000, "50.00 грн, запитано 100.50", true },
        { "відмова банку", "Purchase", purchase({ { "responseCode", "0005" } }, true), Rejected, 0, "Банк відхилив" },
        { "скасовано на терміналі", "Purchase", purchase({ { "responseCode", "1001" } }, true), Rejected, 0, "скасовано" },
        { "термінал зайнятий", "Purchase", status(RequestStatus::Busy), Rejected, 0, "зайнятий" },
        { "UNSUPPORTED після відправки", "Purchase", status(RequestStatus::Unsupported), Review, 0, "однозначної" },
        { "1008", "Purchase", purchase({ { "responseCode", "1008" } }, true), Review, 0, "код 1008" },
        { "protocolViolation", "Purchase", purchase({ { "responseCode", "0005" } }), Review, 0, "код 0005" },
        { "нечисловий код", "Purchase", purchase({ { "responseCode", "ABCD" } }), Review, 0, "однозначної" },
        { "error:true з кодом 0000", "Purchase", purchase({}, true), Review, 0, "однозначної" },
    };
    for (const auto& r : rows) {
        const AcquiringJudgement j = JudgeAnswerOf(JudgedIntent(r.method, "100.50"), r.env);
        CHECK(j.verdict == r.verdict && !j.cashierMayConfirm && j.requested == 10050 && j.amount.value_or(0) == r.kopecks
              && (r.kopecks ? HasResultFields(j, std::string(r.method) == "Purchase") : NoResultFields(j))
              && j.otherAmountConfirmed == r.confirmed && j.amountText.empty() && j.description.find(r.text) != std::string::npos,
              (std::string("Вердикт, відповідь: ") + r.name + ": " + j.description).c_str());
    }
}

static void TestJudgeReceipt() {
    using D = EcrPrivatJsonDriver;
    using State = D::LastReceipt::State;
    const D::LastReceipt none{}, unknown{ State::Unknown, {}, {} };
    const auto known = [](const char* rrn, const char* number) { return D::LastReceipt{ State::Known, rrn, number }; };
    const auto receipt = [](const nlohmann::json& changes, bool error = false) {
        return AnswerEnvelope("GetReceiptInfo", ReceiptParams(changes), error);
    };
    const ResultEnvelope busy = ResultEnvelope::Fail("TERMINAL_BUSY", "");

    enum Who { Similar, Cashier, Operator };   // чек схожий, поля заповнено; поля порожні
    const struct {
        const char* name; ResultEnvelope env; D::LastReceipt before; Who who; std::vector<std::string> texts;
        const char* method = "Purchase"; const char* index = ""; const char* merchant = "unknown"; bool sameTarget = true;
    } rows[] = {
        { "усі перевірки пройдено", receipt({}), known("555000110", "76"), Similar, { "схожий", "100.50 грн", "24.12.2026 12:00:30" } },
        { "пам'яті немає", receipt({}), none, Similar, { "схожий" } },
        { "повернення, тип числом", receipt({ { "txnType", 2 } }), none, Similar, { "схожий" }, "Refund" },
        { "1: код", receipt({ { "responseCode", "0005" } }), none, Cashier, { "код чека 0005" } },
        { "1: сума", receipt({ { "amount", "50.00" } }), none, Cashier, { "50.00 грн замість 100.50" } },
        { "1: суму не названо", receipt({ { "amount", "" } }), none, Cashier, { "суму чека не названо" } },
        { "1: сума копійками", receipt({ { "amount", "10050" } }), none, Cashier, { "10050.00 грн замість 100.50" } },
        { "1: суму не розібрано", receipt({ { "amount", "1.000" } }), none, Cashier, { "не розпізнано: \"1.000\"" } },
        { "2: тип", receipt({ { "txnType", "3" } }), none, Cashier, { "тип чека 3" } },
        { "2: тип повернення N950 для оплати", receipt({ { "txnType", "5" } }), none, Cashier, { "тип чека 5" } },
        { "2: типу немає", receipt({ { "txnType", nullptr } }), none, Cashier, { "тип чека не названо" } },
        { "2: тип повернення N950", receipt({ { "txnType", "5" } }), none, Similar, { "схожий" }, "Refund" },
        { "2: тип оплати для повернення", receipt({}), none, Cashier, { "тип чека 1" }, "Refund" },
        { "3: ті самі RRN і номер", receipt({}), known("555000111", "77"), Cashier, { "це чек попередньої оплати" } },
        { "3: той самий RRN, номер інший", receipt({}), known("555000111", "76"), Cashier, { "це чек попередньої оплати" } },
        { "3: той самий RRN, номера немає", receipt({}), known("555000111", ""), Cashier, { "це чек попередньої оплати" } },
        { "3: той самий номер, RRN різні", receipt({}), known("555000110", "77"), Similar, { "схожий" } },
        { "3: той самий номер, RRN немає", receipt({}), known("", "77"), Cashier, { "це чек попередньої оплати" } },
        { "3: порівняти нічого", receipt({ { "invoiceNumber", "" } }), known("", "76"), Cashier, { "попередню операцію теж не з'ясовано" } },
        { "3: попередній чек невідомий", receipt({}), unknown, Cashier, { "попередню операцію теж не з'ясовано" } },
        { "4: межа допуску", receipt({ { "time", "11:55:00" } }), none, Similar, { "11:55:00", "може бути від попередньої оплати" } },
        { "4: давніший", receipt({ { "time", "11:54:59" } }), none, Cashier, { "давніший", "11:54:59", "може бути від попередньої оплати" } },
        { "4: час не розібрано", receipt({ { "time", "1200" } }), none, Cashier, { "час чека не розпізнано", "24.12.2026 1200" } },
        { "кілька розбіжностей", receipt({ { "responseCode", "0005" }, { "amount", "50.00" }, { "txnType", "2" }, { "time", "10:00:00" } }),
          known("555000111", "77"), Cashier, { "код чека 0005", "50.00 грн", "тип чека 2", "це чек попередньої оплати", "давніший" } },
        { "5: мерчант збігся", receipt({}), none, Similar, { "схожий" }, "Purchase", "1", "match" },
        { "5: інший мерчант", receipt({}), none, Operator, { "іншому мерчанту" }, "Purchase", "1", "mismatch" },
        { "5: мерчант невідомий", receipt({}), none, Operator, { "Не доведено" }, "Purchase", "1", "unknown" },
        { "6: інша ціль, чек несхожий", receipt({ { "amount", "50.00" } }), none, Operator, { "Підключення змінено" }, "Purchase", "", "unknown", false },
        { "часткове схвалення", receipt({ { "responseCode", "0010" } }), none, Operator, { "часткове" } },
        { "чека немає", busy, none, Operator, { "не віддав" } },
        { "помилка запиту чека", receipt({ { "responseCode", "1004" } }, true), none, Operator, { "не віддав" } },
        { "чек без реквізитів", receipt({ { "amount", "" }, { "rrn", "" }, { "invoiceNumber", "" } }), none, Operator, { "не віддав" } },
    };
    for (const auto& r : rows) {
        const AcquiringIntent intent = JudgedIntent(r.method, "100.50", r.index);
        const auto resolution = D::ResolutionOf(r.env, D::FactsOrigin::Receipt, {}, true);
        const AcquiringJudgement j = D::JudgementOf({ AcquiringEvidence::Source::Resolved, intent, nullptr, &*resolution, {},
                                                      r.sameTarget }, r.merchant, r.before);
        const bool fields = r.who != Similar ? NoResultFields(j)
            : j.amount == 10050 && j.rrn == "555000111" && j.reference.rrn == (intent.method == "Purchase" ? j.rrn : "");
        const bool texts = std::all_of(r.texts.begin(), r.texts.end(),
            [&](const std::string& t) { return j.description.find(t) != std::string::npos; });
        CHECK(j.verdict == AcquiringVerdict::Review && j.cashierMayConfirm == (r.who != Operator) && fields && texts
              && !j.otherAmountConfirmed && j.amountText.empty(),
              (std::string("Вердикт, чек після обриву: ") + r.name + ": " + j.description).c_str());
    }

    const AcquiringIntent sale = JudgedIntent("Purchase", "100.50");
    const AcquiringJudgement pending = D::JudgementOf({ AcquiringEvidence::Source::Pending, sale }, "unknown", none);
    CHECK(pending.verdict == AcquiringVerdict::Pending && !pending.cashierMayConfirm && NoResultFields(pending)
          && !pending.description.empty(), "Вердикт: доля ще невідома - pending");
}

// Інваріант 5: чек, уже показаний касі, не стає «схожим» для наступної операції.
static void TestShownReceiptNotReused() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string { emu.DropConnection(); return ""; });
    std::atomic<int> receipt{ 1 };
    emu.OnRequest("GetReceiptInfo", [&](const nlohmann::json&) {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        char date[16], time[16];
        std::strftime(date, sizeof(date), "%d.%m.%Y", &local);
        std::strftime(time, sizeof(time), "%H:%M:%S", &local);
        return nlohmann::json{ { "method", "GetReceiptInfo" }, { "error", false }, { "params", {
            { "responseCode", "0000" }, { "amount", "100.51" }, { "txnType", "1" }, { "date", date }, { "time", time },
            { "rrn", "55500011" + std::to_string(receipt.load()) }, { "invoiceNumber", "7" } } } }.dump();
    });
    CHECK(emu.Start(), "ShownReceipt: емулятор стартував");
    EcrPrivatJsonDriver drv;
    std::atomic<int> outcomes{ 0 };
    drv.SetEventHandler([&](const std::string& ev, const std::string&) { if (ev == "outcome") outcomes.fetch_add(1); });
    CHECK(drv.Connect(EmuConn(emu)), "ShownReceipt: Connect");
    int interrupted = 0;
    const auto interrupt = [&] {
        const bool lost = drv.Purchase("100.51").code == "UNKNOWN_OUTCOME";
        CHECK(WaitFor([&]{ return outcomes.load() == interrupted + 1; }, 20000) && lost,
              "ShownReceipt: стан - оплата обірвалась, долю з'ясовано");
        ++interrupted;
        return drv.InquireLastOutcome().judgement;   // заразом віддає факти: наступну оплату гейт пустить
    };
    const auto cashier = [](const AcquiringJudgement& j, const char* text) {
        return j.verdict == AcquiringVerdict::Review && j.cashierMayConfirm && j.description.find(text) != std::string::npos;
    };

    const AcquiringJudgement first = interrupt();
    CHECK(cashier(first, "схожий") && first.amount == 10051 && first.reference.rrn == "555000111",
          ("ShownReceipt: перший чек схожий, поля заповнено: " + first.description).c_str());
    const AcquiringJudgement same = interrupt();
    CHECK(cashier(same, "це чек попередньої оплати") && NoResultFields(same),
          ("ShownReceipt: той самий чек удруге - поля порожні: " + same.description).c_str());

    st.statusCode.store(10);
    drv.SetOutcomeTimingForTest(/*idleWaitMs=*/300, /*syncWaitMs=*/8000);
    const AcquiringJudgement busy = interrupt();
    CHECK(!busy.cashierMayConfirm && NoResultFields(busy) && busy.diagnostic.value("factsCode", std::string{}) == "TERMINAL_BUSY",
          "ShownReceipt: стан - третя оплата скінчилась без чека (TERMINAL_BUSY)");
    st.statusCode.store(0);
    drv.SetOutcomeTimingForTest(120000, 8000);
    receipt.store(2);
    const AcquiringJudgement next = interrupt();
    CHECK(cashier(next, "попередню операцію теж не з'ясовано") && NoResultFields(next),
          ("ShownReceipt: чек після нез'ясованої операції - поля порожні: " + next.description).c_str());

    // Оплата на іншому терміналі не робить чек першого «новим».
    TerminalEmulator other; EmuBase otherState; BaseHandlers(other, otherState);
    other.OnRequest("Purchase", [](const nlohmann::json&) {
        return R"({"method":"Purchase","params":{"responseCode":"0000","amount":"100.51","rrn":"900000001","invoiceNumber":"1"},"error":false})";
    });
    CHECK(other.Start() && drv.Connect(EmuConn(other)) && drv.Purchase("100.51").ok && drv.Connect(EmuConn(emu)),
          "ShownReceipt: стан - оплату проведено на другому терміналі, знову підключено перший");
    const AcquiringJudgement back = interrupt();
    CHECK(cashier(back, "попередню операцію теж не з'ясовано") && NoResultFields(back),
          ("ShownReceipt: чек, показаний до зміни термінала, - поля порожні: " + back.description).c_str());
    drv.Disconnect();
    other.Stop();
    emu.Stop();
}

/// Сума прямого класу з часткою копійки або не в тому записі: BAD_INPUT, на дроті нічого (спека стандарту §5.2.4).
static void TestFractionalAmount() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    std::atomic<int> commands{ 0 };
    std::mutex sentMutex;
    std::string sent;   // сума на дроті
    for (const char* method : { "Purchase", "Refund" })
        emu.OnRequest(method, [&, method](const nlohmann::json& q) {
            { std::lock_guard<std::mutex> lk(sentMutex); sent = q["params"].value("amount", std::string{}); }
            commands.fetch_add(1);
            return nlohmann::json{ { "method", method }, { "error", false },
                { "params", { { "responseCode", "0000" }, { "amount", "100.50" }, { "rrn", "1" }, { "invoiceNumber", "1" } } } }.dump();
        });
    CHECK(emu.Start(), "Fractional: емулятор стартував");
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(EmuConn(emu)), "Fractional: Connect");
    const auto async = [&](bool started) {
        AcquiringReply reply;
        CHECK(started && WaitDone(drv) && drv.TryGetOperationResult(reply), "Fractional: асинхронна команда завершилась");
        return reply;
    };
    const char* const fraction = "не більше двох знаків після коми";
    const char* const record = "записано не так";
    const std::pair<std::string, const char*> refused[] = { { "100.504", fraction }, { "100,505", fraction },
                                                            { "100.500", record }, { "1 000.00", record } };
    for (const auto& [amount, text] : refused) {
        const struct { const char* what; AcquiringReply reply; } rows[] = {
            { "оплата", drv.Purchase(amount) }, { "повернення", drv.Refund(amount, "123456") },
            { "НачатьОплату", async(drv.StartPurchase(amount)) }, { "НачатьВозврат", async(drv.StartRefund(amount, "123456")) } };
        for (const auto& r : rows)
            CHECK(!r.reply.ok && r.reply.code == "BAD_INPUT" && r.reply.judgement.verdict == AcquiringVerdict::Rejected
                  && r.reply.description.find(text) != std::string::npos,
                  ("Fractional: " + amount + ", " + r.what + " -> BAD_INPUT: " + r.reply.ToJson().dump()).c_str());
    }
    CHECK(commands.load() == 0, "Fractional: на дроті нічого");
    int passed = 0;
    for (const char* amount : { "100,50", "100.50", "100" }) {
        const bool ok = drv.Purchase(amount).ok;
        std::lock_guard<std::mutex> lk(sentMutex);
        CHECK(ok && commands.load() == ++passed && sent == amount, (std::string("Fractional: «") + amount + "» іде як є").c_str());
    }
    drv.Disconnect();
    emu.Stop();
}

// Н5: відмова НачатьОплату (немає зв'язку, слот зайнятий) спалює ідентифікатор: до чужої команди він не доживає.
static void TestRefusedStartBurnsRequestId() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    std::atomic<bool> release{ false };
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        st.purchases.fetch_add(1);
        WaitFor([&]{ return release.load(); }, 5000);
        emu.DropConnection();
        return "";
    });
    CHECK(emu.Start(), "BurnedId: емулятор стартував");
    EcrPrivatJsonDriver drv;
    std::atomic<int> outcomes{ 0 };
    drv.SetEventHandler([&](const std::string& ev, const std::string&) { if (ev == "outcome") outcomes.fetch_add(1); });
    const auto requestId = [](const ResultEnvelope& env) {
        return OutcomeObj(env).value("intent", nlohmann::json::object()).value("requestId", std::string("<немає>"));
    };

    drv.SetRequestId("no-link", false);
    CHECK(!drv.IsConnected() && !drv.StartPurchase("1.00"), "BurnedId: без зв'язку -> Ложь");
    CHECK(drv.Connect(EmuConn(emu)) && drv.StartPurchase("2.00"), "BurnedId: оплата без сеттера стартувала");
    CHECK(WaitFor([&]{ return st.purchases.load() == 1; }) && drv.OperationState() == JobState::Running,
          "BurnedId: стан - слот зайнято оплатою на дроті");
    drv.SetRequestId("busy", false);
    CHECK(!drv.StartPurchase("3.00"), "BurnedId: під зайнятий слот -> Ложь");
    release.store(true);
    AcquiringReply first;
    CHECK(WaitDone(drv) && drv.TryGetOperationResult(first) && requestId(first).empty(),
          "BurnedId: ідентифікатор відмови без зв'язку не прилип");
    CHECK(WaitFor([&]{ return outcomes.load() == 1; }, 20000) && drv.InquireLastOutcome().code == "UNKNOWN_OUTCOME",
          "BurnedId: долю першої з'ясовано й віддано, гейт відкрито");
    CHECK(requestId(drv.Purchase("4.00")).empty() && st.purchases.load() == 2,
          "BurnedId: ідентифікатор відмови під зайнятий слот не прилип");
    drv.Disconnect();
    emu.Stop();
}

// Н6: невідома доля оплати не забороняє закрити зміну.
static void TestVerifyUnderPending() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);                         // термінал зайнятий: доля лишається «очікує»
    std::atomic<int> verifies{ 0 };
    emu.OnRequest("Verify", [&verifies](const nlohmann::json&) {
        verifies.fetch_add(1);
        return R"({"method":"Verify","params":{"responseCode":"0000","receipt":"Z"},"error":false})";
    });
    CHECK(emu.Start(), "VerifyPending: емулятор стартував");
    EcrPrivatJsonDriver drv;
    CHECK(drv.Connect(EmuConn(emu)), "VerifyPending: Connect");
    drv.MarkPendingForTest("Purchase", "1.00", "TIMEOUT");
    CHECK(OutcomeOf(drv).value("state", std::string{}) == "pending", "VerifyPending: стан - доля «очікує»");
    CHECK(drv.Verify().ok && verifies.load() == 1, "VerifyPending: Verify дійшов до термінала");
    CHECK(OutcomeOf(drv).value("state", std::string{}) == "pending", "VerifyPending: доля все ще «очікує»");
    drv.Disconnect();
    emu.Stop();
}

// Н10: Подключить само будить з'ясування долі, що лишилась «очікує» до Отключить.
static void TestConnectResumesPending() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    st.statusCode.store(10);
    emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string { emu.DropConnection(); return ""; });
    CHECK(emu.Start(), "ResumePending: емулятор стартував");
    EcrPrivatJsonDriver drv;
    std::atomic<int> outcomes{ 0 };
    drv.SetEventHandler([&](const std::string& ev, const std::string&) { if (ev == "outcome") outcomes.fetch_add(1); });
    CHECK(drv.Connect(EmuConn(emu)), "ResumePending: Connect");
    CHECK(OutcomeObj(drv.Purchase("100.51")).value("state", std::string{}) == "pending", "ResumePending: обрив -> 17, доля «очікує»");
    drv.Disconnect();
    CHECK(outcomes.load() == 0 && !drv.IsConnected(), "ResumePending: стан - відключено, долю не з'ясовано");
    st.statusCode.store(0);
    CHECK(drv.Connect(EmuConn(emu)) && WaitFor([&]{ return outcomes.load() == 1; }),
          "ResumePending: після Подключить подія outcome приходить без жодного запиту знімка");
    drv.Disconnect();
    emu.Stop();
}

// ==================== Транскрипт «кадр <-> подія» (план #100, задача 1) ====================
//
// Еталон знято на драйвері ДО переведення на клас AcquiringOperation: для кас, що вже працюють, це
// доказ, що на дроті й у подіях нічого не змінилось. Рядки: "W cN" - кадр драйвера (байти повністю) у
// N-му з'єднанні,
// "E" - подія 1С зі станом СостояниеОперации в її мить (ready - готовність результату, читається лише
// в події result і лише поки операція триває), "R" - що повернув виклик. Час замінено на <T>, поспіль
// тотожні рядки опитування getLastStatMsgCode згорнуто (крок опитування перевіряється окремо). Подія connection(dropped) іде з dispatcher-потоку й порядку
// щодо інших рядків код не задає - вона в окремій доріжці після "--". Паузи на дроті - нижня межа.

namespace {

struct Transcript {
    TerminalEmulator emu;
    EmuBase st;
    std::mutex m;
    std::vector<std::string> lines, side;
    std::vector<std::chrono::steady_clock::time_point> arrivals, pollArrivals;
    std::string lastPoll;                 ///< останній записаний рядок опитування (під m)
    std::atomic<int> statuses{ 0 }, outcomes{ 0 }, polls{ 0 };
    EcrPrivatJsonDriver drv;          // останнім: руйнується першим, доки живі поля обробників

    static std::string Stable(const std::string& s) {
        static const std::regex iso(R"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z)");
        return std::regex_replace(s, iso, "<T>");
    }
    static const char* JobName(JobState s) {
        switch (s) {
            case JobState::Running:      return "Running";
            case JobState::Interrupting: return "Interrupting";
            case JobState::Done:         return "Done";
            case JobState::Error:        return "Error";
            default:                     return "Idle";
        }
    }

    Transcript() {
        BaseHandlers(emu, st);
        emu.SetFrameObserver([this](int connection, const std::string& bytes) {
            const auto now = std::chrono::steady_clock::now();
            std::string line = "W c" + std::to_string(connection) + " ";
            for (const char c : bytes) { if (c == 0) line += "\\0"; else line += c; }
            const bool poll = line.find("\"getLastStatMsgCode\"") != std::string::npos;
            std::lock_guard<std::mutex> lk(m);
            arrivals.push_back(now);
            if (poll) {
                pollArrivals.push_back(now);   // до згортання: кожне опитування
                polls.fetch_add(1);
                if (line == lastPoll) return;  // подія status між двома опитуваннями серію не рве
                lastPoll = line;
            } else {
                lastPoll.clear();
            }
            lines.push_back(line);
        });
        drv.SetEventHandler([this](const std::string& ev, const std::string& data) {
            const JobState job = drv.OperationState();
            std::string line = "E " + ev + " job=" + JobName(job);
            if (ev == "result") {
                // Прочитаний готовий результат новий код вважає відданим касі - після Done не читаємо.
                AcquiringReply probe;
                const bool live = job != JobState::Done && job != JobState::Error;
                line += live ? (drv.TryGetOperationResult(probe) ? " ready=1" : " ready=0") : " ready=unread";
            }
            line += " " + Stable(data);
            {
                std::lock_guard<std::mutex> lk(m);
                if (ev == "connection" && data.find("\"dropped\"") != std::string::npos) side.push_back(line);
                else {
                    if (ev != "status") lastPoll.clear();
                    lines.push_back(line);
                }
            }
            if (ev == "status")  statuses.fetch_add(1);
            if (ev == "outcome") outcomes.fetch_add(1);
        });
    }

    bool Connect() {
        return emu.Start() && drv.Connect("tcp://127.0.0.1:" + std::to_string(emu.Port()));
    }

    void Returned(const char* what, const ResultEnvelope& env) {
        const std::string line = std::string("R ") + what + " " + Stable(env.ToJson().dump());
        std::lock_guard<std::mutex> lk(m);
        lastPoll.clear();
        lines.push_back(line);
    }

    // Відновлення після обриву/таймауту дійшло кінця: другий Ping прийнято й зв'язок Ready.
    bool Recovered() { return WaitFor([&]{ return st.pings.load() >= 2 && drv.IsReady(); }, 20000); }

    // Виклик вкладається в межу: загублений timeoutMs (120 с) чи чекання там, де мав бути RejectBoth.
    template <class F>
    void ReturnedWithin(const char* name, const char* what, long long limitMs, F call) {
        const auto t0 = std::chrono::steady_clock::now();
        const ResultEnvelope env = call();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("    %s: call took %lld ms\n", name, static_cast<long long>(ms));
        CHECK(ms < limitMs, (std::string("Wire[") + name + "]: виклик " + what + " коротший за "
                             + std::to_string(limitMs) + " мс").c_str());
        Returned(what, env);
    }

    // Крок опитування статусу: усі сусідні опитування сценарію. Кличе сценарій з однією довгою операцією.
    void CheckPollStep(const char* name) {
        std::vector<std::chrono::steady_clock::time_point> at;
        {
            std::lock_guard<std::mutex> lk(m);
            at = pollArrivals;
        }
        long long lo = 1000000, hi = 0;
        for (std::size_t i = 1; i < at.size(); ++i) {
            const long long gap = std::chrono::duration_cast<std::chrono::milliseconds>(at[i] - at[i - 1]).count();
            if (gap < lo) lo = gap;
            if (gap > hi) hi = gap;
        }
        std::printf("    %s: polls %zu, step %lld..%lld ms\n", name, at.size(), lo, hi);
        CHECK(at.size() >= 3 && lo >= 400 && hi <= 1500,
              (std::string("Wire[") + name + "]: щонайменше 3 опитування з кроком 400..1500 мс").c_str());
    }

    void Finish(const char* name, const std::string& expected) {
        // Окрема доріжка - зріз ДО Disconnect: чи встигне dispatcher віддати dropped під час зупинки
        // сесії, вирішує планувальник, а не код.
        std::vector<std::string> dropped;
        {
            std::lock_guard<std::mutex> lk(m);
            dropped = side;
        }
        drv.Disconnect();
        emu.Stop();
        std::string actual;
        for (const auto& l : lines) actual += l + "\n";
        actual += "--\n";
        for (const auto& l : dropped) actual += l + "\n";

        // Паузи на дроті. GateSend тримає 100 мс між відправками; межа нижча на люфт прийому.
        long long minGap = 1000000, handshake = -1;
        for (std::size_t i = 1; i < arrivals.size(); ++i) {
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(arrivals[i] - arrivals[i - 1]).count();
            if (i == 1) handshake = gap;          // хендшейк-Ping -> Identify
            if (gap < minGap) minGap = gap;
        }
        std::printf("    %s: min gap %lld ms, handshake pause %lld ms\n", name, minGap, handshake);
        CHECK(minGap >= kMinGapMs, (std::string("Wire[") + name + "]: прихід кадрів не частіше ніж раз на 90 мс (GateSend тримає 100)").c_str());
        CHECK(handshake >= 950, (std::string("Wire[") + name + "]: пауза після хендшейк-Ping >= 950 мс").c_str());

        const bool same = actual == expected;
        CHECK(same, (std::string("Wire[") + name + "]: транскрипт збігається з еталоном").c_str());
        if (!same) std::printf("----- actual %s -----\n%s----- end %s -----\n", name, actual.c_str(), name);
    }

    static constexpr long long kMinGapMs = 90;
};

const char* const kApproved =
    R"({"method":"Purchase","params":{"responseCode":"0000","invoiceNumber":"42","rrn":"123456","amount":"100.51"},"error":false})";

} // namespace


// Еталони (старий драйвер). Подія result за не підтвердженої суми - вже за правилом §5.2.4: ok:false, як і результат.
namespace wire {
const char* const kPayRefund = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"100.51","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E status job=Idle {"code":6,"state":"Running","text":"Введіть PIN-код"}
E result job=Idle ready=0 {"code":"OK","description":"","deviceCode":"0000","ok":true,"payload":{"amount":"100.51","invoiceNumber":"42","responseCode":"0000","rrn":"123456"},"source":"bank","state":"Done"}
R Purchase {"code":"OK","description":"","deviceCode":"0000","ok":true,"payload":{"amount":"100.51","invoiceNumber":"42","responseCode":"0000","rrn":"123456"},"source":"bank"}
E state job=Idle {"method":"Refund","state":"Running"}
W c3 {"method":"Refund","params":{"amount":"50.00","discount":"","merchantId":"0","rrn":"123456"},"step":0}\0
E result job=Idle ready=0 {"code":"PARTIAL_APPROVED","description":"Повернено не названу терміналом суму замість 50.00 (чек 43). Розберіть операцію вручну, НЕ повторюйте повернення","deviceCode":"0000","ok":false,"payload":{"approvedAmount":"","invoiceNumber":"43","requestedAmount":"50.00","responseCode":"0000","rrn":"123457"},"source":"bank","state":"Error"}
R Refund {"code":"OK","description":"","deviceCode":"0000","ok":true,"payload":{"invoiceNumber":"43","responseCode":"0000","rrn":"123457"},"source":"bank"}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
)T";
const char* const kPartialDeclined = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"10.00","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
E result job=Idle ready=0 {"code":"PARTIAL_APPROVED","description":"Банк провів оплату на 3.00 замість 10.00 (чек 44). Розберіть операцію вручну, НЕ повторюйте оплату карткою","deviceCode":"0010","ok":false,"payload":{"amount":"3.00","approvedAmount":"3.00","invoiceNumber":"44","partial":true,"requestedAmount":"10.00","responseCode":"0010"},"source":"bank","state":"Error"}
R Purchase {"code":"PARTIAL_APPROVED","description":"","deviceCode":"0010","ok":true,"payload":{"amount":"3.00","approvedAmount":"3.00","invoiceNumber":"44","partial":true,"requestedAmount":"10.00","responseCode":"0010"},"source":"bank"}
E state job=Idle {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"11.00","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
E result job=Idle ready=0 {"code":"BANK_DECLINED","description":"Відмова банку","deviceCode":"0005","ok":false,"payload":{"responseCode":"0005"},"source":"bank","state":"Error"}
R Purchase {"code":"BANK_DECLINED","description":"Відмова банку","deviceCode":"0005","ok":false,"payload":{"responseCode":"0005"},"source":"bank"}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
)T";
const char* const kAsyncCancel = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Running {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"10.00","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E status job=Running {"code":6,"state":"Running","text":"Введіть PIN-код"}
W c3 {"method":"ServiceMessage","params":{"msgType":"interrupt"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E result job=Interrupting ready=0 {"code":"CANCELLED_ON_TERMINAL","description":"Операцію скасовано","deviceCode":"1001","ok":false,"payload":{"responseCode":"1001"},"source":"terminal","state":"Error"}
R StartPurchase {"code":"CANCELLED_ON_TERMINAL","description":"Операцію скасовано","deviceCode":"1001","ok":false,"payload":{"responseCode":"1001"},"source":"terminal"}
E connection job=Done {"reason":"closed","state":"disconnected"}
--
)T";
const char* const kAsyncPurchase = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Running {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"100.51","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E status job=Running {"code":6,"state":"Running","text":"Введіть PIN-код"}
E result job=Running ready=0 {"code":"OK","description":"","deviceCode":"0000","ok":true,"payload":{"amount":"100.51","invoiceNumber":"42","responseCode":"0000","rrn":"123456"},"source":"bank","state":"Done"}
R StartPurchase {"code":"OK","description":"","deviceCode":"0000","ok":true,"payload":{"amount":"100.51","invoiceNumber":"42","responseCode":"0000","rrn":"123456"},"source":"bank"}
E connection job=Done {"reason":"closed","state":"disconnected"}
--
)T";
const char* const kSendFailed = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Purchase","state":"Running"}
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
W c3 {"method":"GetReceiptInfo","params":{"invoiceNumber":""},"step":0}\0
E outcome job=Idle {"channelConnected":true,"facts":{"amount":"100.51","invoiceNumber":"77","responseCode":"0000","rrn":"555000111","txnType":"1"},"factsCode":"OK","factsOk":true,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"ready","merchantCheck":"unknown","reason":"SEND_FAILED","state":"resolved","terminalIdle":true}
E result job=Idle ready=0 {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":true,"facts":{"amount":"100.51","invoiceNumber":"77","responseCode":"0000","rrn":"555000111","txnType":"1"},"factsCode":"OK","factsOk":true,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"ready","merchantCheck":"unknown","reason":"SEND_FAILED","state":"resolved","terminalIdle":true}},"source":"component","state":"Error"}
R Purchase {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":true,"facts":{"amount":"100.51","invoiceNumber":"77","responseCode":"0000","rrn":"555000111","txnType":"1"},"factsCode":"OK","factsOk":true,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"ready","merchantCheck":"unknown","reason":"SEND_FAILED","state":"resolved","terminalIdle":true}},"source":"component"}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
)T";
const char* const kTimeout = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"100.51","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E status job=Idle {"code":6,"state":"Running","text":"Введіть PIN-код"}
E connection job=Idle {"reason":"timeout","state":"connecting"}
E result job=Idle ready=0 {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":false,"facts":null,"factsCode":"","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"connecting","merchantCheck":"unknown","reason":"TIMEOUT","state":"pending","terminalIdle":false}},"source":"component","state":"Error"}
R Purchase {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":false,"facts":null,"factsCode":"","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"connecting","merchantCheck":"unknown","reason":"TIMEOUT","state":"pending","terminalIdle":false}},"source":"component"}
W c4 \0{"method":"PingDevice","step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
W c4 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
W c4 {"method":"GetReceiptInfo","params":{"invoiceNumber":""},"step":0}\0
E outcome job=Idle {"channelConnected":true,"facts":{"amount":"100.51","invoiceNumber":"77","responseCode":"0000","rrn":"555000111","txnType":"1"},"factsCode":"OK","factsOk":true,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"ready","merchantCheck":"unknown","reason":"TIMEOUT","state":"resolved","terminalIdle":true}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
)T";
const char* const kDrop = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"100.51","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
E result job=Idle ready=0 {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":false,"facts":null,"factsCode":"","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"req-drop","rrn":"","startedAt":"<T>"},"linkState":"connecting","merchantCheck":"unknown","reason":"DISCONNECTED","state":"pending","terminalIdle":false}},"source":"component","state":"Error"}
R Purchase {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":false,"facts":null,"factsCode":"","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"req-drop","rrn":"","startedAt":"<T>"},"linkState":"connecting","merchantCheck":"unknown","reason":"DISCONNECTED","state":"pending","terminalIdle":false}},"source":"component"}
W c4 \0{"method":"PingDevice","step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
W c4 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
W c4 {"method":"GetReceiptInfo","params":{"invoiceNumber":""},"step":0}\0
E outcome job=Idle {"channelConnected":true,"facts":{"amount":"100.51","invoiceNumber":"77","responseCode":"0000","rrn":"555000111","txnType":"1"},"factsCode":"OK","factsOk":true,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"req-drop","rrn":"","startedAt":"<T>"},"linkState":"ready","merchantCheck":"unknown","reason":"DISCONNECTED","state":"resolved","terminalIdle":true}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
E connection job=Idle {"reason":"dropped","state":"connecting"}
)T";
const char* const kWithdrawal = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Withdrawal","state":"Running"}
W c3 {"method":"Withdrawal","params":{"invoiceNumber":"77"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E connection job=Idle {"reason":"timeout","state":"connecting"}
E result job=Idle ready=0 {"code":"DESYNC","description":"Потрібне відновлення зв'язку; доля скасування невідома","deviceCode":"","ok":false,"payload":{},"source":"component","state":"Error"}
R Withdrawal {"code":"DESYNC","description":"Потрібне відновлення зв'язку; доля скасування невідома","deviceCode":"","ok":false,"payload":{},"source":"component"}
W c4 \0{"method":"PingDevice","step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
)T";
const char* const kAuditTimeout = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Audit","state":"Running"}
W c3 {"method":"Audit","params":{"merchantId":"0"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E status job=Idle {"code":0,"state":"Running","text":"Готово / очікування"}
E result job=Idle ready=0 {"code":"TIMEOUT","description":"Немає відповіді термінала","deviceCode":"","ok":false,"payload":{},"source":"component","state":"Error"}
R Audit {"code":"TIMEOUT","description":"Немає відповіді термінала","deviceCode":"","ok":false,"payload":{},"source":"component"}
W c4 \0{"method":"PingDevice","step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
E connection job=Idle {"reason":"dropped","state":"connecting"}
)T";
const char* const kBusyLimit = R"T(W c1 \0{"method":"PingDevice","step":0}\0
W c2 {"method":"ServiceMessage","params":{"msgType":"identify"},"step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
E state job=Idle {"method":"Purchase","state":"Running"}
W c3 {"method":"Purchase","params":{"amount":"100.51","discount":"","facepay":"false","merchantId":"0"},"step":0}\0
W c3 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E status job=Idle {"code":10,"state":"Running","text":"Виконується..."}
E connection job=Idle {"reason":"timeout","state":"connecting"}
E result job=Idle ready=0 {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":false,"facts":null,"factsCode":"","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"connecting","merchantCheck":"unknown","reason":"TIMEOUT","state":"pending","terminalIdle":false}},"source":"component","state":"Error"}
R Purchase {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":false,"facts":null,"factsCode":"","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"connecting","merchantCheck":"unknown","reason":"TIMEOUT","state":"pending","terminalIdle":false}},"source":"component"}
W c4 \0{"method":"PingDevice","step":0}\0
E connection job=Idle {"reason":"","state":"ready"}
W c4 {"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode"},"step":0}\0
E outcome job=Idle {"channelConnected":true,"facts":{},"factsCode":"TERMINAL_BUSY","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"ready","merchantCheck":"unknown","reason":"TIMEOUT","state":"resolved","terminalIdle":false}
R Inquire {"code":"UNKNOWN_OUTCOME","description":"Зв'язок із терміналом обірвався під час операції; доля невідома","deviceCode":"","ok":false,"payload":{"outcome":{"channelConnected":true,"facts":{},"factsCode":"TERMINAL_BUSY","factsOk":false,"generation":1,"intent":{"amount":"100.51","merchantIndex":"","method":"Purchase","requestId":"","rrn":"","startedAt":"<T>"},"linkState":"ready","merchantCheck":"unknown","reason":"TIMEOUT","state":"resolved","terminalIdle":false}},"source":"component"}
E connection job=Idle {"reason":"closed","state":"disconnected"}
--
)T";
} // namespace wire

static std::function<std::string(const nlohmann::json&)> Reply(std::string frame) {
    return [frame](const nlohmann::json&) { return frame; };
}

static void WireServiceWithInterrupt(Transcript& t, std::atomic<int>& pollsAtInterrupt) {
    t.emu.OnRequest("ServiceMessage", [&](const nlohmann::json& q) -> std::string {
        const auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "interrupt") {
            pollsAtInterrupt.store(t.polls.load());
            return R"({"method":"ServiceMessage","params":{"msgType":"interruptTransmitted"},"error":false})";
        }
        if (mt == "getLastStatMsgCode")
            return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":"6"},"error":false})";
        return "";
    });
}

static void TestWirePurchaseAndRefund() {
    Transcript t;
    t.st.statusCode.store(6);
    // Відповідь - після трьох опитувань і події status: крок поллера вимірний за будь-якої швидкості машини.
    t.emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        WaitFor([&]{ return t.polls.load() >= 3 && t.statuses.load() > 0; });
        return kApproved;
    });
    t.emu.OnRequest("Refund", Reply(R"({"method":"Refund","params":{"responseCode":"0000","invoiceNumber":"43","rrn":"123457"},"error":false})"));
    CHECK(t.Connect(), "Wire[pay]: Connect");
    t.drv.SetRequestId("req-1", false);
    t.Returned("Purchase", t.drv.Purchase("100.51"));
    t.Returned("Refund", t.drv.Refund("50.00", "123456"));
    t.CheckPollStep("pay");
    t.Finish("pay", wire::kPayRefund);
}

static void TestWirePartialAndDeclined() {
    Transcript t;
    std::atomic<int> n{ 0 };
    t.emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        return n.fetch_add(1) == 0
            ? R"({"method":"Purchase","params":{"responseCode":"0010","invoiceNumber":"44","amount":"3.00"},"error":false})"
            : R"({"method":"Purchase","params":{"responseCode":"0005"},"error":true,"errorDescription":"Відмова банку"})";
    });
    CHECK(t.Connect(), "Wire[partial]: Connect");
    t.Returned("Purchase", t.drv.Purchase("10.00"));
    t.Returned("Purchase", t.drv.Purchase("11.00"));
    t.Finish("partial", wire::kPartialDeclined);
}

static void TestWireAsyncCancel() {
    Transcript t;
    std::atomic<int> pollsAtInterrupt{ -1 };
    WireServiceWithInterrupt(t, pollsAtInterrupt);
    // 1001 - лише після опитування, що йде слідом за interrupt: місце обох на дроті задане кодом.
    t.emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        WaitFor([&]{ return pollsAtInterrupt.load() >= 0 && t.polls.load() > pollsAtInterrupt.load(); });
        return R"({"method":"Purchase","params":{"responseCode":"1001"},"error":true,"errorDescription":"Операцію скасовано"})";
    });
    CHECK(t.Connect(), "Wire[cancel]: Connect");
    CHECK(t.drv.StartPurchase("10.00"), "Wire[cancel]: StartPurchase");
    CHECK(WaitFor([&]{ return t.statuses.load() > 0; }), "Wire[cancel]: статус отримано до скасування");
    t.drv.CancelOperation();
    CHECK(WaitFor([&]{ return t.drv.OperationState() == JobState::Done; }), "Wire[cancel]: операція завершилась");
    AcquiringReply out;
    CHECK(t.drv.TryGetOperationResult(out), "Wire[cancel]: результат готовий");
    t.Returned("StartPurchase", out);
    t.Finish("cancel", wire::kAsyncCancel);
}

static void TestWireAsyncPurchase() {
    Transcript t;
    t.st.statusCode.store(6);
    t.emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        WaitFor([&]{ return t.statuses.load() > 0; });
        return kApproved;
    });
    CHECK(t.Connect(), "Wire[async]: Connect");
    CHECK(t.drv.StartPurchase("100.51"), "Wire[async]: StartPurchase");
    CHECK(WaitFor([&]{ return t.drv.OperationState() == JobState::Done; }), "Wire[async]: операція завершилась");
    AcquiringReply out;
    CHECK(t.drv.TryGetOperationResult(out), "Wire[async]: результат готовий");
    t.Returned("StartPurchase", out);
    t.Finish("async", wire::kAsyncPurchase);
}

static void TestWireSendFailed() {
    Transcript t;
    t.emu.OnRequest("Purchase", Reply(kApproved));
    std::atomic<bool> broken{ false };
    t.drv.SetTransportFactoryForTest([&broken](const EcrConnParams& p) -> std::unique_ptr<ITransport> {
        auto tcp = std::make_unique<TransportTCP>(p.host, p.tcpPort);
        tcp->SetSendFunctionForTest([&broken](SOCKET s, const char* buf, int len) -> int {
            if (broken.load() && std::string(buf, static_cast<std::size_t>(len)).find("\"Purchase\"") != std::string::npos) {
                WSASetLastError(WSAENOBUFS);          // Send провалюється, сокет живий
                return -1;
            }
            return ::send(s, buf, len, 0);
        });
        return tcp;
    });
    CHECK(t.Connect(), "Wire[sendfail]: Connect");
    broken.store(true);
    t.Returned("Purchase", t.drv.Purchase("100.51"));
    broken.store(false);
    t.Finish("sendfail", wire::kSendFailed);
}

static void TestWireTimeout() {
    Transcript t;
    t.st.statusCode.store(6);
    t.emu.OnRequest("Purchase", Reply(""));
    // Після таймауту термінал «вільний»: з'ясування дістає код 0 і питає чек.
    t.emu.OnRequest("PingDevice", [&](const nlohmann::json&) -> std::string {
        if (t.st.pings.fetch_add(1) > 0) t.st.statusCode.store(0);
        return R"({"method":"PingDevice","params":{"responseCode":"0000"},"error":false})";
    });
    CHECK(t.Connect(), "Wire[timeout]: Connect");
    t.ReturnedWithin("timeout", "Purchase", 5000, [&]{ return t.drv.Execute("Purchase",
        nlohmann::json{{"amount","100.51"},{"discount",""},{"merchantId","0"},{"facepay","false"}}, 1800); });
    CHECK(WaitFor([&]{ return t.outcomes.load() == 1; }, 30000), "Wire[timeout]: подія outcome");
    t.Finish("timeout", wire::kTimeout);
}

static void TestWireDropAndReconnect() {
    Transcript t;
    t.emu.OnRequest("Purchase", [&](const nlohmann::json&) -> std::string {
        t.emu.DropConnection();
        return "";
    });
    CHECK(t.Connect(), "Wire[drop]: Connect");
    t.drv.SetRequestId("req-drop", false);                   // наскрізний ключ каси в надрукованому intent
    t.Returned("Purchase", t.drv.Purchase("100.51"));
    CHECK(WaitFor([&]{ return t.outcomes.load() == 1; }, 30000), "Wire[drop]: подія outcome");
    t.Finish("drop", wire::kDrop);
}

static void TestWireWithdrawalRejectBoth() {
    Transcript t;
    std::atomic<bool> pending{ false };
    t.emu.OnRequest("Withdrawal", [&](const nlohmann::json&) -> std::string { pending.store(true); return ""; });
    t.emu.OnRequest("ServiceMessage", [&](const nlohmann::json& q) -> std::string {
        const auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        if (mt == "getLastStatMsgCode" && pending.load())
            return R"({"method":"ServiceMessage","params":{"msgType":"methodNotImplemented"},"error":false})";
        return "";
    });
    CHECK(t.Connect(), "Wire[withdrawal]: Connect");
    t.ReturnedWithin("withdrawal", "Withdrawal", 5000, [&]{ return t.drv.Withdrawal("77"); });
    CHECK(t.Recovered(), "Wire[withdrawal]: зв'язок відновлено");
    t.Finish("withdrawal", wire::kWithdrawal);
}

static void TestWireAuditTimeout() {
    Transcript t;
    t.emu.OnRequest("Audit", Reply(""));
    CHECK(t.Connect(), "Wire[audit]: Connect");
    t.ReturnedWithin("audit", "Audit", 5000,
        [&]{ return t.drv.Execute("Audit", nlohmann::json{{"merchantId","0"}}, 1800); });
    CHECK(t.Recovered(), "Wire[audit]: зв'язок відновлено");
    t.Finish("audit", wire::kAuditTimeout);
}

static void TestWireBusyLimit() {
    Transcript t;
    t.st.statusCode.store(10);                    // «виконується» - і так до кінця ліміту
    t.emu.OnRequest("Purchase", Reply(""));
    t.drv.SetOutcomeTimingForTest(/*idleWaitMs=*/1200, /*syncWaitMs=*/8000);
    CHECK(t.Connect(), "Wire[busy]: Connect");
    t.Returned("Purchase", t.drv.Execute("Purchase",
        nlohmann::json{{"amount","100.51"},{"discount",""},{"merchantId","0"},{"facepay","false"}}, 1800));
    CHECK(WaitFor([&]{ return t.outcomes.load() == 1; }, 30000), "Wire[busy]: подія outcome");
    t.Returned("Inquire", t.drv.InquireLastOutcome());
    t.Finish("busy", wire::kBusyLimit);
}

// Назва сценарію в одноразовому записі кадрів (ECR_WIRE_TRANSCRIPT).
#define RUN(test) do{ TerminalEmulator::SetScenario(#test); test(); }while(0)

static void RunWireTranscript() {
    RUN(TestWirePurchaseAndRefund);
    RUN(TestWirePartialAndDeclined);
    RUN(TestWireAsyncCancel);
    RUN(TestWireAsyncPurchase);
    RUN(TestWireSendFailed);
    RUN(TestWireTimeout);
    RUN(TestWireDropAndReconnect);
    RUN(TestWireWithdrawalRejectBoth);
    RUN(TestWireAuditTimeout);
    RUN(TestWireBusyLimit);
}

// Термінал віддає LastStatMsgCode числом, а не рядком: виняток у потоці поллера поклав би процес 1С посеред оплати.
static void TestNumericStatusCode() {
    TerminalEmulator emu; EmuBase st; BaseHandlers(emu, st);
    emu.OnRequest("ServiceMessage", [&st](const nlohmann::json& q) -> std::string {
        const auto mt = q.contains("params") ? q["params"].value("msgType", std::string{}) : std::string{};
        if (mt == "identify")
            return R"({"method":"ServiceMessage","params":{"msgType":"identify","vendor":"PAX","model":"s800"},"error":false})";
        st.statusPolls.fetch_add(1);
        return R"({"method":"ServiceMessage","params":{"msgType":"getLastStatMsgCode","LastStatMsgCode":6},"error":false})";
    });
    emu.OnRequest("Purchase", [&st](const nlohmann::json&) {
        WaitFor([&]{ return st.statusPolls.load() >= 2; });   // перше опитування вже розібрано
        return kApproved;
    });
    EcrPrivatJsonDriver drv;
    const bool connected = emu.Start() && drv.Connect(EmuConn(emu));
    const bool paid = drv.Purchase("100.51").ok;
    CHECK(connected && paid && st.statusPolls.load() >= 2 && drv.LastStatus() == 6,
          "NumericStatus: LastStatMsgCode числом - оплата проходить, СтатусТерминала = 6");
    drv.Disconnect();
    emu.Stop();
}

static void RunMoney() {
    RUN(TestCommandsDuringAsyncPurchase);
    RUN(TestGateHoldsUnseenOutcome);
    RUN(TestUnreadResultHoldsGate);
    RUN(TestResolutionMatrix);
    RUN(TestJudgeAnswer);
    RUN(TestJudgeReceipt);
    RUN(TestShownReceiptNotReused);
    RUN(TestRefusedStartBurnsRequestId);
    RUN(TestVerifyUnderPending);
    RUN(TestConnectResumesPending);
    RUN(TestNumericStatusCode);
}

int main(int argc, char** argv) {
    crash_dump::Install();
    const std::string only = argc > 1 ? argv[1] : "";
    if (only == "--dump-test")                              // навмисне падіння; "stack" - переповненням стека
        return crash_dump::CrashOnPurpose(argc > 2 && std::string(argv[2]) == "stack");
    if (only == "--transcript" || only == "--money") {      // лише постійний транскрипт або лише Н1-Н6 і Н10
        if (only == "--money") RunMoney(); else RunWireTranscript();
        std::printf(g_failed ? "\nFAILED: %d\n" : "\nOK\n", g_failed);
        return g_failed ? 1 : 0;
    }
    if (only == "--entry") {                               // лише вхід платіжної команди фасаду
        TestPaymentEntryVerdicts();
        std::printf(g_failed ? "\nFAILED: %d\n" : "\nOK\n", g_failed);
        return g_failed ? 1 : 0;
    }
    if (only == "--depth") {                               // лише Н9: падіння тут забрало б увесь прогін
        TestDeepJsonFrame();
        std::printf(g_failed ? "\nFAILED: %d\n" : "\nOK\n", g_failed);
        return g_failed ? 1 : 0;
    }
    RUN(TestResultEnvelope);
    RUN(TestMapResultMatrix);
    RUN(TestPurchasePartialRequestedAmount);
    RUN(TestWithdrawalWire);
    RUN(TestWithdrawalRejectBothIsDesync);
    RUN(TestConnectingSelfHeals);
    RUN(TestMerchantCheck);
    RUN(TestEcrJsonCodec);
    RUN(TestDeepJsonFrame);
    RUN(TestEcrClassifier);
    RUN(TestEmulatorPing);
    RUN(TestConnStringParse);
    RUN(TestConnectReferenceScheme);
    RUN(TestJobEngine);
    RUN(TestJobEngineStartRace);
    RUN(TestDriverPurchaseHappy);
    RUN(TestDriverStrictTerminalParams);
    RUN(TestDriverReports);
    RUN(TestTerminalSerialParse);
    RUN(TestDriverStatusPoll);
    RUN(TestDriverInterrupt);
    RUN(TestDriverAsync);
    RUN(TestDriverAsyncCancel);
    RUN(TestDriverCancelNoWedge);
    RUN(TestForeignReceiptNotCredited);
    RUN(TestNonFinancialNotTracked);
    RUN(TestInquireNone);
    RUN(TestLinkStateOnDisconnect);
    RUN(TestThreeStatesThreeCodes);
    RUN(TestReconnectByHandKeepsReady);
    RUN(TestPingAfterReconnect);
    RUN(TestSilenceAfterReconnect);
    RUN(TestPingBusyIsReady);
    RUN(TestConnectAcceptsBusyHandshake);
    RUN(TestLinkEpochRejectsStaleReady);
    RUN(TestLinkEpochStaleReadyDeterministic);
    RUN(TestSendFailedResolvesInline);
    RUN(TestTerminalBusyUntilLimit);
    RUN(TestSelfHealingFromInquire);
    RUN(TestRecoveryJobTakesCurrentIntent);
    RUN(TestDisconnectInterruptsBackoff);
    RUN(TestOutcomeAfterReconnect);
    RUN(TestRequestIdIsOneShot);
    RUN(TestDisconnectDuringPending);
    RUN(TestSecondDropDuringCapture);
    RUN(TestStoppedIsTrigger);
    RUN(TestFacadeSmoke);
    RUN(TestVoidFallbackOnlyOnUnsupported);
    RUN(TestResolveOriginalRef);
    RUN(TestReferenceCodec);
    RUN(TestPaymentEntryVerdicts);
    RUN(TestGateBlocksSecondPurchase);
    RUN(TestGateBeforeReconnecting);
    RUN(TestGateConsumesRequestId);
    RunMoney();
    RunWireTranscript();
    RUN(TestFractionalAmount);
    std::printf(g_failed ? "\nFAILED: %d\n" : "\nOK\n", g_failed);
    return g_failed ? 1 : 0;
}
