// wire_selftest — харнес device-facing ядра (framer/classifier/session) без 1С і без UAPKI.
// Лінкує wire_component+helpers+base напряму; свій хенд-ролед раннер (як core_selftest).
// УВАГА: pch.h тут НЕ підключається (правило tests/).
#include "../src/transport/NullTerminatedFramer.h"
#include "../src/transport/IFrameClassifier.h"
#include "../src/transport/Transport.h"
#include "../src/transport/Transport_TCP.h"   // реальний транспорт для TCP-смоук
#include "../src/transport/Transport_COM.h"   // реальний транспорт для COM-фіксів
#include "../src/transport/DeviceSession.h"
#include "support/TestTcpServer.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

static int g_failed = 0;
#define CHECK(c,n) do{ if(c){std::printf("[PASS] %s\n",n);} else {std::printf("[FAIL] %s\n",n);++g_failed;} }while(0)

static std::vector<uint8_t> B(const std::string& s){ return {s.begin(), s.end()}; }

static void TestNullTerminatedFramer() {
    NullTerminatedFramer f;
    std::vector<std::vector<uint8_t>> out;

    // 1 кадр
    f.Feed([]{ auto v=B("{\"m\":1}"); v.push_back(0); return v; }(), out);
    CHECK(out.size()==1 && out[0]==B("{\"m\":1}"), "single frame");

    // split посередині кадру між Feed
    out.clear(); f.Reset();
    f.Feed(B("{\"a\""), out);            CHECK(out.empty(), "partial: no frame yet");
    f.Feed([]{ auto v=B(":2}"); v.push_back(0); return v; }(), out);
    CHECK(out.size()==1 && out[0]==B("{\"a\":2}"), "split frame reassembled");

    // два кадри в одному чанку + провідний/подвійний 0x00 ігнорується
    out.clear(); f.Reset();
    std::vector<uint8_t> c; c.push_back(0);            // провідний 0x00 → порожній кадр, ігнор
    for(char ch:std::string("A")) c.push_back(ch); c.push_back(0);
    for(char ch:std::string("B")) c.push_back(ch); c.push_back(0);
    f.Feed(c, out);
    CHECK(out.size()==2 && out[0]==B("A") && out[1]==B("B"), "two frames, leading 0x00 ignored");

    // Wrap
    CHECK(f.Wrap(B("X")) == ([]{ auto v=B("X"); v.push_back(0); return v; }()), "Wrap adds trailing 0x00");
    auto hs = f.Wrap(B("X"), FrameOptions{true});
    CHECK(hs.size()==3 && hs[0]==0 && hs[2]==0, "Wrap leadingDelimiter for handshake");

    // переповнення: буфер без 0x00 понад ліміт → framing-error, буфер очищено, наступний кадр ОК
    { NullTerminatedFramer fo(4); std::vector<std::vector<uint8_t>> o2;
      fo.Feed(B("12345"), o2);                 // >4 без термінатора
      CHECK(o2.empty(), "overflow: no frame emitted");
      fo.Feed([]{ auto v=B("Z"); v.push_back(0); return v; }(), o2);
      CHECK(o2.size()==1 && o2[0]==B("Z"), "overflow: recovers on next valid frame"); }

    // SetMaxBufferedBytes — ліміт можна оновити після конструктора (саме так DeviceSession
    // під'єднує SessionConfig::maxBufferedBytes); overflow-recovery діє за оновленим лімітом.
    { NullTerminatedFramer fs; std::vector<std::vector<uint8_t>> o3;
      fs.SetMaxBufferedBytes(4);
      fs.Feed(B("12345"), o3);                 // >4 без термінатора за оновленим лімітом
      CHECK(o3.empty(), "SetMaxBufferedBytes: overflow honored after setter");
      fs.Feed([]{ auto v=B("Z"); v.push_back(0); return v; }(), o3);
      CHECK(o3.size()==1 && o3[0]==B("Z"), "SetMaxBufferedBytes: recovers after setter-driven overflow"); }
}
// --- тестові подвійники IFrameClassifier ---------------------

// EchoClassifier — PrimaryResponse, якщо вхідний кадр байт-у-байт збігається
// з pending.primary; інакше Unsolicited (ігнорує все, що не матчиться).
class EchoClassifier : public IFrameClassifier {
public:
    Classification Classify(const PendingView& pending,
                             const std::vector<uint8_t>& frame) override {
        if (pending.primary && frame == *pending.primary) {
            return { FrameClass::PrimaryResponse, RejectReason::Busy };
        }
        return { FrameClass::Unsolicited, RejectReason::Busy };
    }
};

// ScriptedClassifier — повертає наперед задану чергу Classification, по одному
// результату на виклик Classify (незалежно від вмісту кадру/pending).
class ScriptedClassifier : public IFrameClassifier {
public:
    explicit ScriptedClassifier(std::deque<Classification> script) : script_(std::move(script)) {}
    Classification Classify(const PendingView&, const std::vector<uint8_t>&) override {
        // Захист від зайвого інжекту понад заскриптоване: без цього front() на порожній
        // deque — UB (креш). Зайвий кадр трактуємо як Unsolicited (нейтрально, не завершує
        // жодної доріжки), а не валимо процес.
        if (script_.empty()) return { FrameClass::Unsolicited, RejectReason::Busy };
        Classification c = script_.front();
        script_.pop_front();
        return c;
    }
private:
    std::deque<Classification> script_;
};

static void TestClassifierDoubles() {
    EchoClassifier echo;
    auto primary = B("resp");
    PendingView pv{ &primary, nullptr };

    auto r1 = echo.Classify(pv, B("resp"));
    CHECK(r1.cls == FrameClass::PrimaryResponse, "EchoClassifier: matches equal bytes");

    auto r2 = echo.Classify(pv, B("other"));
    CHECK(r2.cls == FrameClass::Unsolicited, "EchoClassifier: ignores non-matching bytes");

    ScriptedClassifier scripted(std::deque<Classification>{
        { FrameClass::ServiceResponse, RejectReason::Busy },
        { FrameClass::RejectBoth, RejectReason::Unsupported }
    });
    auto s1 = scripted.Classify(pv, B("x"));
    CHECK(s1.cls == FrameClass::ServiceResponse, "ScriptedClassifier: first scripted result");
    auto s2 = scripted.Classify(pv, B("y"));
    CHECK(s2.cls == FrameClass::RejectBoth && s2.reason == RejectReason::Unsupported,
          "ScriptedClassifier: second scripted result");
}

// --- LoopbackTransport: детермінований подвійник ITransport (device-core.md §3.1) ----------
// Тестовий транспорт БЕЗ обладнання. Send захоплюється в sent_ (з сигналом
// sendCv_ для бар'єра WaitForSend, щоб тест чекав ФАКТУ Send без sleep);
// InjectRecv доставляє байти в DataReceived-колбек; стан ConnectionState
// доставляється або з worker-потоку (async, режим Worker — модель реального
// transport reader/ix-worker), або синхронно з Open/Close (режим Inline).
// Контракт (device-core.md §3.1): state(true)/state(false) рівно раз на сесію; після Close
// колбеків нема (гейт open_). Детермінізм — черги/mutex/CV, без std::sleep.
enum class LoopbackStateMode { Worker, Inline };

class LoopbackTransport : public ITransport {
public:
    LoopbackTransport() {
        worker_ = std::thread([this] { WorkerLoop(); });
    }
    ~LoopbackTransport() override {
        Close();
        {
            std::lock_guard<std::mutex> lk(workerMtx_);
            workerStop_ = true;
        }
        workerCv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    // ---- ITransport ----
    bool Open() override {
        { std::lock_guard<std::mutex> lk(openMtx_); ++openCount_; }
        openCv_.notify_all();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (failAllOpens_) return false;                             // постійний фейл
            if (failNextOpen_) { failNextOpen_ = false; return false; }  // без state(true)
            if (open_) return true;                                       // ідемпотентність
            open_ = true;
            falseEmitted_ = false;
        }
        DeliverState(true);
        return true;
    }

    bool Close() override {
        bool emit = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (open_ && !falseEmitted_) { emit = true; falseEmitted_ = true; }
            open_ = false;
        }
        // Синхронно завершити доставку state(false) ДО повернення Close, щоб після
        // Close жоден колбек не стартував (контракт §3.1, п.4-5).
        if (emit) DeliverState(false);
        DrainWorker();
        return true;
    }

    bool IsOpen() const override {
        std::lock_guard<std::mutex> lk(mtx_);
        return open_;
    }

    int Send(const std::vector<uint8_t>& data) override {
        bool fail = false, failState = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!open_) return -1;                 // закрито → помилка (all-or-error)
            if (failNextSend_) {                   // скриптований провал відправки
                failNextSend_ = false;
                fail = true;
                failState = failNextSendState_;
                failNextSendState_ = false;
            }
        }
        if (fail) {
            // Модель TCP-Send, що детектує обрив: провал (<0) + опційно СИНХРОННИЙ state(false)
            // (TransportTCP::Send). Без захоплення в sent_ (all-or-error: не «успіх»).
            if (failState) ForceRemoteClose();     // state(false) рівно раз (sync у Inline)
            return -1;
        }
        {
            std::lock_guard<std::mutex> lk(sentMtx_);
            sent_.push_back(data);
            ++sendCount_;
        }
        sendCv_.notify_all();
        return static_cast<int>(data.size());
    }

    void SetDataReceivedCallback(DataReceivedCallback cb) override {
        std::lock_guard<std::mutex> lk(mtx_); dataCb_ = std::move(cb);
    }
    void SetErrorCallback(ErrorCallback cb) override {
        std::lock_guard<std::mutex> lk(mtx_); errCb_ = std::move(cb);
    }
    void SetConnectionStateCallback(ConnectionStateCallback cb) override {
        std::lock_guard<std::mutex> lk(mtx_); stateCb_ = std::move(cb);
    }

    // ---- Тестове API ----
    // Режим доставки state; ставиться ДО Open (гонки з worker нема).
    void SetStateMode(LoopbackStateMode m) { mode_.store(m); }
    // Наступний Open провалиться (для тестів реконекту) — без state(true).
    void ScriptFailNextOpen() { std::lock_guard<std::mutex> lk(mtx_); failNextOpen_ = true; }
    // Усі наступні Open провалюються (постійний фейл для maxTries) — без state(true).
    void ScriptFailAllOpens() { std::lock_guard<std::mutex> lk(mtx_); failAllOpens_ = true; }
    // Скільки разів викликано Open() (успіх чи фейл) — для перевірки бюджету спроб реконекту.
    size_t OpenCount() { std::lock_guard<std::mutex> lk(openMtx_); return openCount_; }
    // Бар'єр: дочекатися щонайменше n викликів Open() (без sleep).
    bool WaitForOpens(size_t n, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(openMtx_);
        return openCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                [&] { return openCount_ >= n; });
    }
    // Наступний Send провалиться (<0). withSyncState=true → синхронно доставити state(false)
    // ДО повернення Send (модель TCP-Send, що детектує обрив; precedence вердиктів, device-core.md §5.6 п.3).
    void ScriptFailNextSend(bool withSyncState = false) {
        std::lock_guard<std::mutex> lk(mtx_);
        failNextSend_ = true;
        failNextSendState_ = withSyncState;
    }

    // Доставити байти в DataReceived-колбек (модель reader-потоку). Синхронно на
    // потоці викликача; після Close/до Open — no-op (гейт open_).
    void InjectRecv(const std::vector<uint8_t>& bytes) {
        DataReceivedCallback cb;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!open_) return;
            cb = dataCb_;
        }
        if (cb) cb(bytes);
    }

    // Емуляція обриву з боку пристрою: state(false) рівно раз, з'єднання вниз.
    void ForceRemoteClose() {
        bool emit = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (open_ && !falseEmitted_) { emit = true; falseEmitted_ = true; }
            open_ = false;
        }
        if (emit) DeliverState(false);   // async у Worker (модель remote-close), sync у Inline
    }

    // Бар'єр очікування ФАКТУ Send (без sleep): true, якщо новий Send надійшов.
    bool WaitForSend(int timeoutMs = 2000) {
        std::unique_lock<std::mutex> lk(sentMtx_);
        bool ok = sendCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                   [this] { return sendCount_ > waited_; });
        if (ok) ++waited_;
        return ok;
    }
    std::vector<std::vector<uint8_t>> Sent() {
        std::lock_guard<std::mutex> lk(sentMtx_); return sent_;
    }
    size_t SentCount() {
        std::lock_guard<std::mutex> lk(sentMtx_); return sendCount_;
    }

