// acquiring_operation_selftest - правила життєвого циклу фінансової операції (п. 1-9 §5.3.10 спеки SSI)
// на двох підставних портах, без мережі й термінала. pch тут НЕ підключаємо.
//   Порт А з'ясовує долю в TryResolve.
//   Порт Б відповідає «ще невідомо» й завершує через Complete з потоку, який запускає OnPending.
#include "../src/drivers/AcquiringOperation.h"
#include "../src/drivers/ecr_privatjson/EcrPrivatJsonDriver.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Json = nlohmann::json;
using namespace std::chrono_literals;

static std::atomic<int> g_failed{ 0 };
static std::string g_port;   // який порт під перевіркою - у назві кожного CHECK
#define CHECK(c,n) do{ const std::string nm_ = g_port + std::string(n); \
    if(c){std::printf("[PASS] %s\n",nm_.c_str());} else {std::printf("[FAIL] %s\n",nm_.c_str());++g_failed;} }while(0)

/// Усі поля конверта одним рядком.
static std::string Dump(const ResultEnvelope& env) {
    return Json{ { "ok", env.ok }, { "code", env.code }, { "description", env.description },
                 { "payload", env.payload }, { "deviceCode", env.deviceCode } }.dump();
}

static bool WaitFor(const std::function<bool()>& ready, std::chrono::milliseconds limit = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!ready()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

struct FakePort : IAcquiringPort {
    explicit FakePort(bool background) : background(background) {}
    ~FakePort() override { DropWorker(); }

    const bool background;            // порт Б
    std::string target = "tcp://target-a:1";
    std::function<AcquiringOutcome(AcquiringIntent&, AcquiringContext&)> perform;
    std::optional<AcquiringResolution> answer;   // чим закінчиться з'ясування
    bool resolveHangs = false;                   // з'ясування триває, доки не зупинять або до ліміту

    std::atomic<int>  performs{ 0 };
    std::atomic<int>  resolves{ 0 };
    std::atomic<bool> resolveStopped{ false };
    AcquiringIntent   lastIntent;
    std::uint64_t     queryGeneration = 0;
    bool              querySameTarget = false;

    // Порт Б: фонова робота починається в OnPending і чекає, доки тест дозволить її завершити (Settle).
    std::thread               worker;
    std::atomic<bool>         finish{ false }, drop{ false };
    AcquiringOperation*       finishOp = nullptr;
    AcquiringResolution       finishWith;
    bool                      accepted = false;
    std::atomic<int>          pendings{ 0 };
    AcquiringOperation*       completeAtOnce = nullptr;   // завершити ще до повернення з OnPending
    bool                      busyInPending = false;

    // Додаткові методи порту; не задано - як у порту, що їх не перекриває.
    std::function<std::string(const std::string& reason, const AcquiringResolution*)> unknownText;
    std::function<AcquiringJudgement(const AcquiringEvidence&)> judge;
    Json performData, gateData;                  // portData, з якими прийшли Perform і GateText

    void OnPending(std::uint64_t generation, const AcquiringIntent&) override {
        ++pendings;
        if (!background) return;
        DropWorker();
        finish = drop = false;
        if (completeAtOnce) {
            busyInPending = completeAtOnce->Busy();
            finishOp = completeAtOnce;
            finishWith = *answer;
            finish = true;
        }
        worker = std::thread([this, generation] {
            WaitFor([&] { return finish || drop; }, 30000ms);
            accepted = finish && finishOp->Complete(generation, finishWith);
        });
        if (completeAtOnce) worker.join();
    }
    // Фонове з'ясування дійшло кінця. false - факти відкинуто або роботу ніхто не запускав.
    bool Settle(AcquiringOperation& op, const AcquiringResolution& r) {
        if (!worker.joinable()) return false;
        finishOp = &op;
        finishWith = r;
        finish = true;
        worker.join();
        return accepted;
    }
    void DropWorker() {
        drop = true;
        if (worker.joinable()) worker.join();
    }

    std::string TargetKey() override { return target; }

    std::string UnknownOutcomeText(const AcquiringIntent&, const std::string& reason, const AcquiringResolution* r) override {
        return unknownText ? unknownText(reason, r) : std::string{};
    }

    AcquiringJudgement Judge(const AcquiringEvidence& evidence) override {
        return judge ? judge(evidence) : AcquiringCommonJudgement(evidence);
    }

    AcquiringOutcome Perform(AcquiringIntent& intent, AcquiringContext& ctx) override {
        ++performs;
        performData = intent.portData;
        intent.fields["operationNumber"] = "N-1";
        AcquiringOutcome out = perform(intent, ctx);
        lastIntent = intent;
        return out;
    }

    std::optional<AcquiringResolution> TryResolve(const AcquiringQuery& q, const AcquiringContext& ctx) override {
        queryGeneration = q.generation;
        querySameTarget = q.sameTarget;
        ++resolves;
        if (resolveHangs) {
            resolveStopped = WaitFor([&] { return ctx.StopRequested(); }, q.limit);
            return std::nullopt;
        }
        return background ? std::nullopt : answer;
    }

    AcquiringLinkInfo Describe(const AcquiringIntent&, const AcquiringResolution* r) override {
        return { true, "ready", r && r->facts.is_object() ? "match" : "unknown" };
    }

    std::string GateText(const AcquiringIntent& intent, const AcquiringResolution* r) override {
        gateData = intent.portData;
        return "гейт:" + intent.method + ":" + (r ? r->factsCode : std::string("?"));
    }
};

static AcquiringIntent Payment(const std::string& amount = "1.00") {
    AcquiringIntent i;
    i.method = "Purchase";
    i.amount = amount;
    return i;
}

static AcquiringResolution Approved(const std::string& code = "OK") {
    AcquiringResolution r;
    r.facts = Json{ { "amount", "1.00" } };
    r.factsCode = code;
    r.terminalIdle = true;
    return r;
}

static AcquiringOutcome Success(const std::string& mark = "sync") {
    return AcquiringOutcome::Known(ResultEnvelope::Ok(Json{ { "mark", mark } }));
}

static AcquiringOutcome Lost(AcquiringContext& ctx, const std::string& reason = "TIMEOUT") {
    ctx.OnWire();
    return AcquiringOutcome::Unknown(reason);
}

static Json OutcomeOf(const ResultEnvelope& env) {
    return env.payload.is_object() && env.payload.contains("outcome") ? env.payload["outcome"] : Json::object();
}
static std::string StateOf(const ResultEnvelope& env) { return OutcomeOf(env).value("state", std::string("?")); }
static int GenerationOf(const ResultEnvelope& env) { return OutcomeOf(env).value("generation", -1); }
static bool IsUnknown(const ResultEnvelope& env, const std::string& state) {
    return !env.ok && env.code == "UNKNOWN_OUTCOME" && StateOf(env) == state;
}

// Complete з довільним поколінням з іншого потоку.
static bool CompleteFromThread(AcquiringOperation& op, std::uint64_t generation, const AcquiringResolution& r) {
    bool accepted = false;
    std::thread([&] { accepted = op.Complete(generation, r); }).join();
    return accepted;
}

// Питання каси про операцію; порожня відповідь - знімок не її.
static AcquiringReply Inquired(AcquiringOperation& op, std::uint64_t generation) {
    return op.InquireOf(generation).value_or(AcquiringReply{});
}

// Довести знімок до «з'ясовано» й віддати касі: так гейт відкривається штатно.
static ResultEnvelope ResolveAndDeliver(AcquiringOperation& op, FakePort& port, std::uint64_t generation = 1) {
    ResultEnvelope env = Inquired(op, generation);
    if (port.background) {
        port.Settle(op, *port.answer);
        env = Inquired(op, generation);
    }
    return env;
}

// Фонове з'ясування покоління generation принесло факти, каса про них не знає.
static bool SettleUnseen(AcquiringOperation& op, FakePort& port, std::uint64_t generation, const AcquiringResolution& r) {
    return port.background ? port.Settle(op, r) : CompleteFromThread(op, generation, r);
}

// Оплата в другому потоці. Майбутнє оголошувати після класу операції й Hold: його деструктор чекає команду.
static std::future<AcquiringReply> RunAside(AcquiringOperation& op, AcquiringIntent intent = Payment()) {
    return std::async(std::launch::async, [&op, intent = std::move(intent)] { return op.Run(intent); });
}

// Команда стоїть на порту, доки тест її не відпустить. Зупинку бачить, але живу операцію не рве.
struct Hold {
    std::atomic<bool> entered{ false }, release{ false }, stopSeen{ false };

    void Stand(const AcquiringContext& ctx) {
        entered = true;
        WaitFor([&] {
            if (ctx.StopRequested()) stopSeen = true;
            return release.load();
        }, 10000ms);
    }
};

// ---------------------------------------------------------------------------------------------

static void TestOneSlot(bool background) {   // п. 1
    {
        FakePort port(background);
        Hold hold;
        AcquiringOperation op(port);
        port.answer = Approved();
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        op.Run(Payment());
        const Json before = OutcomeOf(ResolveAndDeliver(op, port));

        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) {
            ctx.OnWire();
            hold.Stand(ctx);
            return Success("aside");
        };
        const int sent = port.performs;
        std::future<AcquiringReply> running = RunAside(op);
        CHECK(WaitFor([&] { return hold.entered.load(); }) && op.Busy(), "п. 1: операція йде, слот зайнято");

        bool plainRan = false;
        const ResultEnvelope run = op.Run(Payment());
        const ResultEnvelope plain = op.RunPlain([&](const AcquiringContext&) { plainRan = true; return ResultEnvelope::Ok(); });
        CHECK(run.code == "CONCURRENT" && plain.code == "CONCURRENT" && !plainRan && port.performs == sent + 1,
              "п. 1: Run і RunPlain під час активної - відмова, на порту одна команда");
        CHECK(OutcomeOf(Inquired(op, 1)) == before, "п. 1: знімок не змінився");
        hold.release = true;
        const ResultEnvelope done = running.get();
        CHECK(done.ok && done.payload.value("mark", "") == "aside" && !op.Busy(),
              "п. 1: результат активної цілий, слот вільний");
    }
    {
        // Питання при зайнятому слоті: знімок без звернення до порту.
        FakePort port(background);
        AcquiringOperation op(port);
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        op.Run(Payment());
        std::atomic<bool> entered{ false }, release{ false };
        std::thread plain([&] {
            op.RunPlain([&](const AcquiringContext&) { entered = true; WaitFor([&] { return release.load(); }); return ResultEnvelope::Ok(); });
        });
        const bool held = WaitFor([&] { return entered.load(); });
        const ResultEnvelope env = Inquired(op, 1);
        CHECK(held && IsUnknown(env, "pending") && port.resolves == 0,
              "п. 1: InquireOf при зайнятому слоті віддає знімок без з'ясування");
        release = true;
        plain.join();
    }
    {
        // Два входи одночасно.
        FakePort port(background);
        AcquiringOperation op(port);
        std::atomic<bool> release{ false };
        std::atomic<int> rejected{ 0 }, ready{ 0 };
        port.perform = [&](AcquiringIntent&, AcquiringContext&) {
            WaitFor([&] { return release.load(); });
            return Success();
        };
        int bad = 0;
        for (int round = 0; round < 100; ++round) {
            const int sent = port.performs;
            release = false; rejected = 0; ready = 0;
            const auto barrier = [&] { ++ready; while (ready < 2) std::this_thread::yield(); };
            const auto enter = [&] { barrier(); if (op.Run(Payment()).code == "CONCURRENT") ++rejected; };
            std::thread first(enter), second(enter);
            WaitFor([&] { return rejected == 1 || port.performs == sent + 2; });
            release = true;
            first.join();
            second.join();
            if (rejected != 1 || port.performs != sent + 1) ++bad;
        }
        CHECK(bad == 0, "п. 1: Run+Run одночасно - на порту рівно одна команда");
    }
}

