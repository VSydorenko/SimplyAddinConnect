// Самотест емулятора термінала SSI: фікстури tests/data/ssi - оракул (ті самі запити дають відповіді
// тієї самої форми) плюс по одній перевірці на кожен метод керування. pch НЕ підключаємо.
#include <winsock2.h>
#include <ws2tcpip.h>
#include "support/SsiTerminalEmulator.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <windows.h>

using Json = nlohmann::ordered_json;
using Outcome = SsiTerminalEmulator::Outcome;

static int g_failed = 0;
#define CHECK(c,n) do{ if(c){std::printf("[PASS] %s\n",std::string(n).c_str());} else {std::printf("[FAIL] %s\n",std::string(n).c_str());++g_failed;} }while(0)

static void Sleep_(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Власний клієнт тесту: сирі байти туди й один кадр назад.
struct Client {
    SOCKET s = INVALID_SOCKET;

    ~Client() { Close(); }
    bool Open(int port) {
        Close();
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(static_cast<u_short>(port));
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) Close();
        return IsOpen();
    }
    bool IsOpen() const { return s != INVALID_SOCKET; }
    void Close() {
        if (s != INVALID_SOCKET) closesocket(s);
        s = INVALID_SOCKET;
    }
    void SendRaw(const std::string& bytes) { send(s, bytes.data(), static_cast<int>(bytes.size()), 0); }
    void Send(const Json& request) { SendRaw(Frame(request.dump())); }
    void Send(const std::string& method, const Json& params = Json()) {
        Json r{ { "method", method } };
        if (!params.is_null()) r["params"] = params;
        Send(r);
    }

    static std::string Frame(const std::string& data) {
        std::string f{ '\x02', '\x66', '\x01', static_cast<char>(data.size() >> 8),
                       static_cast<char>(data.size() & 0xFF) };
        char lrc = 0;
        for (const char c : data) lrc ^= c;
        return f + data + lrc;
    }

    // "frame" - кадр у out; "closed" - з'єднання закрито; "timeout".
    std::string Receive(std::string& out, int timeoutMs = 3000) {
        out.clear();
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < until) {
            if (out.size() >= 5) {
                const size_t length = 6 + (static_cast<unsigned char>(out[3]) << 8) + static_cast<unsigned char>(out[4]);
                if (out.size() >= length) return "frame";
            }
            fd_set set;
            FD_ZERO(&set);
            FD_SET(s, &set);
            timeval wait{ 0, 5000 };
            if (select(0, &set, nullptr, nullptr, &wait) == 0) continue;
            char chunk[4096];
            const int n = recv(s, chunk, sizeof(chunk), 0);
            if (n <= 0) return "closed";
            out.append(chunk, n);
        }
        return "timeout";
    }

    static Json Data(const std::string& frame) {
        return frame.size() < 6 ? Json() : Json::parse(frame.substr(5, frame.size() - 6), nullptr, false);
    }

    // Запит і відповідь; null - відповіді не було.
    Json Call(const std::string& method, const Json& params = Json(), int timeoutMs = 3000) {
        Send(method, params);
        std::string frame;
        return Receive(frame, timeoutMs) == "frame" ? Data(frame) : Json();
    }
};

static std::string Hex(const std::string& hex) {
    std::string out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
        out += static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16));
    return out;
}

static std::string Str(const Json& j, const char* key) {
    const auto it = j.is_object() ? j.find(key) : j.end();
    return j.is_object() && it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}
static Json Params(const Json& j) { return j.is_object() && j.contains("params") ? j["params"] : Json::object(); }

// Однаковий набір ключів на всіх рівнях (масиви - за першим елементом); значення не порівнюються.
static bool SameKeys(const Json& a, const Json& b) {
    if (a.type() != b.type() && !(a.is_number() && b.is_number())) return false;
    if (a.is_object()) {
        if (a.size() != b.size()) return false;
        for (const auto& item : a.items())
            if (!b.contains(item.key()) || !SameKeys(item.value(), b[item.key()])) return false;
    }
    if (a.is_array() && !a.empty() && !b.empty()) return SameKeys(a[0], b[0]);
    return a.is_array() ? a.empty() == b.empty() : true;
}

// Порожній рядок - відповідь тієї самої форми; інакше - у чому різниця.
static std::string Difference(const Json& expected, const Json& actual) {
    if (!actual.is_object()) return "відповіді немає";
    for (const char* key : { "errorCode", "method", "status" })
        if (Str(expected, key) != Str(actual, key))
            return std::string(key) + " '" + Str(actual, key) + "' замість '" + Str(expected, key) + "'";
    if (expected.value("error", false) != actual.value("error", false)) return "error";
    if (!SameKeys(expected, actual)) return "набір ключів: " + actual.dump();
    const Json e = Params(expected), a = Params(actual);
    if (Str(e, "transactionResult") != Str(a, "transactionResult")) return "transactionResult";
    if (Str(e, "receipt").empty() != Str(a, "receipt").empty()) return "порожність чека";
    return "";
}