private:
    void DeliverState(bool up) {
        if (mode_.load() == LoopbackStateMode::Inline) {
            ConnectionStateCallback cb;
            { std::lock_guard<std::mutex> lk(mtx_); cb = stateCb_; }
            if (cb) cb(up);          // синхронно на потоці Open/Close
        } else {
            PostWorker([this, up] {
                ConnectionStateCallback cb;
                { std::lock_guard<std::mutex> lk(mtx_); cb = stateCb_; }
                if (cb) cb(up);      // на worker-потоці (колбек не з-під внутрішнього локу)
            });
        }
    }
    void PostWorker(std::function<void()> fn) {
        { std::lock_guard<std::mutex> lk(workerMtx_); workerQ_.push_back(std::move(fn)); }
        workerCv_.notify_all();
    }
    void WorkerLoop() {
        std::unique_lock<std::mutex> lk(workerMtx_);
        for (;;) {
            workerCv_.wait(lk, [this] { return workerStop_ || !workerQ_.empty(); });
            if (workerStop_ && workerQ_.empty()) return;
            auto fn = std::move(workerQ_.front());
            workerQ_.pop_front();
            workerBusy_ = true;
            lk.unlock();
            fn();
            lk.lock();
            workerBusy_ = false;
            workerDrainedCv_.notify_all();
        }
    }
    // Дочекатися, поки worker спорожнить чергу й не в колбеку (бар'єр quiescence).
    // Викликати НЕ з worker-потоку.
    void DrainWorker() {
        std::unique_lock<std::mutex> lk(workerMtx_);
        workerDrainedCv_.wait(lk, [this] { return workerQ_.empty() && !workerBusy_; });
    }

    mutable std::mutex mtx_;
    DataReceivedCallback dataCb_;
    ErrorCallback errCb_;
    ConnectionStateCallback stateCb_;
    bool open_ = false;
    bool falseEmitted_ = false;
    bool failNextOpen_ = false;
    bool failAllOpens_ = false;
    bool failNextSend_ = false;
    bool failNextSendState_ = false;
    std::atomic<LoopbackStateMode> mode_{ LoopbackStateMode::Worker };

    // Лічильник викликів Open() (для бюджету спроб реконекту).
    std::mutex openMtx_;
    std::condition_variable openCv_;
    size_t openCount_ = 0;

    // Захоплення Send
    std::mutex sentMtx_;
    std::condition_variable sendCv_;
    std::vector<std::vector<uint8_t>> sent_;
    size_t sendCount_ = 0;
    size_t waited_ = 0;

    // Worker-потік доставки state
    std::thread worker_;
    std::mutex workerMtx_;
    std::condition_variable workerCv_;
    std::condition_variable workerDrainedCv_;
    std::deque<std::function<void()>> workerQ_;
    bool workerStop_ = false;
    bool workerBusy_ = false;
};

static void TestLoopbackTransport() {
    // --- Worker-режим (дефолт): state доставляється async з worker-потоку ---
    LoopbackTransport t;

    std::mutex rmtx;
    std::condition_variable rcv;
    std::vector<bool> states;
    std::vector<std::vector<uint8_t>> got;

    t.SetConnectionStateCallback([&](bool up) {
        std::lock_guard<std::mutex> lk(rmtx); states.push_back(up); rcv.notify_all();
    });
    t.SetDataReceivedCallback([&](const std::vector<uint8_t>& b) {
        std::lock_guard<std::mutex> lk(rmtx); got.push_back(b); rcv.notify_all();
    });

    auto waitStates = [&](size_t n) {
        std::unique_lock<std::mutex> lk(rmtx);
        return rcv.wait_for(lk, std::chrono::seconds(2), [&] { return states.size() >= n; });
    };
    auto waitData = [&](size_t n) {
        std::unique_lock<std::mutex> lk(rmtx);
        return rcv.wait_for(lk, std::chrono::seconds(2), [&] { return got.size() >= n; });
    };

    // Open → state(true) (async з worker-потоку)
    CHECK(t.Open(), "Loopback: Open returns true");
    CHECK(waitStates(1) && states.back() == true,
          "Loopback(Worker): Open delivers state(true)");

    // Send (з окремого потоку) → sent_ містить дані + WaitForSend розблоковується
    std::thread sender([&] { t.Send(B("PING")); });
    CHECK(t.WaitForSend(), "Loopback: WaitForSend unblocks on Send");
    sender.join();
    {
        auto s = t.Sent();
        CHECK(s.size() == 1 && s[0] == B("PING"), "Loopback: Send captured into sent_");
    }

    // InjectRecv → прилітає в data-колбек
    t.InjectRecv(B("PONG"));
    CHECK(waitData(1) && got.back() == B("PONG"),
          "Loopback: InjectRecv reaches data callback");

    // Close → state(false) рівно раз
    CHECK(t.Close(), "Loopback: Close returns true");
    CHECK(waitStates(2) && states.back() == false,
          "Loopback: Close delivers state(false)");

    // Close ідемпотентний — вдруге state НЕ емітиться
    CHECK(t.Close(), "Loopback: second Close idempotent");

    // Після Close колбеків нема: InjectRecv ігнорується; state(false) — рівно раз
    t.InjectRecv(B("LATE"));
    {
        std::lock_guard<std::mutex> lk(rmtx);
        CHECK(got.size() == 1, "Loopback: no data callback after Close");
        CHECK(states.size() == 2, "Loopback: state(false) delivered exactly once");
    }

    // --- Inline-режим: state доставляється СИНХРОННО з Open/Close ---
    LoopbackTransport ti;
    std::vector<bool> istates;
    ti.SetStateMode(LoopbackStateMode::Inline);
    ti.SetConnectionStateCallback([&](bool up) { istates.push_back(up); });
    ti.Open();
    CHECK(istates.size() == 1 && istates[0] == true,
          "Loopback(Inline): Open delivers state(true) synchronously");
    ti.Close();
    CHECK(istates.size() == 2 && istates[1] == false,
          "Loopback(Inline): Close delivers state(false) synchronously");
}

// --- DeviceSession над LoopbackTransport (device-core.md §5) ---------------

// Кадр із термінатором 0x00 (те, що доставляє транспорт у OnBytes → framer зніме 0x00).
static std::vector<uint8_t> NT(const std::string& s) {
    auto v = B(s); v.push_back(0); return v;
}

// Watchdog: тест зі стелею часу. Якщо всередині DeviceSession дедлок/lost-wakeup —
// процес не має зависати назавжди: фіксуємо FAIL і аварійно виходимо (як core_selftest).
static void RunGuarded(const char* name, std::function<void()> fn, int seconds = 10) {
    auto fut = std::async(std::launch::async, std::move(fn));
    if (fut.wait_for(std::chrono::seconds(seconds)) != std::future_status::ready) {
        std::printf("[FAIL] %s (timeout %ds — можливий дедлок)\n", name, seconds);
        std::fflush(stdout);
        std::_Exit(3);
    }
    fut.get();
}

// Транспорт, що СИНХРОННО ехо-ить відправлений кадр назад у data-колбек ще ДО
// повернення Send — модель «відповідь надійшла до входу очікувача в wait».
// Дає детермінований repro відсутності lost-wakeup (predicate у cv_.wait_for).
class EchoOnSendTransport : public ITransport {
public:
    bool Open() override {
        open_ = true;
        if (stateCb_) stateCb_(true);   // Inline-подібна доставка state(true)
        return true;
    }
    bool Close() override { open_ = false; return true; }
    bool IsOpen() const override { return open_; }
    int Send(const std::vector<uint8_t>& data) override {
        if (open_ && dataCb_) dataCb_(data);   // ехо ДО повернення Send (reader-роль)
        return static_cast<int>(data.size());
    }
    void SetDataReceivedCallback(DataReceivedCallback cb) override { dataCb_ = std::move(cb); }
    void SetErrorCallback(ErrorCallback cb) override { errCb_ = std::move(cb); }
    void SetConnectionStateCallback(ConnectionStateCallback cb) override { stateCb_ = std::move(cb); }
private:
    bool open_ = false;
    DataReceivedCallback dataCb_;
    ErrorCallback errCb_;
    ConnectionStateCallback stateCb_;
};

// happy-path: Start → RequestPrimary у окремому потоці → WaitForSend →
// InjectRecv(ехо) → {Response, "REQ"}.
static void TestSessionPrimaryHappy() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "PrimaryHappy: Start connects");

    RequestResult result{};
    std::thread req([&] { result = session.RequestPrimary(B("REQ")); });

    CHECK(tp->WaitForSend(), "PrimaryHappy: request reached transport");
    tp->InjectRecv(NT("REQ"));   // EchoClassifier → PrimaryResponse

    req.join();
    CHECK(result.status == RequestStatus::Response && result.frame == B("REQ"),
          "PrimaryHappy: result {Response, REQ}");
    session.Stop();
}

// response-before-wait: транспорт ехо-ить синхронно в Send — відповідь виставляє
// pending.done ДО того, як очікувач входить у wait. Predicate ловить, lost-wakeup нема.
static void TestResponseBeforeWait() {
    DeviceSession session(std::make_unique<EchoOnSendTransport>(),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "ResponseBeforeWait: Start connects");

    RequestResult result = session.RequestPrimary(B("REQ"));
    CHECK(result.status == RequestStatus::Response && result.frame == B("REQ"),
          "ResponseBeforeWait: result {Response, REQ} (no lost-wakeup)");
    session.Stop();
}

// stop-during-pending: Start → RequestPrimary без відповіді → Stop() → {Stopped}.
static void TestStopDuringPending() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "StopDuringPending: Start connects");

    RequestResult result{};
    std::thread req([&] { result = session.RequestPrimary(B("REQ")); });
    CHECK(tp->WaitForSend(), "StopDuringPending: request pending");

    session.Stop();   // pending → Stopped
    req.join();
    CHECK(result.status == RequestStatus::Stopped, "StopDuringPending: result {Stopped}");
}

// service-доріжка виконується ПАРАЛЕЛЬНО з primary: обидва запити in-flight,
// кожен отримує свою відповідь (ScriptedClassifier: PrimaryResponse, потім ServiceResponse
// — у порядку інжекту кадрів). Перевіряє, що доріжки незалежні.
static void TestServiceParallelToPrimary() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::PrimaryResponse, RejectReason::Busy },
                              { FrameClass::ServiceResponse, RejectReason::Busy }
                          }));
    CHECK(session.Start(), "ServiceParallel: Start connects");

    RequestResult pr{}, sr{};
    std::thread pth([&] { pr = session.RequestPrimary(B("PRI")); });
    CHECK(tp->WaitForSend(), "ServiceParallel: primary sent");
    std::thread sth([&] { sr = session.RequestService(B("SRV")); });
    CHECK(tp->WaitForSend(), "ServiceParallel: service sent (parallel to primary)");

    tp->InjectRecv(NT("PRI"));   // ScriptedClassifier[0] → PrimaryResponse
    tp->InjectRecv(NT("SRV"));   // ScriptedClassifier[1] → ServiceResponse

    pth.join();
    sth.join();
    CHECK(pr.status == RequestStatus::Response && pr.frame == B("PRI"),
          "ServiceParallel: primary got its own response");
    CHECK(sr.status == RequestStatus::Response && sr.frame == B("SRV"),
          "ServiceParallel: service got its own response");
    session.Stop();
}

// deviceBusy-кадр на primary → {Busy} НЕГАЙНО (без очікування таймауту).
static void TestRejectPrimaryBusy() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::RejectPrimary, RejectReason::Busy }
                          }));
    CHECK(session.Start(), "RejectPrimaryBusy: Start connects");

    RequestResult r{};
    std::thread th([&] { r = session.RequestPrimary(B("REQ")); });
    CHECK(tp->WaitForSend(), "RejectPrimaryBusy: primary sent");
    tp->InjectRecv(NT("busy"));   // → RejectPrimary/Busy
    th.join();
    CHECK(r.status == RequestStatus::Busy, "RejectPrimaryBusy: result {Busy} immediately");
    session.Stop();
}

// RejectService з reason=Unsupported → service завершується {Unsupported}.
static void TestRejectService() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::RejectService, RejectReason::Unsupported }
                          }));
    CHECK(session.Start(), "RejectService: Start connects");

    RequestResult r{};
    std::thread th([&] { r = session.RequestService(B("SRV")); });
    CHECK(tp->WaitForSend(), "RejectService: service sent");
    tp->InjectRecv(NT("notimpl"));   // → RejectService/Unsupported
    th.join();
    CHECK(r.status == RequestStatus::Unsupported, "RejectService: result {Unsupported}");
    session.Stop();
}