static void TestRequestIdIsOneShot(bool background) {   // п. 2
    FakePort port(background);
    Hold hold;
    AcquiringOperation op(port);
    port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) { hold.Stand(ctx); return Success(); };
    op.SetRequestId("own", false);
    std::future<AcquiringReply> running = RunAside(op);
    CHECK(WaitFor([&] { return hold.entered.load(); }), "п. 2: операція йде");

    op.SetRequestId("burnt-by-run", false);
    const ResultEnvelope run = op.Run(Payment());
    hold.release = true;
    running.get();
    CHECK(run.code == "CONCURRENT" && port.lastIntent.requestId == "own", "п. 2: операція несе свій ідентифікатор");
    op.Run(Payment());
    CHECK(port.performs == 2 && port.lastIntent.requestId.empty(), "п. 2: наступна не бачить ідентифікатора відбитої Run");
}

static void TestGate(bool background) {   // п. 3
    {
        FakePort port(background);
        AcquiringOperation op(port);
        port.answer = Approved();
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        const auto command = [&] { return op.Run(Payment("2.00")); };
        CHECK(IsUnknown(op.Run(Payment()), "pending"), "п. 3: доля невідома");
        port.perform = [](AcquiringIntent&, AcquiringContext&) { return Success(); };

        if (background) {
            const ResultEnvelope waiting = command();
            CHECK(IsUnknown(waiting, "pending") && waiting.description == "гейт:Purchase:?" && port.performs == 1,
                  "п. 3: ще невідомо - 17, команди на порту немає");
            port.Settle(op, *port.answer);
        }
        const ResultEnvelope gate = command();
        CHECK(IsUnknown(gate, "resolved") && OutcomeOf(gate)["facts"] == port.answer->facts
              && OutcomeOf(gate)["intent"]["amount"] == "1.00" && port.performs == 1,
              "п. 3: з'ясовано - 17 з фактами попередньої, команди на порту немає");
        CHECK(gate.description == "гейт:Purchase:OK", "п. 3: текст гейта - на схваленій оплаті");
        CHECK(command().ok && port.performs == 2, "п. 3: наступна команда проходить");
    }

    // Звичайна команда з гейтом (звірка): порт Б на першому виклику ще не знає долі.
    FakePort port(background);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    int ran = 0;
    const auto report = [&] {
        return op.RunPlain([&](const AcquiringContext&) { ++ran; return ResultEnvelope::Ok(); },
                           [](const AcquiringIntent&, const AcquiringResolution* r) {
                               return "звірка:" + (r ? r->factsCode : std::string("?"));
                           });
    };
    const ResultEnvelope first = report();
    ResultEnvelope gate = first;
    if (background) {
        port.Settle(op, *port.answer);
        gate = report();
    }
    const bool held = ran == 0 && IsUnknown(first, background ? "pending" : "resolved") && IsUnknown(gate, "resolved")
        && gate.description == "звірка:OK" && GenerationOf(gate) == 1;
    CHECK(held && report().ok && ran == 1,
          "п. 3: звичайна команда з гейтом - 17 без виклику, після відданої розв'язки викликається");
}

