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
#include <utility>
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
    std::string       queryAmount;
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
    Json performData;                            // portData, з якими прийшов Perform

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
        queryAmount = q.intent.amount;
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

static AcquiringOutcome Busy() {   // відмова обладнання: до дроту не дійшло
    return AcquiringOutcome::Known(ResultEnvelope::Fail("DEVICE_BUSY", ""));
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

// Питання каси про операцію; порожня відповідь - клас її не пам'ятає.
static AcquiringReply Inquired(AcquiringOperation& op, std::uint64_t generation) {
    return op.InquireOf(generation).value_or(AcquiringReply{});
}

// Довести долю останньої операції до «з'ясовано».
static AcquiringReply Resolve(AcquiringOperation& op, FakePort& port, std::uint64_t generation = 1) {
    AcquiringReply env = Inquired(op, generation);
    if (port.background) {
        port.Settle(op, *port.answer);
        env = Inquired(op, generation);
    }
    return env;
}

// Фонове з'ясування останньої операції принесло факти, каса про них не питала.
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
        const Json before = OutcomeOf(Resolve(op, port));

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

// І3: доля попередньої невідома або відома й непрочитана - команда йде на дріт у тому самому виклику.
static void TestPreviousDoesNotStop(bool background) {
    for (const bool settled : { false, true }) {
        const std::string how = settled ? " (відома, непрочитана)" : " (невідома)";
        FakePort port(background);
        AcquiringOperation op(port);
        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
        bool ready = IsUnknown(op.Run(Payment()), "pending");
        if (settled) ready = ready && SettleUnseen(op, port, 1, Approved());

        port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { ctx.OnWire(); return Success("second"); };
        const AcquiringReply second = op.Run(Payment("2.00"));
        CHECK(ready && second.ok && second.payload.value("mark", "") == "second" && second.generation == 0
              && port.performs == 2 && port.lastIntent.amount == "2.00" && port.resolves == 0,
              "І3: друга оплата на дроті в тому самому виклику" + how);
        int ran = 0;
        const ResultEnvelope report = op.RunPlain([&](const AcquiringContext&) { ++ran; return ResultEnvelope::Ok(); });
        CHECK(ready && report.ok && ran == 1 && port.resolves == 0, "І3: звірка йде в тому самому виклику" + how);
        CHECK(StateOf(ResultEnvelope::Ok({ { "outcome", op.PeekOutcome() } })) == (settled ? "resolved" : "pending"),
              "І3: доля попередньої лишилась своєю" + how);
    }
}

// І2: команда, якій відмовило обладнання, не змінює долі попередньої; звільнилось - попередню з'ясовано.
static void TestHardwareRefusal(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    const bool lost = IsUnknown(op.Run(Payment()), "pending");
    port.perform = [](AcquiringIntent&, AcquiringContext&) { return Busy(); };
    const AcquiringReply refused = op.Run(Payment("2.00"));
    const AcquiringReply first = Inquired(op, 1);
    CHECK(lost && refused.code == "DEVICE_BUSY" && refused.judgement.verdict == AcquiringVerdict::Rejected
          && refused.marks.moneyUntouched && refused.generation == 0, "І2: зайнятий термінал - rejected");
    CHECK(IsUnknown(first, "pending") && first.judgement.verdict == AcquiringVerdict::Pending,
          "І2: доля попередньої досі «очікує»");
    port.answer = Approved();
    const AcquiringReply after = Resolve(op, port);
    CHECK(IsUnknown(after, "resolved") && OutcomeOf(after)["facts"] == port.answer->facts
          && OutcomeOf(after)["intent"]["amount"] == "1.00", "І2: термінал звільнився - попередню з'ясовано");
}

// Питання й факти за поколінням діють на операцію, після якої вже були інші, і лише на неї.
static void TestOlderOperation(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment("1.00"));
    port.target = "tcp://target-b:1";
    op.Run(Payment("2.00"));
    const bool three = GenerationOf(op.Run(Payment("3.00"))) == 3;

    port.answer = Approved("FIRST");
    const AcquiringReply asked = Inquired(op, 1);
    CHECK(three && port.resolves == 1 && port.queryGeneration == 1 && port.queryAmount == "1.00" && !port.querySameTarget,
          "Не остання: спроба з'ясування - саме про неї і її ціль");
    if (background) CompleteFromThread(op, 1, Approved("FIRST"));
    const AcquiringReply first = background ? Inquired(op, 1) : asked;
    CHECK(IsUnknown(first, "resolved") && first.generation == 1 && OutcomeOf(first)["factsCode"] == "FIRST"
          && OutcomeOf(first)["intent"]["amount"] == "1.00", "Не остання: InquireOf віддає її долю");

    port.answer.reset();
    const bool accepted = CompleteFromThread(op, 2, Approved("SECOND"));
    const bool again = CompleteFromThread(op, 2, Approved("LATE"));
    CHECK(accepted && !again && OutcomeOf(Inquired(op, 2))["factsCode"] == "SECOND",
          "Не остання: Complete діє раз, друге завершення відкинуто");
    CHECK(IsUnknown(Inquired(op, 3), "pending") && port.querySameTarget && OutcomeOf(Inquired(op, 1))["factsCode"] == "FIRST",
          "Не остання: чужих доль не зачеплено");

    // Друге завершення вклинюється, доки порт судить перше.
    bool inner = false;
    port.judge = [&](const AcquiringEvidence& e) {
        if (!std::exchange(inner, true)) CompleteFromThread(op, 3, Approved("INNER"));
        return AcquiringCommonJudgement(e);
    };
    const bool outer = CompleteFromThread(op, 3, Approved("OUTER"));
    CHECK(inner && !outer && OutcomeOf(Inquired(op, 3))["factsCode"] == "INNER",
          "Гонка завершень: діє перше, друге відкинуто");
}