// RejectBoth (неоднозначний reject при обох pending) → обидві доріжки завершуються
// + сесія в desync (IsDesynchronized()).
static void TestRejectBoth() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::RejectBoth, RejectReason::Unsupported }
                          }));
    CHECK(session.Start(), "RejectBoth: Start connects");

    RequestResult pr{}, sr{};
    std::thread pth([&] { pr = session.RequestPrimary(B("PRI")); });
    CHECK(tp->WaitForSend(), "RejectBoth: primary sent");
    std::thread sth([&] { sr = session.RequestService(B("SRV")); });
    CHECK(tp->WaitForSend(), "RejectBoth: service sent");

    tp->InjectRecv(NT("ambiguous"));   // → RejectBoth → обидві + desync

    pth.join();
    sth.join();
    CHECK(pr.status == RequestStatus::Unsupported, "RejectBoth: primary completed");
    CHECK(sr.status == RequestStatus::Unsupported, "RejectBoth: service completed");
    CHECK(session.IsDesynchronized(), "RejectBoth: session desynchronized");
    session.Stop();
}

// Unsolicited-кадр → unsolicited-хендлер на dispatcher-потоці (НЕ на потоці інжектора).
static void TestUnsolicitedToHandler() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    auto session = std::make_unique<DeviceSession>(
        std::move(transport),
        std::make_unique<NullTerminatedFramer>(),
        std::make_unique<ScriptedClassifier>(std::deque<Classification>{
            { FrameClass::Unsolicited, RejectReason::Busy }
        }));

    std::mutex umtx;
    std::condition_variable ucv;
    std::vector<std::vector<uint8_t>> unsol;
    std::thread::id handlerThread;
    session->SetUnsolicitedHandler([&](std::vector<uint8_t> f) {
        std::lock_guard<std::mutex> lk(umtx);
        handlerThread = std::this_thread::get_id();
        unsol.push_back(std::move(f));
        ucv.notify_all();
    });
    CHECK(session->Start(), "Unsolicited: Start connects");

    const std::thread::id injectorThread = std::this_thread::get_id();
    tp->InjectRecv(NT("EVENT"));   // → Unsolicited → у dispatch-чергу

    {
        std::unique_lock<std::mutex> lk(umtx);
        CHECK(ucv.wait_for(lk, std::chrono::seconds(2), [&] { return !unsol.empty(); }),
              "Unsolicited: handler invoked");
        CHECK(unsol.size() == 1 && unsol[0] == B("EVENT"),
              "Unsolicited: frame delivered to handler");
        CHECK(handlerThread != injectorThread,
              "Unsolicited: handler runs on dispatcher thread, not injector/reader");
    }
    session->Stop();
}

// Другий primary під час активного першого → {Concurrent} (без відправки в мережу).
static void TestSecondPrimaryConcurrent() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "SecondPrimaryConcurrent: Start connects");

    RequestResult first{};
    std::thread th([&] { first = session.RequestPrimary(B("REQ")); });
    CHECK(tp->WaitForSend(), "SecondPrimaryConcurrent: first primary pending");

    RequestResult second = session.RequestPrimary(B("REQ2"));
    CHECK(second.status == RequestStatus::Concurrent,
          "SecondPrimaryConcurrent: second primary {Concurrent}");
    CHECK(tp->SentCount() == 1 && !second.sent, "SecondPrimaryConcurrent: concurrent request not sent to wire, sent=false");

    session.Stop();   // звільнити перший
    th.join();
    CHECK(first.status == RequestStatus::Stopped && first.sent,
          "SecondPrimaryConcurrent: first released by Stop, sent=true");
    const RequestResult late = session.RequestPrimary(B("REQ3"));
    CHECK(late.status == RequestStatus::Stopped && !late.sent, "SecondPrimaryConcurrent: request after Stop, sent=false");
}

// Другий service під час активного першого → {Concurrent} (без відправки в мережу).
// Дзеркало TestSecondPrimaryConcurrent для service-доріжки (pending.active → Concurrent).
static void TestSecondServiceConcurrent() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "SecondServiceConcurrent: Start connects");

    RequestResult first{};
    std::thread th([&] { first = session.RequestService(B("SRV")); });
    CHECK(tp->WaitForSend(), "SecondServiceConcurrent: first service pending");

    RequestResult second = session.RequestService(B("SRV2"));
    CHECK(second.status == RequestStatus::Concurrent,
          "SecondServiceConcurrent: second service {Concurrent}");
    CHECK(tp->SentCount() == 1, "SecondServiceConcurrent: concurrent request not sent to wire");

    session.Stop();   // звільнити перший
    th.join();
    CHECK(first.status == RequestStatus::Stopped,
          "SecondServiceConcurrent: first released by Stop");
}

// FrameOptions{leadingDelimiter=true} → надісланий кадр РЕАЛЬНО починається з 0x00
// (PingDevice-хендшейк). Перевіряємо крізь захоплення надісланих байтів
// LoopbackTransport::Sent(): перший байт відповідного кадру == 0x00.
static void TestLeadingDelimiterOnWire() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "LeadingDelim: Start connects");

    // Контроль: БЕЗ опції провідного 0x00 нема (payload "PRI" → перший байт 'P').
    RequestResult ctrl{};
    std::thread cth([&] { ctrl = session.RequestPrimary(B("PRI")); });
    CHECK(tp->WaitForSend(), "LeadingDelim: control primary sent");
    tp->InjectRecv(NT("PRI"));   // EchoClassifier → PrimaryResponse → завершує контроль
    cth.join();
    CHECK(ctrl.status == RequestStatus::Response, "LeadingDelim: control primary completed");

    // Primary з leadingDelimiter → перший байт надісланого кадру == 0x00.
    RequestResult pr{};
    std::thread pth([&] { pr = session.RequestPrimary(B("PRI"), -1, FrameOptions{true}); });
    CHECK(tp->WaitForSend(), "LeadingDelim: primary(leadingDelimiter) sent");
    // Service з leadingDelimiter (паралельна доріжка) → також провідний 0x00.
    RequestResult sr{};
    std::thread sth([&] { sr = session.RequestService(B("SRV"), -1, FrameOptions{true}); });
    CHECK(tp->WaitForSend(), "LeadingDelim: service(leadingDelimiter) sent");

    auto sent = tp->Sent();
    CHECK(sent.size() == 3, "LeadingDelim: three frames captured");
    CHECK(sent.size() >= 1 && !sent[0].empty() && sent[0][0] != 0x00,
          "LeadingDelim: control frame has NO leading 0x00 (starts with payload)");
    CHECK(sent.size() >= 2 && !sent[1].empty() && sent[1][0] == 0x00,
          "LeadingDelim: primary(leadingDelimiter) frame starts with 0x00");
    CHECK(sent.size() >= 3 && !sent[2].empty() && sent[2][0] == 0x00,
          "LeadingDelim: service(leadingDelimiter) frame starts with 0x00");

    session.Stop();   // звільнити ще-активні leading-delim pending
    pth.join();
    sth.join();
    CHECK(pr.status == RequestStatus::Stopped && sr.status == RequestStatus::Stopped,
          "LeadingDelim: leading-delim pendings released by Stop");
}

// Лічильник подій стану з'єднання — для детермінованого очікування (ре)конекту
// без sleep (підписується через SetConnectionStateHandler ДО Start).
struct StateWaiter {
    std::mutex m;
    std::condition_variable cv;
    int ups = 0;
    int downs = 0;
    void On(bool up) {
        std::lock_guard<std::mutex> lk(m);
        if (up) ++ups; else ++downs;
        cv.notify_all();
    }
    bool WaitUps(int n, int timeoutMs = 3000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return ups >= n; });
    }
};

// Таймаут primary: мовчання пристрою → {Timeout} + сесія в desync.
static void TestPrimaryTimeout() {
    SessionConfig cfg;
    cfg.autoReconnect      = true;
    cfg.primaryTimeoutMs   = 120;
    cfg.reconnectDelayMs   = 10;
    cfg.reconnectMaxDelayMs = 40;
    cfg.connectDeadlineMs  = 2000;
    auto transport = std::make_unique<LoopbackTransport>();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>(), cfg);
    CHECK(session.Start(), "PrimaryTimeout: Start connects");

    RequestResult r = session.RequestPrimary(B("REQ"));   // жодної відповіді → таймаут
    CHECK(r.status == RequestStatus::Timeout, "PrimaryTimeout: result {Timeout}");
    CHECK(session.IsDesynchronized(), "PrimaryTimeout: session desynchronized after timeout");
    session.Stop();
}

// desync блокує primary, але НЕ service; MarkSynchronized() знімає.
static void TestDesyncBlocksPrimaryNotService() {
    SessionConfig cfg;
    cfg.autoReconnect = false;   // без churn реконекту — спостерігаємо чистий desync
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::ServiceResponse, RejectReason::Busy },
                              { FrameClass::PrimaryResponse, RejectReason::Busy }
                          }), cfg);
    CHECK(session.Start(), "DesyncBlocks: Start connects");

    // Ввести desync через таймаут primary (короткий timeout, без відповіді).
    RequestResult t = session.RequestPrimary(B("X"), 100);
    CHECK(t.status == RequestStatus::Timeout && t.sent, "DesyncBlocks: inducer primary timed out, sent=true");
    CHECK(session.IsDesynchronized(), "DesyncBlocks: desynchronized");
    tp->WaitForSend();   // спожити send індьюсера X

    // У desync новий primary → {Desynchronized} НЕГАЙНО, без відправки в мережу.
    size_t sentBefore = tp->SentCount();
    RequestResult p = session.RequestPrimary(B("Y"), 100);
    CHECK(p.status == RequestStatus::Desynchronized, "DesyncBlocks: primary rejected {Desynchronized}");
    CHECK(tp->SentCount() == sentBefore && !p.sent, "DesyncBlocks: desynced primary not sent to wire, sent=false");

    // Service дозволено навіть у desync (для відновлення).
    RequestResult sr{};
    std::thread sth([&] { sr = session.RequestService(B("SRV")); });
    CHECK(tp->WaitForSend(), "DesyncBlocks: service sent despite desync");
    tp->InjectRecv(NT("srvresp"));   // ScriptedClassifier[0] → ServiceResponse
    sth.join();
    CHECK(sr.status == RequestStatus::Response, "DesyncBlocks: service completes in desync");

    // MarkSynchronized() знімає desync — primary знову дозволено.
    session.MarkSynchronized();
    CHECK(!session.IsDesynchronized(), "DesyncBlocks: MarkSynchronized clears desync");
    RequestResult pr{};
    std::thread pth([&] { pr = session.RequestPrimary(B("Z")); });
    CHECK(tp->WaitForSend(), "DesyncBlocks: primary sent after MarkSynchronized");
    tp->InjectRecv(NT("priresp"));   // ScriptedClassifier[1] → PrimaryResponse
    pth.join();
    CHECK(pr.status == RequestStatus::Response, "DesyncBlocks: primary works after resync");
    session.Stop();
}

// Stale-frame після таймауту+реконекту: пізня відповідь старого запиту не завершує
// новий primary. ЩО САМЕ доводить цей тест (див. коментар про рівні захисту
// в DeviceSession.cpp біля primaryLive): основний захист — це desync + звільнення
// доріжки при таймауті + реконект. На момент прильоту STALE активного primary НЕМА
// (таймаут звільнив доріжку, а desync блокує новий, поки драйвер не викличе
// MarkSynchronized), тож кадр відкидається на `!active` і НЕ буферизується «на потім».
// Далі новий primary заводить власну доріжку й завершується ВЛАСНОЮ відповіддю —
// доказ, що stale не осів у стані. (Гілку epoch-mismatch при active-pending через
// чорний ящик не досягти — тому окремого тесту на неї свідомо нема.)
static void TestStaleFrameAfterReconnect() {
    SessionConfig cfg;
    cfg.autoReconnect      = true;
    cfg.primaryTimeoutMs   = 120;
    cfg.reconnectDelayMs   = 10;
    cfg.reconnectMaxDelayMs = 40;
    cfg.connectDeadlineMs  = 2000;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::PrimaryResponse, RejectReason::Busy },  // stale — відкинути
                              { FrameClass::PrimaryResponse, RejectReason::Busy }   // відповідь новому
                          }), cfg);
    StateWaiter sw;
    session.SetConnectionStateHandler([&](bool up) { sw.On(up); });
    CHECK(session.Start(), "StaleFrame: Start connects");
    CHECK(sw.WaitUps(1), "StaleFrame: initial connect state(true)");

    // primary тайм-аутить → desync + reconnectRequested → супервізор реконектить.
    RequestResult t = session.RequestPrimary(B("OLD"));
    CHECK(t.status == RequestStatus::Timeout, "StaleFrame: old primary timed out");
    tp->WaitForSend();   // спожити send старого primary
    CHECK(sw.WaitUps(2), "StaleFrame: supervisor reconnected (2nd state(true))");

    // Передумова, на якій тримається доказ: на момент прильоту STALE активного primary
    // НЕМА — таймаут звільнив доріжку, і сесія в desync (тому новий primary поки
    // заборонено). Саме `!active` (а не порівняння epoch) і відкине stale-кадр.
    CHECK(session.IsDesynchronized(),
          "StaleFrame: desynced after timeout — no active primary track when stale arrives");

    // Пізня відповідь СТАРОГО запиту прилітає вже після реконекту. Активного primary
    // нема (desync блокує новий) — має бути безпечно відкинута, НЕ збережена «на потім».
    tp->InjectRecv(NT("STALE"));   // ScriptedClassifier[0] → PrimaryResponse (dropped на !active)

    // Stale-кадр НЕ змінив стану сесії (desync лишився; MarkSynchronized ще не викликано) —
    // тобто його точно не застосовано до жодної доріжки.
    CHECK(session.IsDesynchronized(),
          "StaleFrame: stale frame did not touch session state (still desynced)");

    // Драйвер відновив синхронізацію → новий primary дозволено.
    session.MarkSynchronized();
    RequestResult nr{};
    std::thread th([&] { nr = session.RequestPrimary(B("NEW")); });
    CHECK(tp->WaitForSend(), "StaleFrame: new primary sent");
    tp->InjectRecv(NT("NEWRESP"));   // ScriptedClassifier[1] → PrimaryResponse → completes NEW
    th.join();
    CHECK(nr.status == RequestStatus::Response && nr.frame == B("NEWRESP"),
          "StaleFrame: new primary completed by its own response, stale not applied");
    session.Stop();
}