static void TestGeneration(bool background) {   // п. 4
    FakePort port(background);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    CHECK(GenerationOf(op.Run(Payment())) == 1, "п. 4: «очікує» - покоління 1");
    const int gate = GenerationOf(op.Run(Payment()));
    const int inquire = GenerationOf(ResolveAndDeliver(op, port));
    CHECK(gate == 1 && inquire == 1 && port.pendings == 1, "п. 4: гейт і InquireOf покоління не змінюють, OnPending - рівно раз");

    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) {
        ctx.OnWire();
        return AcquiringOutcome::Unknown("", Approved("UNKNOWN_OUTCOME"), "свій текст");
    };
    // На порті А знімок віддав ще гейт, на порті Б - InquireOf; далі гейт відкрито на обох.
    const ResultEnvelope at_once = op.Run(Payment());
    CHECK(IsUnknown(at_once, "resolved") && GenerationOf(at_once) == 2 && at_once.description == "свій текст"
          && port.pendings == 1, "п. 4: одразу «з'ясовано» - покоління 2, OnPending не кличеться");
}

static void TestExceptions(bool background) {   // п. 5
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext&) -> AcquiringOutcome { throw std::runtime_error("до"); };
    const ResultEnvelope before = op.Run(Payment());
    CHECK(before.code == "EXCEPTION" && op.PeekOutcome()["state"] == "none", "п. 5: виняток до OnWire - відмова, знімка немає");
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) -> AcquiringOutcome {
        ctx.OnWire();
        throw std::runtime_error("після");
    };
    const ResultEnvelope after = op.Run(Payment());
    CHECK(IsUnknown(after, "pending") && OutcomeOf(after)["reason"] == "STOPPED" && GenerationOf(after) == 1
          && OutcomeOf(after)["intent"]["operationNumber"] == "N-1",
          "п. 5: виняток після OnWire - 17, «очікує», STOPPED");
}