// Р-138-2: переповнений перелік забуває найстаршу з відомою долею, а коли таких немає - найстаршу.
static void TestEviction(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    const int limit = static_cast<int>(AcquiringOperation::kRemembered);
    for (int i = 0; i < limit; ++i) op.Run(Payment());
    bool all = true;
    for (int g = 1; g <= limit; ++g) all = all && op.InquireOf(g).has_value();
    CHECK(all && CompleteFromThread(op, 5, Approved()) && CompleteFromThread(op, 2, Approved()),
          "Витіснення: до межі пам'ятає всі");
    op.Run(Payment());
    CHECK(!op.InquireOf(2) && op.InquireOf(1) && op.InquireOf(5) && op.InquireOf(limit + 1),
          "Витіснення: першою йде найстарша з відомою долею");
    op.Run(Payment());
    op.Run(Payment());
    CHECK(!op.InquireOf(5) && !op.InquireOf(1) && !CompleteFromThread(op, 1, Approved())
          && IsUnknown(Inquired(op, 3), "pending") && IsUnknown(Inquired(op, limit + 3), "pending"),
          "Витіснення: відомих немає - йде найстарша, її факти відкинуто");
}

static void TestGeneration(bool background) {   // п. 4
    FakePort port(background);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    CHECK(GenerationOf(op.Run(Payment())) == 1, "п. 4: «очікує» - покоління 1");
    const int inquire = GenerationOf(Resolve(op, port));
    CHECK(inquire == 1 && port.pendings == 1, "п. 4: InquireOf покоління не змінює, OnPending - рівно раз");

    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) {
        ctx.OnWire();
        return AcquiringOutcome::Unknown("", Approved("UNKNOWN_OUTCOME"), "свій текст");
    };
    const AcquiringReply at_once = op.Run(Payment());
    CHECK(IsUnknown(at_once, "resolved") && at_once.generation == 2 && at_once.reason.empty()
          && at_once.description == "свій текст" && port.pendings == 1,
          "п. 4: одразу «з'ясовано» - покоління 2, причини немає, OnPending не кличеться");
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
    const AcquiringReply after = op.Run(Payment());
    CHECK(IsUnknown(after, "pending") && after.reason == "STOPPED" && after.generation == 1
          && OutcomeOf(after)["intent"]["operationNumber"] == "N-1",
          "п. 5: виняток після OnWire - 17, «очікує», STOPPED");
}