// Таймаут service: {Timeout} без desync, з карантином — пізній дубль не завершує
// новий service.
static void TestServiceTimeoutQuarantine() {
    SessionConfig cfg;
    cfg.autoReconnect = false;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::ServiceResponse, RejectReason::Busy },  // пізній дубль
                              { FrameClass::ServiceResponse, RejectReason::Busy }   // відповідь новому
                          }), cfg);
    CHECK(session.Start(), "ServiceQuarantine: Start connects");

    RequestResult t = session.RequestService(B("A"), 100);   // мовчання → таймаут
    CHECK(t.status == RequestStatus::Timeout, "ServiceQuarantine: service timed out");
    CHECK(!session.IsDesynchronized(), "ServiceQuarantine: service timeout does NOT desync");
    tp->WaitForSend();   // спожити send першого service

    RequestResult sr{};
    std::thread sth([&] { sr = session.RequestService(B("B")); });
    CHECK(tp->WaitForSend(), "ServiceQuarantine: new service sent");

    // Пізній дубль відповіді старого (timed-out) service — карантин має проковтнути.
    tp->InjectRecv(NT("late-dup"));   // ScriptedClassifier[0] → ServiceResponse (swallowed)
    // Справжня відповідь новому service.
    tp->InjectRecv(NT("real"));       // ScriptedClassifier[1] → ServiceResponse → completes B
    sth.join();
    CHECK(sr.status == RequestStatus::Response && sr.frame == B("real"),
          "ServiceQuarantine: new service completed by its own response, not the late dup");
    session.Stop();
}

// Карантин ОБМЕЖЕНИЙ — service таймаутить, пізнього дубля НЕ приходить; після вікна
// карантину новий service має завершитись СВОЄЮ відповіддю (а не бути проковтнутим назавжди).
static void TestServiceQuarantineExpiresWithoutDuplicate() {
    SessionConfig cfg;
    cfg.autoReconnect   = false;   // без реконекту — карантин НЕ скидається обривом
    cfg.serviceTimeoutMs = 30;     // мале вікно карантину, щоб детерміновано його перетнути
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ScriptedClassifier>(std::deque<Classification>{
                              { FrameClass::ServiceResponse, RejectReason::Busy }  // відповідь новому
                          }), cfg);
    CHECK(session.Start(), "QuarantineExpires: Start connects");

    RequestResult t = session.RequestService(B("A"));   // default=30ms → мовчання → таймаут
    CHECK(t.status == RequestStatus::Timeout, "QuarantineExpires: service A timed out");
    CHECK(tp->WaitForSend(), "QuarantineExpires: A reached wire");

    // Пізнього дубля НЕ інжектимо. Перечекати вікно карантину (serviceTimeoutMs=30мс) з запасом —
    // це ЄДИНИЙ спосіб детерміновано перевірити «після вікна кадр легітимний» (вікно — за годинником).
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    RequestResult sr{};
    std::thread sth([&] { sr = session.RequestService(B("B"), 2000); });
    CHECK(tp->WaitForSend(), "QuarantineExpires: new service B sent");
    tp->InjectRecv(NT("own"));   // ВЛАСНА відповідь B — вікно минуло, НЕ карантинити
    sth.join();
    CHECK(sr.status == RequestStatus::Response && sr.frame == B("own"),
          "QuarantineExpires: B completed by its own response (quarantine window expired, not swallowed)");
    session.Stop();
}

// Класифікатор-подвійник протоколу, де відмова не називає метод: клас виводить із зайнятих доріжок, а не зі
// сценарію, і пам'ятає, чи бачив відмову саме при «primary є, service порожній».
class UnnamedRejectClassifier : public IFrameClassifier {
public:
    explicit UnnamedRejectClassifier(std::atomic<int>& primaryOnlyRejects) : primaryOnlyRejects_(primaryOnlyRejects) {}
    Classification Classify(const PendingView& pv, const std::vector<uint8_t>& frame) override {
        if (frame == B("notImplemented")) {
            if (pv.primary && pv.service) return { FrameClass::RejectBoth, RejectReason::Unsupported };
            if (pv.service)               return { FrameClass::RejectService, RejectReason::Unsupported };
            if (!pv.primary)              return { FrameClass::Unsolicited, RejectReason::Unsupported };
            primaryOnlyRejects_.fetch_add(1);
            return { FrameClass::RejectPrimary, RejectReason::Unsupported };
        }
        if (frame == B("status"))
            return { pv.service ? FrameClass::ServiceResponse : FrameClass::Unsolicited, RejectReason::Busy };
        return { pv.primary ? FrameClass::PrimaryResponse : FrameClass::Unsolicited, RejectReason::Busy };
    }
private:
    std::atomic<int>& primaryOnlyRejects_;
};

// Гроші (#122): опитування стану не дістало відповіді, оплата вже на дроті, доріжка service порожня -
// і приходить запізніла відмова на те опитування. У вікні карантину вона оплати не завершує; після вікна
// та сама відмова завершує primary одразу, як і раніше.
static void TestLateServiceRejectDoesNotFinishPrimary(bool insideWindow) {
    const std::string tag = insideWindow ? "LateReject[вікно]: " : "LateReject[після вікна]: ";
    SessionConfig cfg;
    cfg.autoReconnect    = false;
    cfg.serviceTimeoutMs = insideWindow ? 10000 : 30;   // вікно карантину рахується від конфіга, не від виклику
    std::atomic<int> primaryOnlyRejects{ 0 };
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport), std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<UnnamedRejectClassifier>(primaryOnlyRejects), cfg);
    CHECK(session.Start(), (tag + "Start connects").c_str());

    CHECK(session.RequestService(B("poll"), 50).status == RequestStatus::Timeout, (tag + "опитування не дістало відповіді").c_str());
    CHECK(tp->WaitForSend(), (tag + "опитування було на дроті").c_str());
    if (!insideWindow) std::this_thread::sleep_for(std::chrono::milliseconds(150));

    RequestResult r{};
    std::thread th([&] { r = session.RequestPrimary(B("Purchase"), 5000); });
    CHECK(tp->WaitForSend(), (tag + "оплата на дроті").c_str());
    tp->InjectRecv(NT("notImplemented"));
    tp->InjectRecv(NT("approved"));
    th.join();

    CHECK(primaryOnlyRejects.load() == 1, (tag + "відмова прийшла, коли зайнята лише primary").c_str());
    if (insideWindow)
        CHECK(r.status == RequestStatus::Response && r.frame == B("approved"),
              (tag + "оплату завершила її власна відповідь, а не чужа відмова").c_str());
    else
        CHECK(r.status == RequestStatus::Unsupported, (tag + "відмова завершує primary одразу").c_str());
    session.Stop();
}

// Одне опитування лишилось без відповіді, наступні термінал відповідає вчасно (#143). Карантин коштує
// щонайбільше ще одного опитування, а не всіх до кінця операції. Вікно карантину довше за весь тест:
// відповіді повертає погашений борг, а не годинник.
static void TestOneLostPollDoesNotMuteNext() {
    SessionConfig cfg;
    cfg.autoReconnect    = false;
    cfg.serviceTimeoutMs = 10000;
    std::atomic<int> primaryOnlyRejects{ 0 };
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport), std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<UnnamedRejectClassifier>(primaryOnlyRejects), cfg);
    CHECK(session.Start(), "LostPoll: Start connects");
    CHECK(session.RequestService(B("poll"), 50).status == RequestStatus::Timeout, "LostPoll: перше опитування без відповіді");
    CHECK(tp->WaitForSend(), "LostPoll: перше опитування було на дроті");

    int answered = 0;
    for (int i = 0; i < 4; ++i) {
        RequestResult r{};
        std::thread th([&] { r = session.RequestService(B("poll"), 1500); });
        CHECK(tp->WaitForSend(), "LostPoll: наступне опитування на дроті");
        tp->InjectRecv(NT("status"));
        th.join();
        if (r.status == RequestStatus::Response) ++answered;
    }
    CHECK(answered >= 3, ("LostPoll: одне опитування без відповіді коштує щонайбільше ще одного (відповідей "
                          + std::to_string(answered) + " з 4)").c_str());
    session.Stop();
}

// Гроші (#122 разом із #143): термінал не знає опитування і відмовляє щоразу із запізненням. Відмова на перше
// опитування прийшла за життя другого, друге теж дістало тайм-аут, його відмова приходить уже на оплату.
// Погашений борг першого не має знімати захисту від другої відмови.
static void TestSecondLateRejectDoesNotFinishPrimary() {
    SessionConfig cfg;
    cfg.autoReconnect    = false;
    cfg.serviceTimeoutMs = 10000;
    std::atomic<int> primaryOnlyRejects{ 0 };
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport), std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<UnnamedRejectClassifier>(primaryOnlyRejects), cfg);
    CHECK(session.Start(), "SecondLateReject: Start connects");
    CHECK(session.RequestService(B("poll"), 50).status == RequestStatus::Timeout, "SecondLateReject: перше опитування - тайм-аут");
    CHECK(tp->WaitForSend(), "SecondLateReject: перше опитування було на дроті");

    RequestResult second{};
    std::thread poll([&] { second = session.RequestService(B("poll"), 1500); });
    CHECK(tp->WaitForSend(), "SecondLateReject: друге опитування на дроті");
    tp->InjectRecv(NT("notImplemented"));
    poll.join();
    CHECK(second.status == RequestStatus::Timeout, "SecondLateReject: відмова на перше опитування другого не завершила");

    RequestResult r{};
    std::thread th([&] { r = session.RequestPrimary(B("Purchase"), 5000); });
    CHECK(tp->WaitForSend(), "SecondLateReject: оплата на дроті");
    tp->InjectRecv(NT("notImplemented"));
    tp->InjectRecv(NT("approved"));
    th.join();
    CHECK(primaryOnlyRejects.load() == 1, "SecondLateReject: друга відмова прийшла, коли зайнята лише primary");
    CHECK(r.status == RequestStatus::Response && r.frame == B("approved"),
          "SecondLateReject: оплату завершила її власна відповідь, а не відмова на друге опитування");
    session.Stop();
}

// Обрив під час in-flight запиту → pending {Disconnected} + автоматичний реконект.
static void TestDisconnectDuringPending() {
    SessionConfig cfg;
    cfg.autoReconnect      = true;
    cfg.reconnectDelayMs   = 10;
    cfg.reconnectMaxDelayMs = 40;
    cfg.connectDeadlineMs  = 2000;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>(), cfg);
    StateWaiter sw;
    session.SetConnectionStateHandler([&](bool up) { sw.On(up); });
    CHECK(session.Start(), "DisconnectDuringPending: Start connects");
    CHECK(sw.WaitUps(1), "DisconnectDuringPending: initial connect");

    RequestResult r{};
    std::thread th([&] { r = session.RequestPrimary(B("REQ")); });
    CHECK(tp->WaitForSend(), "DisconnectDuringPending: request in-flight");

    tp->ForceRemoteClose();   // обрив під час очікування відповіді
    th.join();
    CHECK(r.status == RequestStatus::Disconnected && r.sent,
          "DisconnectDuringPending: pending completes {Disconnected}, sent=true");
    CHECK(sw.WaitUps(2), "DisconnectDuringPending: supervisor reconnected after drop");
    session.Stop();
}