static void TestKnownResultKeepsSnapshot(bool background) {   // п. 6
    FakePort port(background);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    const Json before = OutcomeOf(ResolveAndDeliver(op, port));
    CHECK(before.value("state", "") == "resolved", "п. 6: знімок є");
    for (const char* code : { "OK", "PARTIAL_APPROVED", "BANK_DECLINED" }) {
        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) {
            ctx.OnWire();
            ResultEnvelope env = ResultEnvelope::Ok();
            env.code = code;
            env.ok = std::string(code) != "BANK_DECLINED";
            // Успіх несе факти: вони доказ для вердикту, а не знімок, і гейта не тримають.
            return AcquiringOutcome::Known(env, env.ok ? std::make_optional(Approved()) : std::nullopt);
        };
        const ResultEnvelope env = op.Run(Payment("9.00"));
        CHECK(env.code == code && OutcomeOf(Inquired(op, 1)) == before,
              std::string("п. 6: відомий результат не чіпає знімка: ") + code);
    }
}

static void TestBackgroundCompletion(bool background) {   // п. 7
    FakePort port(background);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    ResolveAndDeliver(op, port);
    CHECK(GenerationOf(op.Run(Payment())) == 2, "п. 7: друга операція «очікує», покоління 2");

    AcquiringResolution foreign = Approved("FOREIGN");
    CHECK(!CompleteFromThread(op, 1, foreign) && !CompleteFromThread(op, 3, foreign),
          "п. 7: факти чужого покоління відкинуто");
    port.answer.reset();
    CHECK(IsUnknown(Inquired(op, 2), "pending"), "п. 7: після чужих фактів знімок «очікує»");

    CHECK(SettleUnseen(op, port, 2, Approved()), "п. 7: факти свого покоління прийнято");
    const int sent = port.performs;
    Hold hold;
    port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) { hold.Stand(ctx); return Success(); };
    const ResultEnvelope first = op.Run(Payment());
    CHECK(IsUnknown(first, "resolved") && port.performs == sent, "п. 7: перша команда після фонового Complete - 17 з фактами");

    const Json before = OutcomeOf(Inquired(op, 2));
    std::future<AcquiringReply> running = RunAside(op);
    CHECK(WaitFor([&] { return hold.entered.load(); }), "п. 7: друга команда йде на порт");
    CHECK(!CompleteFromThread(op, 2, foreign) && OutcomeOf(Inquired(op, 2)) == before,
          "п. 7: Complete під час активної команди знімка не псує");
    hold.release = true;
    CHECK(running.get().ok, "п. 7: друга команда проходить");

    if (!background) return;
    // Complete з іншого потоку ще до повернення з OnPending: слот зайнято, факти йдуть у відповідь операції.
    port.answer = Approved();
    port.completeAtOnce = &op;
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) {
        ctx.OnWire();
        return AcquiringOutcome::Unknown("TIMEOUT", std::nullopt, "ще з'ясовується");
    };
    const ResultEnvelope own = op.Run(Payment());
    CHECK(port.busyInPending && port.accepted && IsUnknown(own, "resolved") && GenerationOf(own) == 3
          && OutcomeOf(own)["facts"] == port.answer->facts && own.description != "ще з'ясовується",
          "п. 7: Complete під час OnPending - факти у відповіді самої операції");
    port.perform = [](AcquiringIntent&, AcquiringContext&) { return Success(); };
    CHECK(op.Run(Payment()).ok, "п. 7: ці факти вважаються відданими, гейт відкрито");
}