static void TestKnownResultKeepsSnapshot(bool background) {   // п. 6
    FakePort port(background);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    const Json before = OutcomeOf(Resolve(op, port));
    CHECK(before.value("state", "") == "resolved", "п. 6: знімок є");
    for (const char* code : { "OK", "PARTIAL_APPROVED", "BANK_DECLINED" }) {
        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) {
            ctx.OnWire();
            ResultEnvelope env = ResultEnvelope::Ok();
            env.code = code;
            env.ok = std::string(code) != "BANK_DECLINED";
            // Успіх несе факти: вони доказ для вердикту, а не знімок.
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
    Resolve(op, port);
    CHECK(GenerationOf(op.Run(Payment())) == 2, "п. 7: друга операція «очікує», покоління 2");

    AcquiringResolution foreign = Approved("FOREIGN");
    CHECK(!CompleteFromThread(op, 1, foreign) && !CompleteFromThread(op, 3, foreign),
          "п. 7: факти з'ясованої чи невідомої операції відкинуто");
    port.answer.reset();
    CHECK(IsUnknown(Inquired(op, 2), "pending"), "п. 7: після чужих фактів знімок «очікує»");

    CHECK(SettleUnseen(op, port, 2, Approved()), "п. 7: факти свого покоління прийнято");
    Hold hold;
    port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) { hold.Stand(ctx); return Success(); };
    const Json before = OutcomeOf(Inquired(op, 2));
    std::future<AcquiringReply> running = RunAside(op);
    CHECK(WaitFor([&] { return hold.entered.load(); }), "п. 7: наступна команда йде на порт");
    CHECK(!CompleteFromThread(op, 2, foreign) && OutcomeOf(Inquired(op, 2)) == before,
          "п. 7: Complete під час активної команди знімка не псує");
    hold.release = true;
    CHECK(running.get().ok, "п. 7: наступна команда проходить");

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
        CHECK(IsUnknown(Resolve(op, port), "resolved"), "п. 8: після Open долю з'ясовано");
        bool stopLeft = true;
        port.perform = [&](AcquiringIntent&, AcquiringContext& ctx) { stopLeft = ctx.StopRequested(); return Success(); };
        CHECK(op.Run(Payment()).ok && !stopLeft, "п. 8: після Close клас приймає команди");
    }
}