static Json LoadFixture(const std::string& name) {
    std::ifstream in(std::filesystem::u8path(std::string(SSI_FIXTURES_DIR) + "/" + name + ".json"), std::ios::binary);
    return in ? Json::parse(in, nullptr, false) : Json();
}

static void Scenario(SsiTerminalEmulator& t, const std::string& name) {
    int cardMs = 200;
    Outcome outcome = Outcome::Approve;
    if (name == "card_timeout") outcome = Outcome::CardTimeout;
    if (name == "cancel_on_terminal") outcome = Outcome::CancelOnTerminal;
    if (name == "no_internet") outcome = Outcome::NoBank;
    // Тут операцію завершує Interrupt із фікстури, а не час.
    if (name == "interrupt" || name == "busy" || name == "drop_waiting_card") cardMs = 5000;
    t.SetOutcome(outcome);
    t.SetStepMs(cardMs, 200);
    t.SetIdleCloseMs(name == "idle_close" ? 300 : 0);
}

// Операції дня, що є в записі, але не мають фікстури: на них спирається find_by_uid.
static void MissingHistory(SsiTerminalEmulator& t, const char* uid) {
    Client c;
    c.Open(t.Port());
    c.Call("Purchase", { { "transAmount", "100" }, { "transCurrency", "980" },
                         { "merchantId", "MERCHANT0000001" }, { "transactionUid", uid } });
    for (int i = 0; i < 400 && t.Status() != "S00"; ++i) Sleep_(5);
}

static void Replay(SsiTerminalEmulator& t, const std::string& name) {
    const Json fixture = LoadFixture(name);
    if (!fixture.is_object()) { CHECK(false, "Фікстура " + name + " читається"); return; }
    Scenario(t, name);

    Client primary, secondary;
    const Json& steps = fixture["steps"];
    std::string failure, previous = "S00", path;
    bool freshConnection = true;
    Json sent;
    for (size_t i = 0; i < steps.size() && failure.empty(); ++i) {
        const Json& step = steps[i];
        const std::string ev = Str(step, "ev");
        const std::string where = "крок " + std::to_string(i) + ": ";
        if (ev == "connect") {
            Client& c = primary.IsOpen() ? secondary : primary;
            if (!c.Open(t.Port())) failure = where + "з'єднання";
            if (&c == &primary) freshConnection = true;
        }
        else if (ev == "close") {
            (secondary.IsOpen() ? secondary : primary).Close();
        }
        else if (ev == "tx") {
            sent = step.contains("json") ? step["json"] : Json();
            if (i + 1 < steps.size() && Str(steps[i + 1], "state") == "closed") Sleep_(600);
            primary.SendRaw(step.contains("hex") ? Hex(Str(step, "hex")) : Client::Frame(sent.dump()));
        }
        else if (ev == "rx") {
            std::string frame;
            if (Str(step, "state") == "closed") {
                if (primary.Receive(frame) != "closed") failure = where + "термінал не закрив з'єднання";
                continue;
            }
            const Json& expected = step["json"];
            const std::string want = Str(expected, "status");
            // S01 на живому терміналі непостійний саме в двох місцях: на старті (причина невідома,
            // спека §5.0.3) і між карткою та банком (є не в кожній оплаті запису). Решта - строго.
            if (want == "S01" && previous == "S00") {
                if (primary.Receive(frame) != "frame") failure = where + "відповіді немає";
                continue;
            }
            const bool verbatim = step.value("verbatim", false) && step.contains("hex");
            std::string state = primary.Receive(frame);
            if (!want.empty()) {
                // Стан опитуємо до потрібного. Інший стан, крім попереднього, - зайвий у послідовності;
                // після нового з'єднання проміжні стани операції, що йшла без каси, пропускаємо.
                for (int tries = 0; state == "frame" && Str(Client::Data(frame), "status") != want; ++tries) {
                    const std::string got = Str(Client::Data(frame), "status");
                    const bool transit = got == "S01" && previous == "S02" && want == "S04";
                    if (tries > 1000 || (got != previous && !transit && !(freshConnection && want == "S00"))) {
                        failure = where + "стан " + got + " замість " + want + " після " + path;
                        break;
                    }
                    Sleep_(5);
                    primary.Send(sent);
                    state = primary.Receive(frame);
                }
                if (want != previous) path += " " + want;
                previous = want;
                freshConnection = false;
            }
            if (!failure.empty()) break;
            if (state != "frame") failure = where + state;
            else if (verbatim && frame != Hex(Str(step, "hex")))
                failure = where + "байти: " + frame.substr(5, frame.size() - 6);
            else {
                const std::string difference = Difference(expected, Client::Data(frame));
                if (!difference.empty()) failure = where + difference;
            }
        }
    }
    CHECK(failure.empty(), "Фікстура " + name + (failure.empty() ? "" : " - " + failure));
}