static void TestClose(bool background) {   // п. 8
    {
        // Жива операція: Close чекає її й сам не скасовує.
        FakePort port(background);
        Hold hold;
        AcquiringOperation op(port);
        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) { ctx.OnWire(); hold.Stand(ctx); return Success(); };
        ResultEnvelope env;
        std::atomic<bool> closed{ false };
        std::thread runner([&] { env = op.Run(Payment()); });
        const bool entered = WaitFor([&] { return hold.entered.load(); });
        std::thread closer([&] { op.Close(); closed = true; });
        const bool stopSeen = WaitFor([&] { return hold.stopSeen || closed; }) && hold.stopSeen;
        std::this_thread::sleep_for(50ms);
        CHECK(entered && !closed, "п. 8: Close чекає живу операцію");
        CHECK(stopSeen, "п. 8: порт бачить зупинку");
        CHECK(op.Run(Payment()).code == "CONCURRENT", "п. 8: під час живої операції нова команда - CONCURRENT, хоч Close і чекає");
        hold.release = true;
        runner.join();
        closer.join();
        CHECK(env.ok && op.PeekOutcome()["state"] == "none", "п. 8: жива операція дійшла до свого результату");
    }
    {
        // Перепідключення: Close його перериває, доля - «очікує». Далі - те саме з Close(exclusive).
        FakePort port(background);
        AcquiringOperation op(port);
        std::atomic<bool> entered{ false };
        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) {
            ctx.OnWire();
            entered = true;
            const bool stopped = WaitFor([&] { return ctx.StopRequested(); }, 3000ms);
            return AcquiringOutcome::Unknown(stopped ? "STOPPED" : "TIMEOUT");
        };
        std::future<AcquiringReply> running = RunAside(op);
        CHECK(WaitFor([&] { return entered.load(); }), "п. 8: перепідключення йде");
        op.Close();
        AcquiringReply env = running.get();
        CHECK(IsUnknown(env, "pending") && OutcomeOf(env)["reason"] == "STOPPED",
              "п. 8: Close перервав перепідключення - «очікує», STOPPED");

        // З'ясування: теж переривається, знімок лишається «очікує».
        port.resolveHangs = true;
        std::thread inquirer([&] { env = Inquired(op, 1); });
        const bool resolving = WaitFor([&] { return port.resolves == 1; });
        std::string insideCode;
        op.Close([&] {
            insideCode = op.RunPlain([](const AcquiringContext&) { return ResultEnvelope::Ok(); }).code;
            port.target = "tcp://target-b:1";
        });
        inquirer.join();
        CHECK(resolving && port.resolveStopped && IsUnknown(env, "pending") && GenerationOf(env) == 1,
              "п. 8: Open (Close з дією) перервав з'ясування, знімок «очікує»");
        CHECK(insideCode == "CONCURRENT", "п. 8: дія Open виконується під слотом");
        port.resolveHangs = false;
        port.answer = Approved();
        CHECK(IsUnknown(ResolveAndDeliver(op, port), "resolved"), "п. 8: після Open долю з'ясовано");
        bool stopLeft = true;
        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) { stopLeft = ctx.StopRequested(); return Success(); };
        CHECK(op.Run(Payment()).ok && !stopLeft, "п. 8: після Close клас приймає команди");
    }
}

static void TestTarget(bool background) {   // п. 9
    for (const bool gate : { false, true }) {
        const std::string how = gate ? " (гейт)" : " (InquireOf)";
        FakePort port(background);
        AcquiringOperation op(port);
        const auto resolve = [&] { return gate ? op.Run(Payment()) : Inquired(op, 1); };
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        op.Run(Payment());
        resolve();
        CHECK(port.resolves == 1 && port.querySameTarget && port.queryGeneration == 1, "п. 9: та сама ціль" + how);
        port.target = "tcp://target-b:1";
        ResultEnvelope env = resolve();
        CHECK(port.resolves == 2 && !port.querySameTarget, "п. 9: інша ціль - порт бачить ознаку" + how);

        AcquiringResolution changed;
        changed.factsCode = "TARGET_CHANGED";
        port.answer = changed;
        if (background) port.Settle(op, changed);
        env = resolve();
        CHECK(IsUnknown(env, "resolved") && OutcomeOf(env)["facts"].is_null()
              && OutcomeOf(env)["factsCode"] == "TARGET_CHANGED", "п. 9: розв'язку порту збережено як є" + how);
        port.perform = [](AcquiringIntent&, AcquiringContext&) { return Success(); };
        CHECK(op.Run(Payment()).ok, "п. 9: гейт знято" + how);
    }
}