// Провал ПЕРШОГО Open: супервізор має прокинутись за reconnectRequested_
// (не лише !connected_) і перепідключитись.
static void TestInitialOpenFailure() {
    SessionConfig cfg;
    cfg.autoReconnect      = true;
    cfg.reconnectDelayMs   = 10;
    cfg.reconnectMaxDelayMs = 40;
    cfg.connectDeadlineMs  = 2000;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    tp->ScriptFailNextOpen();   // перший Open провалиться (без state(true))
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>(), cfg);
    StateWaiter sw;
    session.SetConnectionStateHandler([&](bool up) { sw.On(up); });
    session.Start();   // Open fail → супервізор має ретраїти
    CHECK(sw.WaitUps(1), "InitialOpenFailure: supervisor reconnects after failed initial Open");
    CHECK(session.IsConnected(), "InitialOpenFailure: session connected after retry");
    session.Stop();
}

// reconnectMaxTries РЕАЛЬНО обмежує — при постійному фейлі Open супервізор робить
// РІВНО maxTries спроб реконекту, тоді ідлить (не крутить Close+Open вічно).
static void TestReconnectMaxTries() {
    SessionConfig cfg;
    cfg.autoReconnect      = true;
    cfg.reconnectDelayMs   = 5;
    cfg.reconnectMaxDelayMs = 20;
    cfg.reconnectMaxTries  = 3;      // бюджет спроб реконекту
    cfg.connectDeadlineMs  = 200;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>(), cfg);
    StateWaiter sw;
    session.SetConnectionStateHandler([&](bool up) { sw.On(up); });
    CHECK(session.Start(), "ReconnectMaxTries: Start connects");
    CHECK(sw.WaitUps(1), "ReconnectMaxTries: initial connect");
    CHECK(tp->OpenCount() == 1, "ReconnectMaxTries: exactly one Open at Start");

    tp->ScriptFailAllOpens();   // кожен наступний Open реконекту провалюється (без state(true))
    tp->ForceRemoteClose();     // обрив → супервізор ретраїть, усі спроби фейлять

    // Рівно maxTries спроб реконекту (кожна = 1 Open) поверх початкового Open.
    CHECK(tp->WaitForOpens(1 + 3), "ReconnectMaxTries: supervisor made maxTries reconnect attempts");

    // Перечекати понад backoff (<=20мс), щоб зловити «вічний цикл», якби латч не спрацював.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(tp->OpenCount() == 1 + 3,
          "ReconnectMaxTries: supervisor idles after maxTries (no infinite Close+Open)");
    CHECK(!session.IsConnected(), "ReconnectMaxTries: remains disconnected after giving up");
    const RequestResult r = session.RequestPrimary(B("REQ"));
    CHECK(r.status == RequestStatus::Disconnected && !r.sent, "ReconnectMaxTries: request without a link, sent=false");
    session.Stop();
}

// === Інваріанти сесії (device-core.md §5.6): потокобезпека, precedence, reentrancy, quiescence, події обміну ===

// Реентрантний Request з unsolicited-хендлера: хендлер (на dispatcher-потоці) кличе
// RequestService. НЕ має вішати, бо dispatcher ≠ reader — відповідь класифікується на
// reader-потоці (InjectRecv), доки dispatcher чекає на cv_. Watchdog ловить дедлок.
static void TestReentrantRequestFromUnsolicited() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    auto session = std::make_unique<DeviceSession>(
        std::move(transport),
        std::make_unique<NullTerminatedFramer>(),
        std::make_unique<ScriptedClassifier>(std::deque<Classification>{
            { FrameClass::Unsolicited, RejectReason::Busy },      // тригер реентрантного service
            { FrameClass::ServiceResponse, RejectReason::Busy }   // відповідь реентрантному service
        }));
    DeviceSession* sp = session.get();

    std::mutex rmtx;
    std::condition_variable rcv;
    RequestResult reentrant{};
    bool done = false;
    session->SetUnsolicitedHandler([&, sp](std::vector<uint8_t>) {
        // Реентрантний виклик із dispatcher-потоку — не має самозаблокуватись.
        RequestResult r = sp->RequestService(B("REENTRANT"));
        std::lock_guard<std::mutex> lk(rmtx);
        reentrant = r; done = true; rcv.notify_all();
    });
    CHECK(session->Start(), "ReentrantRequest: Start connects");

    tp->InjectRecv(NT("EVENT"));    // → Unsolicited → dispatcher кличе RequestService
    CHECK(tp->WaitForSend(), "ReentrantRequest: reentrant service reached wire");
    tp->InjectRecv(NT("SRVRESP"));  // → ServiceResponse → завершує реентрантний service

    {
        std::unique_lock<std::mutex> lk(rmtx);
        CHECK(rcv.wait_for(lk, std::chrono::seconds(3), [&] { return done; }),
              "ReentrantRequest: reentrant service completed (no self-deadlock)");
        CHECK(reentrant.status == RequestStatus::Response,
              "ReentrantRequest: reentrant service got its response");
    }
    session->Stop();
}

// Stop() з unsolicited-хендлера (dispatcher-потік): має завершитись БЕЗ self-join
// (Stop, крок зупинки dispatcher — детект потоку; фінальний join у ~DeviceSession). Watchdog ловить дедлок.
static void TestStopFromUnsolicited() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    auto session = std::make_unique<DeviceSession>(
        std::move(transport),
        std::make_unique<NullTerminatedFramer>(),
        std::make_unique<ScriptedClassifier>(std::deque<Classification>{
            { FrameClass::Unsolicited, RejectReason::Busy }
        }));
    DeviceSession* sp = session.get();

    std::mutex dmtx;
    std::condition_variable dcv;
    bool stopped = false;
    session->SetUnsolicitedHandler([&, sp](std::vector<uint8_t>) {
        sp->Stop();   // Stop із dispatcher-потоку — без self-join
        std::lock_guard<std::mutex> lk(dmtx); stopped = true; dcv.notify_all();
    });
    CHECK(session->Start(), "StopFromUnsolicited: Start connects");

    tp->InjectRecv(NT("EVENT"));   // → Unsolicited → dispatcher кличе Stop()
    {
        std::unique_lock<std::mutex> lk(dmtx);
        CHECK(dcv.wait_for(lk, std::chrono::seconds(3), [&] { return stopped; }),
              "StopFromUnsolicited: Stop() from dispatcher returned (no self-join)");
    }
    // Фінальний join dispatcher-а — у ~DeviceSession з цього (не-dispatcher) потоку.
    session.reset();
    CHECK(true, "StopFromUnsolicited: destroyed cleanly (final join in dtor)");
}

// Чанк із 2 unsolicited-кадрами; перший хендлер кличе Stop() з dispatcher-потоку —
// ДРУГИЙ хендлер того ж drain-циклу НЕ має спрацювати («нуль колбеків» після Stop).
static void TestStopFromUnsolicitedMidChunk() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    auto session = std::make_unique<DeviceSession>(
        std::move(transport),
        std::make_unique<NullTerminatedFramer>(),
        std::make_unique<ScriptedClassifier>(std::deque<Classification>{
            { FrameClass::Unsolicited, RejectReason::Busy },   // кадр 1 → Stop()
            { FrameClass::Unsolicited, RejectReason::Busy }    // кадр 2 → НЕ доставляти
        }));
    DeviceSession* sp = session.get();

    std::mutex dmtx;
    std::condition_variable dcv;
    std::atomic<int> handlerCalls{ 0 };
    std::atomic<bool> injected{ false };
    bool firstDone = false;
    session->SetUnsolicitedHandler([&, sp](std::vector<uint8_t>) {
        const int n = handlerCalls.fetch_add(1) + 1;
        if (n == 1) {
            // Дочекатися, поки інжектор доставить ВЕСЬ чанк (обидва кадри вже в dispatch-черзі),
            // аби Stop() гарантовано спрацював, коли 2-й хендлер уже стоїть у черзі drain-циклу.
            while (!injected.load()) std::this_thread::yield();
            sp->Stop();   // реентрантний Stop() з першого кадру чанку
            std::lock_guard<std::mutex> lk(dmtx); firstDone = true; dcv.notify_all();
        }
    });
    CHECK(session->Start(), "StopMidChunk: Start connects");

    // Два кадри в ОДНОМУ чанку → framer віддає 2 → OnBytes ставить у чергу 2 unsolicited.
    std::vector<uint8_t> chunk = NT("E1");
    { auto e2 = NT("E2"); chunk.insert(chunk.end(), e2.begin(), e2.end()); }
    tp->InjectRecv(chunk);        // OnBytes СИНХРОННО на цьому потоці ставить обидва в чергу
    injected.store(true);         // тепер перший хендлер може кликати Stop()

    {
        std::unique_lock<std::mutex> lk(dmtx);
        CHECK(dcv.wait_for(lk, std::chrono::seconds(3), [&] { return firstDone; }),
              "StopMidChunk: first handler ran and called Stop()");
    }
    session.reset();   // ~DeviceSession — фінальний join dispatcher
    CHECK(handlerCalls.load() == 1,
          "StopMidChunk: second unsolicited NOT delivered after reentrant Stop()");
}

// Precedence вердиктів: Send провалюється із СИНХРОННИМ state(false). pending має
// завершитись РІВНО одним джерелом. Без реконект-churn (autoReconnect=false) джерело —
// precedence-блок RequestPrimary → SendFailed; disconnect зареєстровано (IsConnected=false),
// але pending НЕ переписано вдруге.
static void TestSendFailedVsDisconnected() {
    SessionConfig cfg;
    cfg.autoReconnect = false;   // без супервізора-конкурента — детермінований precedence
    cfg.primaryTimeoutMs = 2000;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    tp->SetStateMode(LoopbackStateMode::Inline);   // state(false) синхронно з Send
    tp->ScriptFailNextSend(/*withSyncState=*/true);
    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>(), cfg);
    CHECK(session.Start(), "SendFailedVsDisconnected: Start connects");

    RequestResult r = session.RequestPrimary(B("REQ"));
    // Обидва статуси — валідне завершення РІВНО одним джерелом; тут детерміновано SendFailed.
    CHECK(r.status == RequestStatus::SendFailed || r.status == RequestStatus::Disconnected,
          "SendFailedVsDisconnected: pending completed by exactly one source");
    CHECK(r.status == RequestStatus::SendFailed && r.sent,
          "SendFailedVsDisconnected: SendFailed wins (precedence, no double-complete), sent=true");
    CHECK(!session.IsConnected(),
          "SendFailedVsDisconnected: sync state(false) registered the disconnect");
    session.Stop();
}

// Quiescence: після Stop() — нуль НОВИХ колбеків; Stop не вішає (watchdog);
// запит після Stop → {Stopped}; знищення без колбеків.
static void TestCallbackQuiescenceAfterClose() {
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    auto session = std::make_unique<DeviceSession>(
        std::move(transport),
        std::make_unique<NullTerminatedFramer>(),
        std::make_unique<ScriptedClassifier>(std::deque<Classification>{
            { FrameClass::Unsolicited, RejectReason::Busy }
        }));

    std::atomic<int> unsolCount{0};
    std::atomic<int> stateCount{0};
    session->SetUnsolicitedHandler([&](std::vector<uint8_t>) { unsolCount.fetch_add(1); });
    session->SetConnectionStateHandler([&](bool) { stateCount.fetch_add(1); });
    CHECK(session->Start(), "Quiescence: Start connects");

    tp->InjectRecv(NT("EVENT"));   // подія в чергу — dispatcher має бути активним

    session->Stop();   // teardown; після повернення — dispatcher joined, транспорт закрито+відписано

    const int unsolAfter = unsolCount.load();
    const int stateAfter = stateCount.load();

    // Спроби спровокувати колбеки після Stop — усе no-op (транспорт закрито, dispatcher joined).
    tp->InjectRecv(NT("LATE"));
    tp->ForceRemoteClose();
    RequestResult r = session->RequestPrimary(B("AFTER"), 100);
    CHECK(r.status == RequestStatus::Stopped, "Quiescence: request after Stop → {Stopped}");

    CHECK(unsolCount.load() == unsolAfter, "Quiescence: no unsolicited callback after Stop");
    CHECK(stateCount.load() == stateAfter, "Quiescence: no state callback after Stop");

    session.reset();   // ~DeviceSession — фінальний join, без колбеків
    CHECK(unsolCount.load() == unsolAfter && stateCount.load() == stateAfter,
          "Quiescence: no callback during destruction");
}