// п. 9: зміна цілі операцій не завершує, а порт бачить, чи ціль та сама.
static void TestTarget(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    Inquired(op, 1);
    CHECK(port.resolves == 1 && port.querySameTarget && port.queryGeneration == 1, "п. 9: та сама ціль");
    op.Close([&] { port.target = "tcp://target-b:1"; });
    const ResultEnvelope other = Inquired(op, 1);
    CHECK(port.resolves == 2 && !port.querySameTarget && IsUnknown(other, "pending"),
          "п. 9: інша ціль - порт бачить ознаку, доля досі «очікує»");
    op.Close([&] { port.target = "tcp://target-a:1"; });
    port.answer = Approved();
    const ResultEnvelope back = Resolve(op, port);
    CHECK(port.querySameTarget && IsUnknown(back, "resolved") && OutcomeOf(back)["facts"] == port.answer->facts,
          "п. 9: ціль повернули - долю з'ясовано");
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

// Читання знімка нічого не з'ясовує.
static void TestPeek(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    const Json pending = op.PeekOutcome();
    CHECK(pending["state"] == "pending" && port.resolves == 0, "Читання знімка: «очікує», з'ясування не кличеться");
    const bool settled = SettleUnseen(op, port, 1, Approved());
    const Json seen = op.PeekOutcome();
    CHECK(settled && seen["state"] == "resolved" && OutcomeOf(Inquired(op, 1)) == seen, "Читання знімка: форма payload.outcome");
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
    Json judgeData;
    port.judge = [&](const AcquiringEvidence& e) { judgeData = e.intent.portData; return AcquiringCommonJudgement(e); };
    const ResultEnvelope lost = op.Run(intent);
    const bool performed = port.performData == intent.portData;
    judgeData = nullptr;
    port.answer = Approved();
    if (background) port.Settle(op, Approved());
    const ResultEnvelope known = Inquired(op, 1);
    CHECK(performed && judgeData == intent.portData
          && Dump(lost).find("port-only") == std::string::npos && OutcomeOf(lost)["intent"].size() == 5,
          "Дані порту: доходять до Perform і живуть із наміром, у знімок не виходять");
    CHECK(lost.description == "порт:TIMEOUT:?" && known.description == "порт:TIMEOUT:OK",
          "Текст 17: текст порту - без розв'язки й з нею");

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
              && !reply.marks.repeatRefused,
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

// Повтор ідентифікатора відбиває клас; ознака діє один раз.
static void TestRepeat(bool background) {
    FakePort port(background);
    AcquiringOperation op(port);
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    AcquiringIntent refund = Payment();
    refund.method = "Refund";
    op.SetRequestId("first", false);
    const AcquiringReply lost = op.Run(refund);
    CHECK(lost.judgement.verdict == AcquiringVerdict::Pending && lost.judgement.operation == "refund"
          && lost.generation == 1 && !lost.marks.Any(), "Вердикт: доля невідома - pending");

    port.perform = [](AcquiringIntent&, AcquiringContext&) { return Success(); };
    op.SetRequestId("first", true);
    const AcquiringReply repeat = op.Run(Payment());
    CHECK(repeat.code == "UNKNOWN_OUTCOME" && !repeat.payload.contains("outcome") && repeat.marks.repeatRefused
          && repeat.marks.moneyUntouched && repeat.generation == 0 && port.performs == 1,
          "Повтор: 17 без знімка, команди на порту немає");
    CHECK(op.Run(Payment()).ok && port.performs == 2, "Повтор: ознака діє один раз");
}

// Винесений вердикт не змінюється, хоч би що порт сказав би тепер.
static void TestStableVerdict(bool background) {
    std::atomic<AcquiringVerdict> afterBreak{ AcquiringVerdict::Approved };
    FakePort port(background);
    JudgeBySource(port, afterBreak);
    AcquiringOperation op(port);
    port.answer = Approved();
    port.perform = [](AcquiringIntent&, AcquiringContext& ctx) { return Lost(ctx); };
    op.Run(Payment());
    Resolve(op, port);
    afterBreak = AcquiringVerdict::Review;   // тепер порт сказав би інше
    const AcquiringReply again = Inquired(op, 1);
    CHECK(StateOf(again) == "resolved" && again.generation == 1 && again.judgement.verdict == AcquiringVerdict::Approved,
          "Вердикт: після розв'язки не змінюється");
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
        TestPreviousDoesNotStop(background);
        TestHardwareRefusal(background);
        TestOlderOperation(background);
        TestEviction(background);
        TestGeneration(background);
        TestExceptions(background);
        TestKnownResultKeepsSnapshot(background);
        TestBackgroundCompletion(background);
        TestClose(background);
        TestTarget(background);
        TestSnapshotShape(background);
        TestPeek(background);
        TestPortDataAndText(background);
        TestMarks(background);
        TestRepeat(background);
        TestStableVerdict(background);
    }
    std::printf("\n%s (FAIL: %d)\n", g_failed ? "FAILED" : "OK", g_failed.load());
    return g_failed ? 1 : 0;
}