// Зміна цілі в дії Close: «очікує» завершується відданим, а чого каса ще не бачила - лишається під гейтом.
static void TestAbandon(bool background) {
    enum class Before { Pending, Resolved };
    const struct { Before before; const char* name; const char* facts; } rows[] = {
        { Before::Pending, "«очікує» -> віддано, гейт відкрито", "TARGET_CHANGED" },
        { Before::Resolved, "з'ясоване, але не віддане лишається під гейтом", "OK" } };
    for (const auto& row : rows) {
        FakePort port(background);
        AcquiringOperation op(port);
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        bool ready = IsUnknown(op.Run(Payment()), "pending");
        if (row.before == Before::Resolved) ready = ready && CompleteFromThread(op, 1, Approved());

        AcquiringResolution changed;
        changed.factsCode = "TARGET_CHANGED";
        op.Close([&] { op.Abandon(changed); });
        port.perform = [](AcquiringIntent&, AcquiringContext&) { return Success(); };
        const bool late = CompleteFromThread(op, 1, Approved("LATE"));
        const AcquiringReply next = op.Run(Payment());
        const AcquiringReply first = Inquired(op, 1);
        const bool open = row.before == Before::Pending;
        CHECK(ready && !late && next.ok == open && next.marks.heldByGate == !open && port.resolves == 0
              && StateOf(first) == "resolved" && GenerationOf(first) == 1 && first.generation == 1
              && OutcomeOf(first)["factsCode"] == row.facts && first.judgement.verdict == AcquiringVerdict::Review,
              std::string("Зміна цілі: ") + row.name);
        if (!open) continue;

        // Знімок зайняла операція нової цілі: підсумок завершеної читають далі, гейта нової це не відкриває.
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        const bool replaced = GenerationOf(op.Run(Payment())) == 2 && SettleUnseen(op, port, 2, Approved("SECOND"));
        const AcquiringReply lateRead = Inquired(op, 1);
        const AcquiringReply held = op.Run(Payment());
        CHECK(replaced && OutcomeOf(lateRead)["factsCode"] == row.facts && lateRead.generation == 1
              && held.marks.heldByGate && held.generation == 2, "Зміна цілі: пізній підсумок завершеної, гейт нової тримає");
    }
}

// Факти з фонового Complete, яких каса не бачила, один раз зупиняють фінансову команду й звірку.
static void TestUnseenFacts(bool background) {
    const auto gateText = [](const AcquiringIntent&, const AcquiringResolution*) { return std::string("звірка"); };
    const auto leaveUnseen = [](FakePort& port, AcquiringOperation& op) {
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        op.SetRequestId("unseen", false);
        const bool settled = IsUnknown(op.Run(Payment("7.00")), "pending") && SettleUnseen(op, port, 1, Approved());
        port.perform = [](AcquiringIntent&, AcquiringContext&) { return Success(); };
        return settled;
    };
    const auto isUnseen = [](const ResultEnvelope& env) {
        const Json o = OutcomeOf(env);
        return IsUnknown(env, "resolved") && o["intent"]["requestId"] == "unseen"
            && o["intent"]["amount"] == "7.00" && o["intent"]["operationNumber"] == "N-1"
            && o["facts"] == Approved().facts && GenerationOf(env) == 1;
    };

    const struct { const char* name; std::function<ResultEnvelope(AcquiringOperation&, int& plain)> call; } entries[] = {
        { "Run", [](AcquiringOperation& op, int&) { return op.Run(Payment()); } },
        { "звірка", [&](AcquiringOperation& op, int& plain) {
            return op.RunPlain([&](const AcquiringContext&) { ++plain; return ResultEnvelope::Ok(); }, gateText); } } };
    for (const auto& entry : entries) {
        const std::string how = std::string(" (") + entry.name + ")";
        FakePort port(background);
        AcquiringOperation op(port);
        int plain = 0;
        const bool unseen = leaveUnseen(port, op);
        const ResultEnvelope held = entry.call(op, plain);
        CHECK(unseen && isUnseen(held) && port.performs == 1 && plain == 0,
              "Незабрані факти: 17 з ними, нової команди немає" + how);
        CHECK(entry.call(op, plain).ok && port.performs + plain == 2, "Незабрані факти: наступна команда проходить" + how);
    }
    FakePort port(background);
    AcquiringOperation op(port);
    const bool unseen = leaveUnseen(port, op);
    CHECK(unseen && isUnseen(Inquired(op, 1)) && op.Run(Payment()).ok, "Незабрані факти: InquireOf віддає їх, гейт відкрито");
}

// Форма знімка: ключі верхнього рівня й типи - як у живого драйвера ПриватБанку.
static void TestSnapshotShape(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    EcrPrivatJsonDriver reference;
    const Json want = OutcomeOf(reference.MarkPendingForTest("Purchase", "1.00", "TIMEOUT"));
    const Json none = op.PeekOutcome();
    port.perform = [](AcquiringIntent& i, AcquiringContext& ctx) { i.fields["method"] = "чуже"; return Lost(ctx); };
    op.SetRequestId("id-1", false);
    const Json pending = OutcomeOf(op.Run(Payment()));
    for (const Json* got : { &none, &pending }) {
        bool same = want.size() == 10 && got->size() == want.size();
        for (const auto& [key, value] : want.items())
            same = same && got->contains(key) && (*got)[key].type() == value.type();
        CHECK(same, "Знімок: ключі й типи ПриватБанку, state " + (*got)["state"].get<std::string>());
    }
    CHECK(none["state"] == "none", "Знімок: операцій не було - none");
    const Json intent = pending.value("intent", Json::object());
    CHECK(intent.size() == 5 && intent["method"] == "Purchase" && intent["amount"] == "1.00"
          && intent["requestId"] == "id-1" && intent["operationNumber"] == "N-1"
          && intent["startedAt"].get<std::string>().size() == 24,
          "Знімок: спільні поля intent і поля протоколу - один об'єкт");
    CHECK(pending.dump().find("target-a") == std::string::npos, "Знімок: ключ цілі не виходить");
    CHECK(pending["facts"].is_null() && pending["factsCode"] == ""
          && pending["terminalIdle"] == false, "Знімок: «очікує» фактів не має");
}