static void TestFixtures() {
    SsiTerminalEmulator t;
    if (!t.Start()) { CHECK(false, "Емулятор стартує"); return; }
    // Порядок польового запису: кожна фікстура продовжує стан термінала після попередньої.
    for (const char* name : { "read_only", "idle_close", "bad_requests", "purchase_rejected", "card_timeout",
                              "interrupt", "cancel_on_terminal", "busy", "drop_waiting_card", "purchase_ok",
                              "duplicate_uid", "void_ok_and_rejected", "purchase_ok_guid", "refund_by_rrn_rejected",
                              "refund_by_auth_ok", "drop_after_send", "drop_in_bank_exchange",
                              "crash_in_bank_exchange", "recover_after_crash", "no_internet" })
        Replay(t, name);
    Scenario(t, "");
    MissingHistory(t, "uid-000000000024");
    MissingHistory(t, "uid-000000000025");
    for (const char* name : { "find_by_uid", "echo_overwrites", "x_report" }) Replay(t, name);

    // Негативний контроль: звірка мусить бачити зайвий ключ, інший результат і порожній чек.
    const Json good = Json::parse(R"({"errorCode":"E12","errorDescription":"","error":true,"method":"GetLastResult",
        "params":{"transactionResult":"CANCELLED","errorDetails":"x"}})");
    Json extra = good, other = good;
    extra["params"]["rrn"] = "";
    other["params"]["transactionResult"] = "FAILED";
    Json receipt = good, blank = good;
    receipt["params"]["receipt"] = "x";
    blank["params"]["receipt"] = "";
    CHECK(Difference(good, good).empty() && !Difference(good, extra).empty() && !Difference(good, other).empty()
              && !Difference(extra, good).empty() && !Difference(receipt, blank).empty(), "Негативний контроль звірки");
}

static Json Purchase(const std::string& uid, const char* amount = "100") {
    return { { "transAmount", amount }, { "transCurrency", "980" }, { "merchantId", "MERCHANT0000001" },
             { "transactionUid", uid } };
}
static bool WaitIdle(SsiTerminalEmulator& t) {
    for (int i = 0; i < 600 && t.Status() != "S00"; ++i) Sleep_(5);
    return t.Status() == "S00";
}