// Клас кадру - за вмістом, а не за станом сесії: пізній кадр доходить до карантину як справжній.
class ExchangeClassifier : public IFrameClassifier {
public:
    Classification Classify(const PendingView&, const std::vector<uint8_t>& frame) override {
        if (frame == B("pri"))  return { FrameClass::PrimaryResponse, RejectReason::Busy };
        if (frame == B("srv"))  return { FrameClass::ServiceResponse, RejectReason::Busy };
        if (frame == B("both")) return { FrameClass::RejectBoth, RejectReason::Unsupported };
        return { FrameClass::Unsolicited, RejectReason::Busy };
    }
    bool IsPoll(const std::vector<uint8_t>& payload) const override { return payload == B("POLL"); }
};

static std::string Describe(const ExchangeEvent& e) {
    if (e.kind == ExchangeKind::Connect)
        return e.failure.kind == TransportFailureKind::None ? "connect" : "connect failed";
    if (e.kind == ExchangeKind::Close) return e.byPeer ? "close peer" : "close component";
    const std::string who = std::to_string(e.request) + (e.poll ? " poll " : " ");
    const std::string data = e.data ? std::string(e.data->begin(), e.data->end()) : "";
    if (e.kind == ExchangeKind::Tx) return "tx " + who + data;
    switch (e.state) {
    case ExchangeRxState::Frame:      return "rx " + who + "frame " + data;
    case ExchangeRxState::Incomplete: return "rx " + who + "incomplete " + std::to_string(e.bytes);
    case ExchangeRxState::Closed:     return "rx " + who + "closed";
    case ExchangeRxState::Timeout:    return "rx " + who + "timeout";
    case ExchangeRxState::Error:      return "rx " + who + "error " + std::to_string(e.code);
    default:
        return "rx " + who + (e.reason == FrameDropReason::Overflow ? "overflow " : "bad ") + std::to_string(e.bytes);
    }
}

// Події обміну: кожен кадр - рівно один rx з номером запиту, який він завершив, або 0; кінець запиту без кадру має
// власний rx.
static void TestExchangeEvents() {
    using Events = std::vector<std::string>;
    std::mutex mtx;
    Events seen;
    auto record = [&](const ExchangeEvent& e) {
        std::lock_guard<std::mutex> lk(mtx);
        seen.push_back(Describe(e));
    };
    // unordered: скільки останніх подій прийшло з різних потоків, тож їхнього порядку не порівнюємо.
    auto expect = [&](Events expected, std::size_t unordered, const char* name) {
        std::lock_guard<std::mutex> lk(mtx);
        Events got = std::move(seen);
        seen.clear();
        if (got.size() == expected.size()) std::sort(got.end() - unordered, got.end());
        CHECK(got == expected, name);
        if (got != expected) for (const auto& line : got) std::printf("    %s\n", line.c_str());
    };

    SessionConfig cfg;
    cfg.autoReconnect    = false;
    cfg.maxBufferedBytes = 16;
    {
        auto transport = std::make_unique<LoopbackTransport>();
        LoopbackTransport* tp = transport.get();
        tp->SetStateMode(LoopbackStateMode::Inline);
        DeviceSession session(std::move(transport), std::make_unique<NullTerminatedFramer>(),
                              std::make_unique<ExchangeClassifier>(), cfg);
        session.SetExchangeHandler(record);
        CHECK(session.Start(), "Exchange: Start connects");

        std::thread poll([&] { session.RequestService(B("POLL")); });
        CHECK(tp->WaitForSend(), "Exchange: опитування надіслано");
        tp->InjectRecv(NT("srv"));
        poll.join();
        expect({ "connect", "tx 1 poll POLL", "rx 1 poll frame srv" }, 0, "Exchange: запит із відповіддю");

        std::thread primary([&] { session.RequestPrimary(B("PAY")); });
        CHECK(tp->WaitForSend(), "Exchange: primary надіслано");
        std::thread service([&] { session.RequestService(B("ASK")); });
        CHECK(tp->WaitForSend(), "Exchange: service надіслано");
        tp->InjectRecv(NT("both"));
        primary.join();
        service.join();
        session.MarkSynchronized();
        expect({ "tx 2 PAY", "tx 3 ASK", "rx 2 frame both" }, 0, "Exchange: відмова двом запитам - один rx, номер primary");

        tp->InjectRecv(NT("event"));
        expect({ "rx 0 frame event" }, 0, "Exchange: кадр без запиту");

        CHECK(session.RequestService(B("ASK"), 30).status == RequestStatus::Timeout, "Exchange: service без відповіді");
        tp->WaitForSend();
        tp->InjectRecv(NT("srv"));
        expect({ "tx 4 ASK", "rx 4 timeout", "rx 0 frame srv" }, 0, "Exchange: тайм-аут і пізній проковтнутий кадр");

        tp->InjectRecv(B("12345678901234567890"));
        expect({ "rx 0 overflow 20" }, 0, "Exchange: переповнення");

        std::thread broken([&] { session.RequestPrimary(B("PAY")); });
        CHECK(tp->WaitForSend(), "Exchange: primary перед розривом надіслано");
        tp->InjectRecv(B("abc"));
        tp->ForceRemoteClose();
        broken.join();
        expect({ "tx 5 PAY", "close peer", "rx 5 closed" }, 2, "Exchange: розрив другим боком");

        session.Stop();
        expect({ "rx 0 incomplete 3" }, 0, "Exchange: незавершений кадр, другого close немає");
    }
    {
        auto transport = std::make_unique<LoopbackTransport>();
        LoopbackTransport* tp = transport.get();
        tp->SetStateMode(LoopbackStateMode::Inline);
        DeviceSession session(std::move(transport), std::make_unique<NullTerminatedFramer>(),
                              std::make_unique<ExchangeClassifier>(), cfg);
        session.SetExchangeHandler(record);
        CHECK(session.Start(), "Exchange[Stop]: Start connects");
        std::thread pending([&] { session.RequestPrimary(B("PAY")); });
        CHECK(tp->WaitForSend(), "Exchange[Stop]: primary надіслано");
        session.Stop();
        pending.join();
        expect({ "connect", "tx 1 PAY", "close component", "rx 1 closed" }, 2, "Exchange: Stop");
    }
}

// Виняток обробника обміну не доходить ні до запиту, ні до потоку читання: там він завершив би процес.
static void TestExchangeHandlerThrows() {
    SessionConfig cfg; cfg.autoReconnect = false;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    tp->SetStateMode(LoopbackStateMode::Inline);
    DeviceSession session(std::move(transport), std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ExchangeClassifier>(), cfg);
    std::atomic<int> thrown{ 0 };
    session.SetExchangeHandler([&](const ExchangeEvent&) { ++thrown; throw std::runtime_error("обробник"); });
    CHECK(session.Start(), "ExchangeThrows: Start connects");

    RequestResult reply{};
    std::thread request([&] { reply = session.RequestPrimary(B("PAY")); });
    CHECK(tp->WaitForSend(), "ExchangeThrows: primary надіслано");
    tp->InjectRecv(NT("pri"));
    request.join();
    CHECK(reply.status == RequestStatus::Response && reply.frame == B("pri"), "ExchangeThrows: та сама відповідь");
    session.Stop();
    CHECK(thrown == 4, "ExchangeThrows: обробник кидав на connect, tx, rx і close");
}

// Обробник обміну не кличеться під замком сесії. Питає інший потік: повторний замок того самого потоку MSVC перетворює
// на виняток, а його сесія ковтає.
static void TestExchangeHandlerOutsideLock() {
    SessionConfig cfg; cfg.autoReconnect = false;
    auto transport = std::make_unique<LoopbackTransport>();
    LoopbackTransport* tp = transport.get();
    tp->SetStateMode(LoopbackStateMode::Inline);
    DeviceSession session(std::move(transport), std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<ExchangeClassifier>(), cfg);
    std::atomic<int> events{ 0 }, answered{ 0 };
    std::mutex probesMutex;
    std::vector<std::thread> probes;
    session.SetExchangeHandler([&](const ExchangeEvent&) {
        ++events;
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> ready = done->get_future();
        std::thread probe([&session, done] { session.IsConnected(); done->set_value(); });
        if (ready.wait_for(std::chrono::seconds(1)) == std::future_status::ready) ++answered;
        std::lock_guard<std::mutex> lk(probesMutex);
        probes.push_back(std::move(probe));   // приєднаємо поза обробником: під замком сесії join завис би
    });
    CHECK(session.Start(), "ExchangeLock: Start connects");

    std::thread request([&] { session.RequestPrimary(B("PAY")); });
    CHECK(tp->WaitForSend(), "ExchangeLock: primary надіслано");
    tp->InjectRecv(NT("pri"));
    request.join();
    session.RequestService(B("ASK"), 30);
    tp->InjectRecv(B("abc"));
    session.Stop();
    for (auto& probe : probes) probe.join();
    CHECK(events == 7, "ExchangeLock: connect, tx, кадр, tx, тайм-аут, close, незавершений кадр");
    CHECK(answered == events, "ExchangeLock: на кожній події сесія відповідає іншому потоку");
}

// === Смоук реального TransportTCP через DeviceSession (localhost-echo) ======

// TcpEchoServer — in-process ехо на TestTcpServer (НЕ серверний режим TransportTCP, який
// видалено): кожен кадр із 0x00-термінатором повертається назад. echoEnabled=false —
// «мовчазний» сервер (читає, але не відповідає) для TestTcpCloseNoHang. Порт стабільний,
// послідовні з'єднання приймаються, тож DropClient годиться і для тестів повторного Open.
class TcpEchoServer {
public:
    bool Start(bool echoEnabled = true) {
        return server_.Start(0, [echoEnabled](TestTcpConnection& connection) { Serve(connection, echoEnabled); });
    }
    int Port() const { return server_.Port(); }
    void DropClient() { server_.DropAll(); }      // remote-close; порт слухає далі
    void Stop() { server_.Stop(); }

private:
    static void Serve(TestTcpConnection& connection, bool echo) {
        std::string buffer;
        char chunk[4096];
        for (;;) {
            const int n = connection.Read(chunk, static_cast<int>(sizeof(chunk)), 1000);
            if (n < 0) return;
            if (!echo) continue;
            buffer.append(chunk, n);
            for (size_t end; (end = buffer.find('\0')) != std::string::npos; buffer.erase(0, end + 1))
                connection.Send(buffer.substr(0, end + 1));
        }
    }

    TestTcpServer server_;
};

// Ехо-roundtrip: DeviceSession над реальним TransportTCP робить RequestPrimary,
// сирий ехо-сервер вертає кадр → {Response, payload}.
static void TestTcpEchoRoundtrip() {
    TcpEchoServer server;
    CHECK(server.Start(/*echoEnabled=*/true), "TcpEcho: echo server started");

    DeviceSession session(std::make_unique<TransportTCP>("127.0.0.1", server.Port()),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "TcpEcho: session connected to echo server");

    RequestResult r = session.RequestPrimary(B("PING"));
    CHECK(r.status == RequestStatus::Response && r.frame == B("PING"),
          "TcpEcho: RequestPrimary round-trips {Response, PING}");
    session.Stop();
    server.Stop();
}

// Close без hang: сервер мовчить → reader висить у recv; Stop()/Close() мусить
// закрити сокет (shutdown+closesocket ДО join) і повернутися. Watchdog ловить дедлок.
static void TestTcpCloseNoHang() {
    TcpEchoServer server;
    CHECK(server.Start(/*echoEnabled=*/false), "TcpCloseNoHang: silent server started");

    DeviceSession session(std::make_unique<TransportTCP>("127.0.0.1", server.Port()),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "TcpCloseNoHang: session connected");

    session.Stop();   // reader у recv → Close має розблокувати й не зависнути
    CHECK(true, "TcpCloseNoHang: Stop() returned without hang");
    server.Stop();
}

// Partial-send: injectable write-seam пише лише половину за виклик — Send мусить
// дописати залишок у циклі (all-or-error). Повний payload доходить (roundtrip),
// а лічильник підтверджує, що шов реально розбив відправку.
static void TestTcpPartialSend() {
    TcpEchoServer server;
    CHECK(server.Start(/*echoEnabled=*/true), "TcpPartialSend: echo server started");

    auto transport = std::make_unique<TransportTCP>("127.0.0.1", server.Port());
    TransportTCP* tp = transport.get();

    std::atomic<int> writeCalls{ 0 };
    tp->SetSendFunctionForTest([&writeCalls](SOCKET s, const char* buf, int len) -> int {
        writeCalls.fetch_add(1);
        int chunk = (len > 1) ? (len / 2) : len;   // половина → примусовий partial
        return ::send(s, buf, chunk, 0);
    });

    DeviceSession session(std::move(transport),
                          std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>());
    CHECK(session.Start(), "TcpPartialSend: session connected");

    const std::string big(5000, 'Z');   // великий payload → кілька half-ітерацій
    RequestResult r = session.RequestPrimary(B(big));
    CHECK(r.status == RequestStatus::Response && r.frame == B(big),
          "TcpPartialSend: full payload round-trips despite partial writes (all-or-error дописує)");
    CHECK(writeCalls.load() > 1, "TcpPartialSend: seam split the send into multiple writes");
    session.Stop();
    server.Stop();
}