// Читання знімка нічого не змінює, зокрема «віддано».
static void TestPeek(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    const Json pending = op.PeekOutcome();
    CHECK(pending["state"] == "pending" && port.resolves == 0, "Читання знімка: «очікує», з'ясування не кличеться");
    const bool settled = SettleUnseen(op, port, 1, Approved());
    const Json seen = op.PeekOutcome();
    const ResultEnvelope gate = op.Run(Payment());
    CHECK(settled && seen["state"] == "resolved" && IsUnknown(gate, "resolved") && OutcomeOf(gate) == seen
          && port.performs == 1, "Читання знімка: форма payload.outcome, гейта не відкриває");
}

static void TestPortDataAndText(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    int texts = 0;
    port.unknownText = [&](const std::string& reason, const AcquiringResolution* r) {
        ++texts;
        return "порт:" + reason + ":" + (r ? r->factsCode : std::string("?"));
    };
    CHECK(!op.InquireOf(1) && texts == 0, "Текст 17: без наміру порт не питають");

    AcquiringIntent intent = Payment();
    intent.portData = Json{ { "secret", "port-only" } };
    const ResultEnvelope lost = op.Run(intent);
    const ResultEnvelope gate = op.Run(Payment());
    CHECK(port.performData == intent.portData && port.gateData == intent.portData
          && Dump(lost).find("port-only") == std::string::npos && OutcomeOf(lost)["intent"].size() == 5,
          "Дані порту: доходять до Perform і живуть із наміром, у знімок не виходять");
    CHECK(lost.description == "порт:TIMEOUT:?" && gate.description.rfind("гейт:", 0) == 0,
          "Текст 17: результат команди - текст порту, на гейті - текст гейта");
    port.answer = Approved();
    if (background) port.Settle(op, Approved());
    CHECK(Inquired(op, 1).description == "порт:TIMEOUT:OK", "Текст 17: InquireOf - текст порту з розв'язкою");

    port.unknownText = [](const std::string&, const AcquiringResolution*) -> std::string { throw std::runtime_error("збій"); };
    const std::string failed = Inquired(op, 1).description;
    port.unknownText = {};
    CHECK(!failed.empty() && failed == Inquired(op, 1).description, "Текст 17: виняток порту - текст класу");

    port.unknownText = [](const std::string&, const AcquiringResolution*) { return std::string("текст порту"); };
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) {
        ctx.OnWire(); return AcquiringOutcome::Unknown("TIMEOUT", std::nullopt, "свій текст"); };
    CHECK(op.Run(Payment()).description == "свій текст", "Текст 17: description команди має перевагу над текстом порту");
}

// Ознака «гроші не рухались»: лише до відправки або за однозначною відмовою порту.
static void TestMarks(bool background) {
    const auto declined = [] { return ResultEnvelope::Fail("BANK_DECLINED", ""); };
    const struct { const char* name; std::function<AcquiringOutcome(AcquiringContext&)> perform;
                   AcquiringVerdict verdict; bool untouched; } cases[] = {
        { "Refused", [&](AcquiringContext& ctx) { ctx.OnWire(); return AcquiringOutcome::Refused(declined()); },
          AcquiringVerdict::Rejected, true },
        { "виняток до OnWire", [](AcquiringContext&) -> AcquiringOutcome { throw std::runtime_error("до"); },
          AcquiringVerdict::Rejected, true },
        { "виняток після OnWire", [](AcquiringContext& ctx) -> AcquiringOutcome {
            ctx.OnWire(); throw std::runtime_error("після"); }, AcquiringVerdict::Pending, false },
        { "Known без ознаки", [&](AcquiringContext& ctx) { ctx.OnWire(); return AcquiringOutcome::Known(declined()); },
          AcquiringVerdict::Review, false } };
    for (const auto& c : cases) {
        FakePort port(background);
        AcquiringOperation op(port);
        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) { return c.perform(ctx); };
        const AcquiringReply reply = op.Run(Payment());
        CHECK(reply.judgement.verdict == c.verdict && reply.marks.moneyUntouched == c.untouched
              && !reply.marks.heldByGate && !reply.marks.repeatRefused,
              std::string("Ознака: ") + c.name);
    }
}