static void TestControls() {
    SsiTerminalEmulator t;
    if (!t.Start()) { CHECK(false, "Емулятор стартує"); return; }
    Client c;
    c.Open(t.Port());
    const auto run = [&](const std::string& uid) {
        if (!c.IsOpen()) c.Open(t.Port());
        c.Call("Purchase", Purchase(uid));
        WaitIdle(t);
        return c.Call("GetLastResult");
    };
    const auto reopen = [&] { c.Open(t.Port()); };
    const auto closed = [&] {
        std::string frame;
        return c.Receive(frame) == "closed";
    };

    // SetOutcome: підсумки, яких у записі немає.
    struct Case { Outcome outcome; bool error; const char* code; const char* result; const char* response; const char* amount; };
    bool outcomes = true;
    int n = 0;
    for (const Case& k : { Case{ Outcome::Decline, true, "", "DECLINED_ONLINE", "05", "100" },
                           Case{ Outcome::Partial, false, "", "APPROVED_ONLINE", "00", "50" },
                           Case{ Outcome::ErrorButApproved, true, "E21", "APPROVED_ONLINE", "00", "100" },
                           Case{ Outcome::ApprovedNonZeroCode, false, "", "APPROVED_ONLINE", "10", "100" } }) {
        t.SetOutcome(k.outcome);
        const Json r = run("outcome-" + std::to_string(++n));
        const Json p = Params(r);
        outcomes = outcomes && r.is_object() && r.value("error", !k.error) == k.error && Str(r, "errorCode") == k.code
                   && Str(p, "transactionResult") == k.result && Str(p, "responseCode") == k.response
                   && Str(p, "transAmount") == k.amount;
    }
    t.SetOutcome(Outcome::Approve);
    const Json sale = Params(run("sale"));
    t.SetOutcome(Outcome::WrongRrn);
    c.Call("Void", { { "invoiceNum", Str(sale, "invoiceNum") }, { "merchantId", "MERCHANT0000001" },
                     { "transactionUid", "void" } });
    WaitIdle(t);
    const Json voided = Params(c.Call("GetLastResult"));
    outcomes = outcomes && Str(voided, "originalTrnName") == "Void" && Str(voided, "responseCode") == "00"
               && !Str(sale, "rrn").empty() && Str(voided, "rrn") != Str(sale, "rrn");
    t.SetOutcome(Outcome::StayInBank);
    c.Call("Purchase", Purchase("stay"));
    Sleep_(500);
    outcomes = outcomes && t.Status() == "S04";
    CHECK(outcomes, "SetOutcome: відмова, часткове, суперечливі, чужий RRN, вічний S04");

    t.Reset();
    CHECK(t.Status() == "S00" && Str(c.Call("GetLastResult"), "errorCode") == "E20"
              && Str(c.Call("GetResultByUid", { { "transactionUid", "sale" } }), "errorCode") == "E21",
          "Reset: порожній термінал");
    t.SetOutcome(Outcome::Approve);

    t.SetStepMs(700, 60);
    c.Call("Purchase", Purchase("step"));
    Sleep_(400);
    CHECK(t.Status() == "S02" && WaitIdle(t), "SetStepMs: картку чекає заданий час");
    t.SetStepMs(60, 60);

    t.SetMerchants({ "A", "B" });
    CHECK(Params(c.Call("GetMerchantList")).value("merchantCount", 0) == 2
              && Str(c.Call("Purchase", Purchase("m")), "errorCode") == "E07", "SetMerchants: перелік і відмова E07");
    t.SetMerchants({ "MERCHANT0000001" });

    const int before = t.Count("Purchase");
    t.RejectNext("Purchase", "E06");
    const Json rejected = c.Call("Purchase", Purchase("reject"));
    CHECK(Str(rejected, "errorCode") == "E06" && t.Status() == "S00"
              && Str(c.Call("Purchase", Purchase("reject")), "errorCode").empty() && WaitIdle(t),
          "RejectNext: одна відмова, операція не стартує");
    CHECK(t.Count("Purchase") == before + 2, "Count: рахує й відхилені команди");

    const auto found = [&](const char* uid) {
        if (!c.IsOpen()) reopen();
        return Str(Params(c.Call("GetResultByUid", { { "transactionUid", uid } })), "transactionResult");
    };
    t.DropAfter("Purchase", true);
    c.Send("Purchase", Purchase("drop-before"));
    bool dropped = closed();
    reopen();
    dropped = dropped && WaitIdle(t) && found("drop-before") == "APPROVED_ONLINE";
    t.DropAfter("Purchase", false);
    const Json acknowledged = c.Call("Purchase", Purchase("drop-after"));
    dropped = dropped && Str(acknowledged, "method") == "Purchase" && closed();
    reopen();
    CHECK(dropped && WaitIdle(t) && found("drop-after") == "APPROVED_ONLINE", "DropAfter: команду виконано");

    t.LoseNext("Purchase");
    c.Send("Purchase", Purchase("lost"));
    const bool lost = closed();
    reopen();
    CHECK(lost && t.Status() == "S00" && found("lost").empty(), "LoseNext: команду не виконано");

    t.SilenceNext("Purchase");
    const bool silent = c.Call("Purchase", Purchase("silent"), 200).is_null();
    CHECK(silent && WaitIdle(t) && found("silent") == "APPROVED_ONLINE", "SilenceNext: без відповіді, з'єднання живе");

    t.SetStepMs(60, 600);
    t.DropWhenStatus("S04");
    c.Call("Purchase", Purchase("bank"));
    const bool cut = closed() && t.Status() == "S04";
    reopen();
    CHECK(cut && WaitIdle(t) && found("bank") == "APPROVED_ONLINE", "DropWhenStatus: обрив у S04, операція триває");

    const size_t received = t.Received().size();
    const int connections = t.Connections();
    t.SetStepMs(200, 200);
    c.Call("Purchase", Purchase("offline"));
    t.SetOnline(false);
    const bool gone = closed();
    Client other;
    const bool refused = !other.Open(t.Port());
    const bool finished = WaitIdle(t);
    const int port = t.Port();
    t.SetOnline(true);
    reopen();
    CHECK(gone && refused && finished && t.Port() == port && c.IsOpen() && found("offline") == "APPROVED_ONLINE",
          "SetOnline: недосяжний, операція триває, повертається на той самий порт");
    CHECK(t.Connections() == connections + 1, "Connections: лише прийняті");
    const auto wire = t.Received();
    CHECK(wire.size() > received && Str(wire[received], "method") == "Purchase"
              && Str(Params(wire[received]), "transactionUid") == "offline", "Received: запити в порядку дроту");
    t.SetStepMs(60, 60);

    t.ForeignOperation();
    const Json foreign = Params(c.Call("GetLastResult"));
    CHECK(Str(foreign, "transactionUid") != "offline" && Str(foreign, "responseCode") == "00"
              && found("offline") == "APPROVED_ONLINE", "ForeignOperation: чужий останній, наш у журналі");

    t.EchoLastResult();
    const Json echo = Params(c.Call("GetLastResult"));
    CHECK(Str(echo, "originalTrnName") == "Echo" && Str(echo, "responseCode") == "00" && !echo.contains("transactionUid"),
          "EchoLastResult: успіх без номера");

    t.SetStartDelayMs(600);
    const bool accepted = Str(c.Call("Purchase", Purchase("late")), "errorCode").empty();
    const bool pending = t.Status() == "S00" && found("late").empty()
                         && Str(Params(c.Call("GetLastResult")), "transactionUid") != "late"
                         && Str(c.Call("Purchase", Purchase("late-second")), "errorCode") == "E06";
    Sleep_(900);
    CHECK(accepted && pending && WaitIdle(t) && found("late") == "APPROVED_ONLINE",
          "SetStartDelayMs: прийнято, спершу S00 без результату, друга команда E06");
    c.Call("Echo", Json{ { "merchantId", "MERCHANT0000001" } });
    CHECK(t.Status() == "S04" && WaitIdle(t), "SetStartDelayMs: не фінансова команда без затримки");
    t.SetStartDelayMs(0);

    t.SetSilent("PingDevice", true);
    const bool muted = c.Call("PingDevice", Json(), 200).is_null() && c.Call("PingDevice", Json(), 200).is_null()
                       && !c.Call("GetStatus").is_null();
    t.SetSilent("PingDevice", false);
    CHECK(muted && !c.Call("PingDevice").is_null(), "SetSilent: мовчить до скасування, з'єднання живе");

    t.SetError("Purchase", "E07");
    const bool failing = Str(c.Call("Purchase", Purchase("error")), "errorCode") == "E07"
                         && Str(c.Call("Purchase", Purchase("error")), "errorCode") == "E07"
                         && t.Status() == "S00" && found("error").empty();
    t.SetError("Purchase", "");
    CHECK(failing && Str(c.Call("Purchase", Purchase("error")), "errorCode").empty() && WaitIdle(t),
          "SetError: щоразу код без виконання, порожній скасовує");

    t.SetStartDelayMs(5000);
    t.SetSilent("PingDevice", true);
    t.SetError("Purchase", "E07");
    t.Reset();
    CHECK(!c.Call("PingDevice").is_null() && Str(c.Call("Purchase", Purchase("after-reset")), "errorCode").empty()
              && t.Status() == "S02" && WaitIdle(t), "Reset: скидає затримку, мовчання й помилку");

    t.SetIdleCloseMs(100);
    reopen();
    c.Call("PingDevice");
    CHECK(closed(), "SetIdleCloseMs: простій закриває з'єднання");
}