// === Фікси реального TransportCOM =========================================
// COM round-trip проти реального обладнання неможливий у CI (немає порту/com0com),
// тому логіку Send (all-or-error) і Close-cleanup перевіряємо через тестові шви:
//  • m_writeFn (SetWriteFunctionForTest) моделює partial/failed WriteFile;
//  • AttachHandleForTest дає валідний хендл-приймач (NUL) без реального COM-порту.

// All-or-error Send: partial-write шов дописує залишок у циклі; помилка/0-байт → -1.
static void TestComSendAllOrError() {
    // NUL-приймач: валідний writable-хендл, що відкидає записи (шов handle ігнорує).
    HANDLE nul = CreateFileW(L"\\\\.\\NUL", GENERIC_WRITE, 0, NULL,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(nul != INVALID_HANDLE_VALUE, "ComSendAllOrError: NUL sink opened");

    TransportCOM com("COM-TEST");
    com.AttachHandleForTest(nul);   // хендл закриє Close()/деструктор

    // Шов #1 — примусовий partial: пише половину залишку за виклик.
    std::atomic<int> writeCalls{ 0 };
    com.SetWriteFunctionForTest(
        [&writeCalls](HANDLE, const void*, DWORD n, DWORD* written) -> BOOL {
            writeCalls.fetch_add(1);
            DWORD chunk = (n > 1) ? (n / 2) : n;   // половина → примусовий partial
            *written = chunk;
            return TRUE;
        });

    std::vector<uint8_t> big(5000, 'Z');
    int r = com.Send(big);
    CHECK(r == static_cast<int>(big.size()),
          "ComSendAllOrError: all-or-error дописує повний payload попри partial");
    CHECK(writeCalls.load() > 1, "ComSendAllOrError: шов розбив запис на кілька викликів");

    // Шов #2 — WriteFile повертає FALSE → Send == -1 (не «успіх»).
    com.SetWriteFunctionForTest([](HANDLE, const void*, DWORD, DWORD*) -> BOOL {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    });
    CHECK(com.Send(big) == -1, "ComSendAllOrError: помилка WriteFile → -1");

    // Шов #3 — 0 записаних байт при непустому залишку (обрив) → -1.
    com.SetWriteFunctionForTest([](HANDLE, const void*, DWORD, DWORD* written) -> BOOL {
        *written = 0;
        return TRUE;
    });
    CHECK(com.Send(big) == -1, "ComSendAllOrError: запис 0 байт → -1");
    // com деструктор → Close() → CloseHandle(nul)
}

// Close-cleanup: Open з невдалим ConfigurePort (NUL — не comm-девайс) не має
// лишати відкритий хендл. Перевіряємо: Open==false, !IsOpen, хендл скинуто в INVALID.
static void TestComCloseCleansHandle() {
    // portName="NUL" → Open будує \\.\NUL: CreateFileW успішний, але GetCommState
    // на NUL провалиться → ConfigurePort=false → Open викликає Close і повертає false.
    TransportCOM com("NUL");
    bool opened = com.Open();
    CHECK(!opened, "ComCloseCleansHandle: Open провалюється на не-comm девайсі");
    CHECK(!com.IsOpen(), "ComCloseCleansHandle: не open після невдалого ConfigurePort");
    CHECK(com.GetHandleForTest() == INVALID_HANDLE_VALUE,
          "ComCloseCleansHandle: хендл звільнено (без витоку) після невдалого Open");
    // Ідемпотентність Close (device-core.md §3.1 п.1): повторний Close на вже прибраному — no-op.
    CHECK(com.Close(), "ComCloseCleansHandle: повторний Close ідемпотентний");
}

// Регрес: невдалий Open (CreateFileW успіх, але ConfigurePort провалюється
// на не-comm девайсі "NUL") НЕ повинен дати фантомний state(false) без попереднього
// state(true). До фіксу перший Close у Open-fail-шляху емітив фантомний state(false)
// (m_stateDownEmitted стартував false); тепер гейтить m_upDelivered (ставиться РІВНО
// перед state(true), який тут не доставляється). Дзеркалить TestTcpStateUpGate.
static void TestComStateUpGate() {
    std::atomic<int> ups{ 0 }, downs{ 0 };
    {
        TransportCOM com("NUL");   // Open: CreateFileW ок, GetCommState на NUL провалиться
        com.SetConnectionStateCallback([&](bool up) { (up ? ups : downs).fetch_add(1); });
        CHECK(!com.Open(), "ComStateUpGate: Open на не-comm девайсі провалився");
        CHECK(ups.load() == 0, "ComStateUpGate: жодного state(true) на невдалому Open");
        CHECK(downs.load() == 0,
              "ComStateUpGate: немає фантомного state(false) без попереднього state(true)");
        com.Close();   // явний Close після невдалого Open — теж без фантомного down
        CHECK(downs.load() == 0, "ComStateUpGate: явний Close не дав фантомного state(false)");
    }   // деструктор → Close() ще раз
    CHECK(downs.load() == 0, "ComStateUpGate: state(false) не зʼявився і після деструкції");
}

// Реальний COM round-trip проти com0com — ручний крок (у CI пропущено, НЕ FAIL).
// Ручна перевірка: створити віртуальну пару com0com (напр. COM5<->COM6), запустити
// ехо-заглушку на одному кінці, і DeviceSession над TransportCOM("COM5") має
// пройти RequestPrimary. Автоматизувати в CI без обладнання/драйвера неможливо.
static void TestComRoundtripSkip() {
    std::printf("[SKIP] ComRoundtrip: потрібна пара com0com + ехо-заглушка (ручний смоук)\n");
}

// === Регресії TransportTCP ================

// Колбек помилки Send викликається ПОЗА m_sendMutex. Реентрантний Close із
// error-колбека НЕ повинен self-deadlock (до фіксу колбек ішов з-під m_sendMutex,
// а Close бере той самий мьютекс). Транспорт не відкрито → Send бʼє closed-гілку.
// Watchdog RunGuarded ловить дедлок як FAIL.
static void TestTcpErrorCallbackOutsideLock() {
    TransportTCP transport("127.0.0.1", 1);   // НЕ відкриваємо
    std::atomic<int> errs{ 0 };
    transport.SetErrorCallback([&](const std::string&, int) {
        errs.fetch_add(1);
        transport.Close();   // реентрантний Close із колбека — не має заблокуватись
    });

    int r = transport.Send(B("X"));   // closed-гілка → error-колбек (вже поза локом)
    CHECK(r == -1, "TcpErrorCbLock: Send на закритому з'єднанні → -1");
    CHECK(errs.load() == 1, "TcpErrorCbLock: error-колбек викликано рівно раз");
    CHECK(true, "TcpErrorCbLock: реентрантний Close із колбека не призвів до дедлоку");
}

// Re-Open БЕЗ Close після remote-close має знову підняти reader. До фіксу
// reader при remote-close не скидав m_readThreadRunning → StartReadThread бачив
// running==true й не стартував приймач → приймання після reopen тихо не працювало.
static void TestTcpReopenReaderReset() {
    TcpEchoServer server;
    CHECK(server.Start(), "TcpReopen: сервер піднявся");

    TransportTCP transport("127.0.0.1", server.Port());
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::vector<uint8_t>> got;
    int downs = 0;
    transport.SetDataReceivedCallback([&](const std::vector<uint8_t>& b) {
        std::lock_guard<std::mutex> lk(m); got.push_back(b); cv.notify_all();
    });
    transport.SetConnectionStateCallback([&](bool up) {
        std::lock_guard<std::mutex> lk(m); if (!up) ++downs; cv.notify_all();
    });

    NullTerminatedFramer fr;
    CHECK(transport.Open(), "TcpReopen: перший Open підключився");

    transport.Send(fr.Wrap(B("A")));
    {
        std::unique_lock<std::mutex> lk(m);
        CHECK(cv.wait_for(lk, std::chrono::seconds(3), [&] { return !got.empty(); }),
              "TcpReopen: перший roundtrip прийнято");
    }

    // remote-close: сервер закриває клієнта → наш reader виходить (state down).
    server.DropClient();
    {
        std::unique_lock<std::mutex> lk(m);
        CHECK(cv.wait_for(lk, std::chrono::seconds(3), [&] { return downs >= 1; }),
              "TcpReopen: reader побачив remote-close (state down)");
    }

    // re-Open БЕЗ Close: до фіксу приймання тут не піднялося б.
    { std::lock_guard<std::mutex> lk(m); got.clear(); }
    CHECK(transport.Open(), "TcpReopen: re-Open без Close успішний");

    transport.Send(fr.Wrap(B("B")));
    {
        std::unique_lock<std::mutex> lk(m);
        CHECK(cv.wait_for(lk, std::chrono::seconds(3), [&] { return !got.empty(); }),
              "TcpReopen: приймання працює після re-Open (reader перезапущено)");
    }

    transport.Close();
    server.Stop();
}

// Чистий локальний Close НЕ породжує фантомний error-колбек. Reader висить у
// recv; Close закриває сокет і скидає m_isOpen (m_readThreadRunning — пізніше). Гейт
// у reader'і (додано !m_isOpen) глушить recv-помилку на щойно закритому сокеті.
static void TestTcpCleanCloseNoPhantomError() {
    TcpEchoServer server;
    CHECK(server.Start(/*echoEnabled=*/true), "TcpCleanClose: ехо-сервер піднявся");

    TransportTCP transport("127.0.0.1", server.Port());
    std::mutex m;
    std::condition_variable cv;
    std::atomic<int> errors{ 0 };
    std::vector<std::vector<uint8_t>> got;
    transport.SetErrorCallback([&](const std::string&, int) { errors.fetch_add(1); });
    transport.SetDataReceivedCallback([&](const std::vector<uint8_t>& b) {
        std::lock_guard<std::mutex> lk(m); got.push_back(b); cv.notify_all();
    });

    NullTerminatedFramer fr;
    CHECK(transport.Open(), "TcpCleanClose: Open підключився");

    // Roundtrip, щоб reader гарантовано був у recv на момент Close.
    transport.Send(fr.Wrap(B("A")));
    {
        std::unique_lock<std::mutex> lk(m);
        CHECK(cv.wait_for(lk, std::chrono::seconds(3), [&] { return !got.empty(); }),
              "TcpCleanClose: roundtrip прийнято (reader знову у recv)");
    }

    transport.Close();   // локальний Close на сокеті, де висить reader
    CHECK(errors.load() == 0,
          "TcpCleanClose: жодного фантомного error-колбека на чистому Close");
    server.Stop();
}

// Невдалий Open (порт без слухача) НЕ повинен дати state(false) без
// попереднього state(true). До фіксу наступний Close/деструктор емітив фантомний
// state(false) (m_stateDownEmitted стартував false). Тепер гейтить m_upDelivered.
static void TestTcpStateUpGate() {
    const DeadPort dead;
    const int deadPort = dead.Port();
    if (deadPort == 0) {
        std::printf("[SKIP] TcpStateUpGate: не вдалося отримати вільний порт\n");
        return;
    }

    std::atomic<int> ups{ 0 }, downs{ 0 };
    {
        TransportTCP transport("127.0.0.1", deadPort);
        transport.SetConnectionStateCallback([&](bool up) { (up ? ups : downs).fetch_add(1); });
        CHECK(!transport.Open(), "TcpStateUpGate: Open на мертвий порт провалився");
        const TransportFailure failure = transport.LastFailure();
        CHECK(failure.kind == TransportFailureKind::Refused && failure.code == WSAECONNREFUSED,
              "TcpStateUpGate: причина - відмова");
        CHECK(ups.load() == 0, "TcpStateUpGate: жодного state(true) на невдалому Open");
        transport.Close();   // явний Close після невдалого Open
        CHECK(downs.load() == 0,
              "TcpStateUpGate: немає фантомного state(false) без попереднього state(true)");
    }   // деструктор → Close() ще раз
    CHECK(downs.load() == 0, "TcpStateUpGate: state(false) не зʼявився і після деструкції");
}

// Другий бік закрив з'єднання одразу (#137): state(false) не губиться й не випереджає state(true). Обробник навмисно
// повільний: доки він віддає state(true), розрив уже стався.
static void TestTcpImmediateCloseAfterUp() {
    TestTcpServer server;
    CHECK(server.Start(0, [](TestTcpConnection&) {}), "TcpImmediateClose: слухач стартував");   // прийняв і закрив
    std::mutex m;
    std::string seen;
    TransportTCP transport("127.0.0.1", server.Port());
    transport.SetConnectionStateCallback([&](bool up) {
        if (up) std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::lock_guard<std::mutex> lock(m);
        seen += up ? "up " : "down ";
    });
    const bool opened = transport.Open();
    bool down = false;
    for (int i = 0; i < 300 && !down; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::lock_guard<std::mutex> lock(m);
        down = seen.find("down") != std::string::npos;
    }
    std::lock_guard<std::mutex> lock(m);
    CHECK(opened && seen == "up down ", ("TcpImmediateClose: порядок станів - " + seen).c_str());
}

// Тиха втрата лінії: recv повертає WSAETIMEDOUT, і це розрив, а не привід читати далі. Код викликаємо тайм-аутом
// прийому: справжнього зникнення лінії на loopback не буває.
static void TestTcpRecvTimeoutIsDown() {
    TestTcpServer server;
    std::atomic<bool> release{ false };
    CHECK(server.Start(0, [&](TestTcpConnection& c) {
        c.Send("x");
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }), "TcpRecvTimeout: слухач стартував");
    std::atomic<int> downs{ 0 };
    TransportTCP transport("127.0.0.1", server.Port());
    transport.SetConnectionStateCallback([&](bool up) {
        if (!up) { ++downs; return; }
        const DWORD ms = 50;   // до першого recv: reader чекає кінця цього обробника
        setsockopt(transport.GetSocketForTest(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
    });
    const bool opened = transport.Open();
    for (int i = 0; i < 200 && !downs; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(opened && downs == 1 && !transport.IsOpen(), "TcpRecvTimeout: WSAETIMEDOUT - з'єднання закрито, state(false) один");
    release = true;
}

// Stop не чекає спроби з'єднання, що вже триває: термінал вимкнено, а Отключить тримав би потік 1С (#138).
// Порт без слухача: Windows повторює SYN, і Open триває близько 2 с.
static void TestTcpStopCancelsConnect() {
    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
    };
    SessionConfig config;
    config.reconnectDelayMs = 1;
    const DeadPort dead;   // раніше за session: супервізор повторює спроби на цей порт
    DeviceSession session(std::make_unique<TransportTCP>("127.0.0.1", dead.Port()), std::make_unique<NullTerminatedFramer>(),
                          std::make_unique<EchoClassifier>(), config);
    auto t = Clock::now();
    CHECK(!session.Start(), "TcpStopCancelsConnect: слухача немає");
    const auto open = since(t);
    if (open < 1000) {
        std::printf("[SKIP] TcpStopCancelsConnect: спроба з'єднання тривала лише %lld мс\n", static_cast<long long>(open));
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));   // супервізор уже в новій спробі
    t = Clock::now();
    session.Stop();
    const auto stop = since(t);
    std::printf("  спроба %lld мс, Stop %lld мс\n", static_cast<long long>(open), static_cast<long long>(stop));
    CHECK(stop < 500, "TcpStopCancelsConnect: Stop перериває спробу");
}

static sockaddr_in LoopbackAddr(int port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<u_short>(port));
    return a;
}

// connectTimeoutMs - одна межа на весь Open, а не на кожну адресу (#151). Порт без слухача: Windows повторює SYN близько
// 2 с, тож адреса мовчить довше за межу. Зміряно: 3 адреси по 600 мс кожна - близько 1800 мс, разом - близько 600 мс.
static void TestTcpOpenSharedDeadline() {
    using Clock = std::chrono::steady_clock;
    const DeadPort dead;
    CHECK(dead.Port() != 0, "TcpOpenDeadline: порт без слухача зайнято");
    {
        TransportTCP transport("127.0.0.1", dead.Port(), 600);
        transport.SetAddressesForTest({ LoopbackAddr(dead.Port()), LoopbackAddr(dead.Port()), LoopbackAddr(dead.Port()) });
        const auto t = Clock::now();
        const bool opened = transport.Open();
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
        std::printf("  ВИМІР: Open з трьома мертвими адресами, межа 600 мс - %lld мс\n", ms);
        if (ms < 500) {
            std::printf("[SKIP] TcpOpenDeadline: порт без слухача відмовив раніше за межу\n");
            return;
        }
        CHECK(!opened && ms < 1100, "TcpOpenDeadline: три мертві адреси вклались в одну межу");
        CHECK(transport.LastFailure().kind == TransportFailureKind::Timeout, "TcpOpenDeadline: причина - сплив межі");
    }
    // Мертва адреса перша не з'їдає час решти.
    TcpEchoServer server;
    CHECK(server.Start(), "TcpOpenDeadline: ехо-сервер піднявся");
    TransportTCP transport("127.0.0.1", server.Port(), 1000);
    transport.SetAddressesForTest({ LoopbackAddr(dead.Port()), LoopbackAddr(server.Port()) });
    const auto t = Clock::now();
    const bool opened = transport.Open();
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
    // Зміряно: з діленням залишку - близько 500 мс, без ділення мертва забирає всі 1000 мс.
    std::printf("  ВИМІР: мертва й жива адреса, межа 1000 мс - %lld мс\n", ms);
    CHECK(opened && ms < 800, "TcpOpenDeadline: мертва перша адреса забрала лише свою частку");
    transport.Close();
    server.Stop();
}

// Open без Close після розриву закриває старий сокет (#151). Розрив робимо тайм-аутом прийому: тоді другий бік своє
// з'єднання не закривав і може побачити, чи закрили його ми.
static void TestTcpReopenClosesOldSocket() {
    std::atomic<int> accepted{ 0 };
    std::atomic<bool> firstAlive{ false }, firstClosed{ false };
    TestTcpServer server;
    CHECK(server.Start(0, [&](TestTcpConnection& c) {
        const bool first = accepted++ == 0;
        char buf[16];
        for (;;) {
            const int n = c.Read(buf, static_cast<int>(sizeof(buf)), 20);
            if (n < 0) break;
            if (first && n == 0) firstAlive = true;
        }
        if (first) firstClosed = true;
    }), "TcpReopenSocket: слухач стартував");

    std::atomic<int> ups{ 0 }, downs{ 0 };
    TransportTCP transport("127.0.0.1", server.Port());
    transport.SetConnectionStateCallback([&](bool up) {
        if (!up) { ++downs; return; }
        if (ups++ != 0) return;
        const DWORD ms = 200;
        setsockopt(transport.GetSocketForTest(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
    });
    CHECK(transport.Open(), "TcpReopenSocket: перший Open");
    for (int i = 0; i < 200 && !(downs && firstAlive); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(downs == 1 && !transport.IsOpen() && firstAlive && !firstClosed,
          "TcpReopenSocket: розрив на нашому боці, старий сокет ще відкритий");

    CHECK(transport.Open(), "TcpReopenSocket: другий Open без Close");
    for (int i = 0; i < 100 && !firstClosed; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(firstClosed, "TcpReopenSocket: другий бік побачив закриття старого сокета");
    transport.Close();
    server.Stop();
}

// Keepalive увімкнено завжди: без нього тихий обрив у простої не виявляється ніколи
// (recv висить, FIN/RST не буде). Перевіряємо сам факт увімкнення - виявлення мертвої
// лінії за ~20 с перевіряється лише на залізі (ecrprivatjson.md §9.2).
static void TestTcpKeepAliveEnabled() {
    TcpEchoServer server;
    CHECK(server.Start(/*echoEnabled=*/true), "TcpKeepAlive: echo server started");

    TransportTCP transport("127.0.0.1", server.Port());
    CHECK(transport.Open(), "TcpKeepAlive: Open");

    int val = 0;
    int len = sizeof(val);
    const int rc = getsockopt(transport.GetSocketForTest(), SOL_SOCKET, SO_KEEPALIVE,
                              reinterpret_cast<char*>(&val), &len);
    CHECK(rc == 0 && val != 0, "TcpKeepAlive: SO_KEEPALIVE увімкнено після Open");

    transport.Close();
    server.Stop();
}

int main(){ std::printf("=== wire_selftest ===\n"); TestNullTerminatedFramer();
    TestClassifierDoubles();
    TestLoopbackTransport();
    RunGuarded("TestSessionPrimaryHappy", TestSessionPrimaryHappy);
    RunGuarded("TestResponseBeforeWait", TestResponseBeforeWait);
    RunGuarded("TestStopDuringPending", TestStopDuringPending);
    RunGuarded("TestServiceParallelToPrimary", TestServiceParallelToPrimary);
    RunGuarded("TestRejectPrimaryBusy", TestRejectPrimaryBusy);
    RunGuarded("TestRejectService", TestRejectService);
    RunGuarded("TestRejectBoth", TestRejectBoth);
    RunGuarded("TestUnsolicitedToHandler", TestUnsolicitedToHandler);
    RunGuarded("TestSecondPrimaryConcurrent", TestSecondPrimaryConcurrent);
    RunGuarded("TestSecondServiceConcurrent", TestSecondServiceConcurrent);
    RunGuarded("TestLeadingDelimiterOnWire", TestLeadingDelimiterOnWire);
    RunGuarded("TestPrimaryTimeout", TestPrimaryTimeout);
    RunGuarded("TestDesyncBlocksPrimaryNotService", TestDesyncBlocksPrimaryNotService);
    RunGuarded("TestStaleFrameAfterReconnect", TestStaleFrameAfterReconnect);
    RunGuarded("TestServiceTimeoutQuarantine", TestServiceTimeoutQuarantine);
    RunGuarded("TestServiceQuarantineExpiresWithoutDuplicate", TestServiceQuarantineExpiresWithoutDuplicate);
    RunGuarded("TestLateServiceReject[вікно]", [] { TestLateServiceRejectDoesNotFinishPrimary(true); });
    RunGuarded("TestLateServiceReject[після вікна]", [] { TestLateServiceRejectDoesNotFinishPrimary(false); });
    RunGuarded("TestOneLostPollDoesNotMuteNext", TestOneLostPollDoesNotMuteNext);
    RunGuarded("TestSecondLateRejectDoesNotFinishPrimary", TestSecondLateRejectDoesNotFinishPrimary);
    RunGuarded("TestDisconnectDuringPending", TestDisconnectDuringPending);
    RunGuarded("TestInitialOpenFailure", TestInitialOpenFailure);
    RunGuarded("TestReconnectMaxTries", TestReconnectMaxTries);
    RunGuarded("TestReentrantRequestFromUnsolicited", TestReentrantRequestFromUnsolicited);
    RunGuarded("TestStopFromUnsolicited", TestStopFromUnsolicited);
    RunGuarded("TestStopFromUnsolicitedMidChunk", TestStopFromUnsolicitedMidChunk);
    RunGuarded("TestSendFailedVsDisconnected", TestSendFailedVsDisconnected);
    RunGuarded("TestCallbackQuiescenceAfterClose", TestCallbackQuiescenceAfterClose);
    RunGuarded("TestExchangeEvents", TestExchangeEvents);
    RunGuarded("TestExchangeHandlerThrows", TestExchangeHandlerThrows);
    RunGuarded("TestExchangeHandlerOutsideLock", TestExchangeHandlerOutsideLock);
    RunGuarded("TestTcpEchoRoundtrip", TestTcpEchoRoundtrip);
    RunGuarded("TestTcpCloseNoHang", TestTcpCloseNoHang);
    RunGuarded("TestTcpPartialSend", TestTcpPartialSend);
    RunGuarded("TestTcpErrorCallbackOutsideLock", TestTcpErrorCallbackOutsideLock);
    RunGuarded("TestTcpReopenReaderReset", TestTcpReopenReaderReset);
    RunGuarded("TestTcpCleanCloseNoPhantomError", TestTcpCleanCloseNoPhantomError);
    RunGuarded("TestTcpStateUpGate", TestTcpStateUpGate);
    RunGuarded("TestTcpImmediateCloseAfterUp", TestTcpImmediateCloseAfterUp);
    RunGuarded("TestTcpRecvTimeoutIsDown", TestTcpRecvTimeoutIsDown);
    RunGuarded("TestTcpKeepAliveEnabled", TestTcpKeepAliveEnabled);
    RunGuarded("TestTcpStopCancelsConnect", TestTcpStopCancelsConnect);
    RunGuarded("TestTcpOpenSharedDeadline", TestTcpOpenSharedDeadline);
    RunGuarded("TestTcpReopenClosesOldSocket", TestTcpReopenClosesOldSocket);
    RunGuarded("TestComSendAllOrError", TestComSendAllOrError);
    RunGuarded("TestComCloseCleansHandle", TestComCloseCleansHandle);
    RunGuarded("TestComStateUpGate", TestComStateUpGate);
    TestComRoundtripSkip();
    std::printf("=== %s (failed:%d) ===\n", g_failed?"FAIL":"OK", g_failed); return g_failed?1:0; }