// Порт, що судить за джерелом: успішна відповідь доводить оплату, факти після обриву - як скаже afterBreak.
static void JudgeBySource(FakePort& port, const std::atomic<AcquiringVerdict>& afterBreak) {
    port.judge = [&afterBreak](const AcquiringEvidence& e) {
        AcquiringJudgement j = AcquiringCommonJudgement(e);
        if (e.source == AcquiringEvidence::Source::Resolved) j.verdict = afterBreak;
        if (e.source == AcquiringEvidence::Source::Answer && e.envelope->ok) j.verdict = AcquiringVerdict::Approved;
        return j;
    };
}

// Гейт: ознака - про нову команду, вердикт і покоління - про попередню. Повтор відбиває клас, і лише після гейта.
static void TestGateVerdictAndRepeat(bool background) {
    std::atomic<AcquiringVerdict> afterBreak{ AcquiringVerdict::Approved };
    FakePort port(background);
    JudgeBySource(port, afterBreak);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    AcquiringIntent refund = Payment();
    refund.method = "Refund";
    op.SetRequestId("first", false);
    const AcquiringReply lost = op.Run(refund);
    CHECK(lost.judgement.verdict == AcquiringVerdict::Pending && lost.generation == 1 && !lost.marks.Any(),
          "Вердикт: доля невідома - pending");

    port.perform = [](AcquiringIntent&, AcquiringContext&) { return Success(); };
    const auto heldFirst = [&](const AcquiringReply& r, AcquiringVerdict verdict) {
        return r.marks.heldByGate && !r.marks.moneyUntouched && !r.marks.repeatRefused && r.generation == 1
            && r.judgement.verdict == verdict && r.judgement.operation == "refund" && port.performs == 1;
    };
    CHECK(heldFirst(op.Run(Payment()), AcquiringVerdict::Pending), "Вердикт: гейт, «очікує» - pending попередньої");
    port.answer = Approved();
    if (background) port.Settle(op, *port.answer);
    op.SetRequestId("first", true);
    CHECK(heldFirst(op.Run(Payment()), AcquiringVerdict::Approved),
          "Вердикт: гейт раніше за повтор, з'ясовано - вердикт попередньої");

    op.SetRequestId("first", true);
    const AcquiringReply repeat = op.Run(Payment());
    CHECK(repeat.code == "UNKNOWN_OUTCOME" && !repeat.payload.contains("outcome") && repeat.marks.repeatRefused
          && repeat.marks.moneyUntouched && !repeat.marks.heldByGate && repeat.generation == 0
          && port.performs == 1, "Повтор після гейта: 17 без знімка, команди на порту немає");
    CHECK(op.Run(Payment()).ok && port.performs == 2, "Повтор: ознака діє один раз");
}

// Питання про названу операцію не віддає фактів іншої й не відкриває її гейта, а винесений вердикт не змінюється.
static void TestInquireOfAndStableVerdict(bool background) {
    std::atomic<AcquiringVerdict> afterBreak{ AcquiringVerdict::Approved };
    FakePort port(background);
    JudgeBySource(port, afterBreak);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    ResolveAndDeliver(op, port);
    afterBreak = AcquiringVerdict::Review;   // тепер порт сказав би інше
    const AcquiringReply again = Inquired(op, 1);
    CHECK(StateOf(again) == "resolved" && again.generation == 1 && again.judgement.verdict == AcquiringVerdict::Approved,
          "Вердикт: після розв'язки не змінюється");

    afterBreak = AcquiringVerdict::Approved;
    const bool unseen = GenerationOf(op.Run(Payment())) == 2 && SettleUnseen(op, port, 2, Approved("SECOND"));
    afterBreak = AcquiringVerdict::Review;
    CHECK(unseen && !op.InquireOf(1) && !op.InquireOf(3), "InquireOf: знімок іншого покоління не її - відповіді немає");
    const AcquiringReply held = op.Run(Payment());
    CHECK(held.marks.heldByGate && held.generation == 2 && OutcomeOf(held)["factsCode"] == "SECOND" && port.performs == 2
          && held.judgement.verdict == AcquiringVerdict::Approved,
          "InquireOf: питання про іншу операцію гейта не відкрило, вердикт - винесений раз");
}

int main() {
    // Дефект слота чи Close може повісити прогін; зависання - теж червоне.
    std::thread([] {
        std::this_thread::sleep_for(60s);
        std::printf("[FAIL] прогін триває понад 60 с\n");
        std::fflush(stdout);
        std::_Exit(1);
    }).detach();

    for (const bool background : { false, true }) {
        g_port = background ? "[Б] " : "[А] ";
        TestOneSlot(background);
        TestRequestIdIsOneShot(background);
        TestGate(background);
        TestGeneration(background);
        TestExceptions(background);
        TestKnownResultKeepsSnapshot(background);
        TestBackgroundCompletion(background);
        TestClose(background);
        TestTarget(background);
        TestAbandon(background);
        TestUnseenFacts(background);
        TestSnapshotShape(background);
        TestPeek(background);
        TestPortDataAndText(background);
        TestMarks(background);
        TestGateVerdictAndRepeat(background);
        TestInquireOfAndStableVerdict(background);
    }
    std::printf("\n%s (FAIL: %d)\n", g_failed ? "FAILED" : "OK", g_failed.load());
    return g_failed ? 1 : 0;
}