// Stop при відкритих з'єднаннях, команді без відповіді й незавершеній операції не зависає.
static void TestStop() {
    SsiTerminalEmulator t;
    if (!t.Start()) { CHECK(false, "Емулятор стартує"); return; }
    Client operation, waiting;
    operation.Open(t.Port());
    waiting.Open(t.Port());
    t.SetOutcome(Outcome::StayInBank);
    operation.Call("Purchase", Purchase("stop"));
    t.SilenceNext("PingDevice");
    waiting.Send(std::string("PingDevice"));
    Sleep_(200);
    std::atomic<bool> stopped{ false };
    std::thread stopper([&] { t.Stop(); stopped = true; });
    for (int i = 0; i < 600 && !stopped; ++i) Sleep_(5);
    CHECK(stopped.load(), "Stop: не зависає при відкритих з'єднаннях");
    if (!stopped) std::_Exit(1);          // потік не приєднати - далі процес лише зависне
    stopper.join();
    std::string frame;
    CHECK(operation.Receive(frame) == "closed" && waiting.Receive(frame) == "closed", "Stop: клієнти бачать обрив");
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    TestFixtures();
    TestControls();
    TestStop();
    std::printf("\n=== ssi_emulator_selftest: %s (FAIL: %d) ===\n", g_failed ? "FAIL" : "PASS", g_failed);
    WSACleanup();
    return g_failed ? 1 : 0;
}
