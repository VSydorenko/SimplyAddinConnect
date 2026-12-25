// ecr_ssijson_selftest - кадрувальник, кодек, класифікатор, суми, чек і вердикт SSI JSON на еталоні живого
// прогону (tests/data/ssi/live-*), зв'язок SsiLink на loopback і хід операції EcrSsiJsonDriver проти емулятора, без 1С і
// без термінала. pch тут НЕ підключаємо.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>   // до windows.h
#include <windows.h>
#include <tlhelp32.h>

#include "../src/drivers/ecr_ssijson/SsiFramer.h"
#include "../src/drivers/ecr_ssijson/SsiCodec.h"
#include "../src/drivers/ecr_ssijson/SsiClassifier.h"
#include "../src/drivers/ecr_ssijson/SsiMoney.h"
#include "../src/drivers/ecr_ssijson/SsiReceipt.h"
#include "../src/drivers/ecr_ssijson/SsiOutcome.h"
#include "../src/drivers/ecr_ssijson/SsiLink.h"
#include "../src/drivers/ecr_ssijson/EcrSsiJsonDriver.h"
#include "../src/drivers/ecr_ssijson/EcrSsiJsonAcquiring.h"
#include "../src/drivers/AcquiringFields.h"
#include "../src/platform/Journal.h"
#include "support/LiveRun.h"
#include "support/SsiTerminalEmulator.h"
#include "support/TestTcpServer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

static std::atomic<int> g_failed{ 0 };   // CHECK іде й з потоків повільних сценаріїв
#define CHECK(c,n) do{ if(c){std::printf("[PASS] %s\n",std::string(n).c_str());} else {std::printf("[FAIL] %s\n",std::string(n).c_str());++g_failed;} }while(0)

using Bytes = std::vector<uint8_t>;
using Frames = std::vector<Bytes>;
using Json = nlohmann::ordered_json;

static Bytes FromString(const std::string& s) { return { s.begin(), s.end() }; }

static Bytes FromHex(const std::string& hex) {
    Bytes out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
        out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    return out;
}

/// Повідомлення еталона за іменем: крок, метод, котра відповідь. Немає - провал і порожній об'єкт, з якого вийде valid=false.
static Json Checked(Json message, const std::string& name) {
    if (message.is_object()) return message;
    CHECK(false, "Повідомлення еталона є: " + name);
    return Json::object();
}
static Json Sent(const LiveRun& run, const std::string& step, const std::string& method) {
    return Checked(run.Sent(step, method), step + ", запит " + method);
}
static Json Got(const LiveRun& run, const std::string& step, const std::string& method, const std::string& which = LiveRun::kFirst) {
    return Checked(run.Got(step, method, which), step + ", відповідь " + method + ", " + which);
}
static std::string Text(const Json& message, const char* key) { return message["params"].value(key, ""); }

// Дані кадру за розкладкою §5.0.1; порожньо, якщо кадр коротший за обгортку.
static Bytes DataOf(const Bytes& frame) {
    if (frame.size() < 6) return {};
    return Bytes(frame.begin() + 5, frame.end() - 1);
}

// Навмисно битий кадр (чужа версія чи хибний LRC) - за самими байтами.
static bool IsBrokenFrame(const Bytes& frame) {
    uint8_t lrc = 0;
    for (const uint8_t b : DataOf(frame)) lrc ^= b;
    return frame.size() < 6 || frame[2] != 0x01 || frame.back() != lrc;
}

static Frames FeedAll(SsiFramer& framer, const Bytes& chunk) {
    Frames out;
    framer.Feed(chunk, out);
    return out;
}

// Перевірка п. 1: Wrap(дані) == кадр, Feed(кадр) віддає рівно дані.
static bool FrameRoundTrips(const Bytes& frame) {
    const Bytes data = DataOf(frame);
    SsiFramer framer;
    return framer.Wrap(data) == frame && FeedAll(framer, frame) == Frames{ data };
}

// Вердикт п. 1 по кадрах одного кроку.
struct FrameCheck {
    bool ok = true;
    int frames = 0;
    int broken = 0;
};

static FrameCheck CheckStepFrames(const std::vector<Json>& events) {
    FrameCheck r;
    for (const auto& step : events) {
        if (!step.contains("hex")) continue;
        const Bytes frame = FromHex(step["hex"].get<std::string>());
        if (IsBrokenFrame(frame)) {
            SsiFramer framer;
            r.ok = r.ok && FeedAll(framer, frame).empty();
            ++r.broken;
        } else {
            r.ok = r.ok && FrameRoundTrips(frame);
            ++r.frames;
        }
    }
    return r;
}

static void TestRunFrames(const LiveRun& run) {
    int frames = 0, broken = 0;
    for (const auto& s : run.Steps()) {
        const FrameCheck r = CheckStepFrames(s.events);
        frames += r.frames;
        broken += r.broken;
        CHECK(r.ok, "1. Кадри кроку: " + s.name);
    }
    CHECK(frames > 0, "1. Опрацьовано кадрів: " + std::to_string(frames));
    CHECK(broken == 2, "1. Навмисно битих кадрів (не віддаються): " + std::to_string(broken));
}

static void TestRunRequests(const LiveRun& run) {
    int requests = 0, broken = 0;
    for (const auto& s : run.Steps()) {
        bool ok = true;
        for (const auto& step : s.events) {
            if (step.value("ev", "") != "tx" || !step.contains("json") || !step.contains("hex")) continue;
            const Bytes frame = FromHex(step["hex"].get<std::string>());
            if (IsBrokenFrame(frame)) { ++broken; continue; }
            const Json& q = step["json"];
            SsiFramer framer;
            const Json params = q.contains("params") ? q["params"] : Json(nullptr);
            ok = ok && framer.Wrap(SsiCodec::Request(q["method"].get<std::string>(), params)) == frame;
            ++requests;
        }
        CHECK(ok, "2. Запити кроку: " + s.name);
    }
    CHECK(requests > 0, "2. Відтворено запитів: " + std::to_string(requests));
    CHECK(broken == 2, "2. Винятків (хибний LRC, версія): " + std::to_string(broken));
}

static void TestFramer() {
    const Bytes a = FromString(R"({"method":"PingDevice"})");
    const Bytes b = FromString(R"({"method":"GetStatus"})");
    SsiFramer wrapper;
    const Bytes fa = wrapper.Wrap(a), fb = wrapper.Wrap(b);

    {
        SsiFramer framer;
        Frames out;
        for (const uint8_t byte : fa) framer.Feed({ byte }, out);
        CHECK(out == Frames{ a } && framer.SkippedBytes() == 0, "3. Кадр побайтово");
    }
    {
        SsiFramer framer;
        Bytes chunk = fa;
        chunk.insert(chunk.end(), fb.begin(), fb.end());
        CHECK((FeedAll(framer, chunk) == Frames{ a, b }), "3. Два кадри одним шматком");
    }
    {
        SsiFramer framer;
        Bytes chunk = { 0xAA, 0x00, 0x02, 0x66, 0x00, 0x02 };   // сміття, хибний старт, одиночний 02
        const std::size_t garbage = chunk.size();
        chunk.insert(chunk.end(), fa.begin(), fa.end());
        CHECK(FeedAll(framer, chunk) == Frames{ a } && framer.SkippedBytes() == garbage,
              "3. Сміття перед кадром");
    }
    {
        SsiFramer framer;
        Bytes chunk = fa;
        chunk.back() ^= 0x01;
        chunk.insert(chunk.end(), fb.begin(), fb.end());
        const bool adjacent = FeedAll(framer, chunk) == Frames{ b } && framer.BadLrcCount() == 1;

        // Хибний заголовок, чия довжина накриває обидва дійсні кадри: перестрибувати її не можна.
        SsiFramer overlapped;
        Bytes covered = { 0x02, 0x66, 0x01, 0x00, 0x20 };
        const std::size_t junk = covered.size();
        covered.insert(covered.end(), fb.begin(), fb.end());
        covered.insert(covered.end(), fa.begin(), fa.end());
        CHECK(adjacent && FeedAll(overlapped, covered) == (Frames{ b, a }) &&
              overlapped.BadLrcCount() == 1 && overlapped.SkippedBytes() == junk,
              "3. Битий LRC + дійсний кадр");
    }
    {
        SsiFramer framer;
        Bytes big(SsiFramer::kMaxDataBytes);
        for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i * 7);
        const Bytes frame = framer.Wrap(big);
        CHECK(frame.size() == big.size() + 6 && FeedAll(framer, frame) == Frames{ big },
              "3. 65535 байтів даних");
    }
}

static bool ToWire(double amount, const std::string& expected) {
    std::string out;
    return TrySsiAmountToWire(amount, out) && out == expected;
}

static void TestMoney() {
    std::string out;
    CHECK(ToWire(0.1 + 0.2, "30"), "4. 0.1+0.2 -> 30");
    // 1.005 у double трохи менше за 1.005: llround(amount * 100) дає 100 (формула спеки).
    CHECK(ToWire(1.005, "100") && ToWire(1.015, "101") && ToWire(2.675, "268"), "4. 1.005-подібні");
    CHECK(!TrySsiAmountToWire(0.0, out) && !TrySsiAmountToWire(0.004, out), "4. Нуль - відмова");
    CHECK(!TrySsiAmountToWire(-1.0, out), "4. Від'ємна - відмова");
    CHECK(ToWire(99999999.99, "9999999999") && !TrySsiAmountToWire(100000000.0, out),
          "4. Межа 99 999 999,99");
    CHECK(TrySsiAmountFromWire("100", out) && out == "1.00", "4. Зворотно 100 -> 1.00");

    const struct { double amount; bool whole; } sums[] = {
        { 0.29, true }, { 1.15, true }, { 100.50, true }, { 999999.99, true }, { 0.1 + 0.2, true }, { 1.005 * 100, true },
        { 99999999.99, true }, { 100.504, false }, { 100.505, false } };
    for (const auto& s : sums)
        CHECK(IsWholeKopecks(s.amount) == s.whole, "4. Ціле число копійок: " + std::to_string(s.amount));
}

static void TestReceipt(const LiveRun& run) {
    const Json paid = Got(run, "C1", "GetLastResult", LiveRun::kAfter);
    const std::string receipt = Text(Got(run, "C1", "GetLastReceipt"), "receipt");
    const auto value = [&](const char* key) { return Text(paid, key); };
    const std::string expected =
        "        ТЕСТОВИЙ МЕРЧАНТ\n"
        "             МІСТО\n"
        "           ВУЛИЦЯ, 1\n"
        "          example.com\n"
        "        ЄДРПОУ: 00000000\n"
        "             Оплата\n"
        "\n"
        "Заг. сума:                 1.00₴\n"
        "VISA CREDIT\n"
        "Номер картки:   " + value("pan") + "\n"
        "     Безконтактна операція\n"
        "A0000000031010\n"
        "Термінал №:         Торговець №:\n"
        " " + value("terminalId") + "        " + value("merchantId") + "\n"
        "        " + value("date") + " " + value("time").substr(0, 5) + "\n"
        "Код авторизації:          " + value("authCode") + "\n"
        "Номер чеку:               " + value("invoiceNum") + "\n"
        "Номер операції:     " + value("rrn") + "\n"
        "       ОПЕРАЦІЮ СХВАЛЕНО\n"
        "\n"
        "          Чек торговця\n"
        "S/N " + Text(Got(run, "A1", "GetTerminalInfo"), "terminalSerialNumber") + " Версія 2.2.00.086\n";
    CHECK(SsiReceiptToText(receipt) == expected, "5. Чек purchase_ok - точний текст");
    const std::string xml = "<slip><line>1.00</line></slip>";
    CHECK(SsiReceiptToText(xml) == xml, "5. Не JSON - як є");
    CHECK(SsiReceiptToText("").empty(), "5. Порожній - порожній");
    CHECK(SsiReceiptToText(R"([{"type":"TextItem","text":"1.00","x":)" + std::string(30000, '[') + std::string(30000, ']') + "}]").empty(),
          "5. 30000 рівнів вкладення - порожній");
}

static void TestClassifier() {
    SsiClassifier classifier;
    const Bytes request = SsiCodec::Request("PingDevice");
    const Bytes response = FromString(R"({"method":"unknown","error":true})");
    CHECK(classifier.Classify({ &request, nullptr }, response).cls == FrameClass::PrimaryResponse,
          "6. Активний запит -> PrimaryResponse");
    CHECK(classifier.Classify({ nullptr, nullptr }, response).cls == FrameClass::Unsolicited,
          "6. Без запиту -> Unsolicited");
}

static void TestNegativeControl(const LiveRun& run) {
    const LiveRun::Step* c1 = run.Find("C1");
    std::vector<Json> steps = c1 ? c1->events : std::vector<Json>();

    const FrameCheck good = CheckStepFrames(steps);

    for (auto& step : steps) {
        if (!step.contains("hex")) continue;
        std::string hex = step["hex"].get<std::string>();
        hex[11] = hex[11] == '0' ? '1' : '0';   // молодший півбайт першого байта даних
        step["hex"] = hex;
        break;
    }
    const FrameCheck bad = CheckStepFrames(steps);

    CHECK(good.ok && good.frames > 0 && good.broken == 0 && !(bad.ok && bad.broken == 0),
          "7. Зіпсований байт hex не проходить п. 1");
}

// ---- 8-15. Вердикт за відповідями термінала (SsiOutcome) ----

static SsiResponse Response(const Json& message) { return SsiCodec::Parse(FromString(message.dump())); }

/// Те, що віддав би SsiLink: придатна відповідь.
static SsiAskResult Answer(const SsiResponse& r) { return { SsiAskStatus::Answer, r }; }
static const SsiAskResult kSilence{ SsiAskStatus::NoAnswer, {} };
static const SsiAskResult kBadResponse{ SsiAskStatus::BadResponse, {} };

/// intent за запитом каси; для скасування rrn вихідної оплати задає сам тест.
static AcquiringIntent IntentOf(const Json& request) {
    AcquiringIntent intent;
    intent.method = request["method"].get<std::string>();
    TrySsiAmountFromWire(request["params"].value("transAmount", ""), intent.amount);
    intent.fields = { { "transactionUid", request["params"]["transactionUid"].get<std::string>() },
                      { "rrn", "" }, { "approvalCode", "" }, { "invoiceNumber", "" },
                      { "merchantId", request["params"]["merchantId"].get<std::string>() } };
    return intent;
}

/// Копія повідомлення з іншими полями: "error" - верхнього рівня, решта - params.
static SsiResponse Changed(Json message, const Json& changes) {
    for (auto it = changes.begin(); it != changes.end(); ++it)
        (it.key() == "error" ? message : message["params"])[it.key()] = it.value();
    return Response(message);
}

static bool NoRequisites(const nlohmann::json& j) {
    return j["invoiceNumber"] == "" && j["rrn"] == "" && j["approvalCode"] == "";
}

static void TestAck(const LiveRun& run) {
    const auto ack = [&](const Json& message) {
        return SsiClassifyAck(Answer(Response(message)));
    };
    const auto rejected = [](const SsiAckVerdict& v, const char* code, const char* deviceCode) {
        return v.ack == SsiAck::Rejected && !v.envelope.ok && v.envelope.code == code
            && v.envelope.deviceCode == deviceCode;
    };
    CHECK(ack(Got(run, "C1", "Purchase")).ack == SsiAck::Accepted, "8. Команду прийнято");
    CHECK(SsiClassifyAck(kSilence).ack == SsiAck::Unknown && SsiClassifyAck(kBadResponse).ack == SsiAck::Unknown,
          "8. Відповіді на команду немає або вона непридатна - доля невідома");
    CHECK(ack(Got(run, "C2", "Purchase", "E22")).ack == SsiAck::Duplicate, "8. E22 - не відмова");
    const SsiAckVerdict tooLarge = SsiClassifyAck({ SsiAskStatus::TooLarge, {} });
    CHECK(tooLarge.ack == SsiAck::Rejected && tooLarge.envelope.code == "BAD_INPUT",
          "8. Запит не вміщується в кадр - не надіслано, BAD_INPUT");
    CHECK(rejected(ack(Got(run, "C3", "Void", "E21")), "TERMINAL_ERROR", "E21"), "8. E21 на скасування - TERMINAL_ERROR");
    CHECK(rejected(ack(Got(run, "B1", "Purchase", "E07")), "BAD_INPUT", "E07"), "8. E07 - BAD_INPUT");
    Json refusal = Got(run, "B1", "Purchase", "E07");
    refusal["errorCode"] = "E19";
    CHECK(rejected(SsiClassifyAck(Answer(Response(refusal))), "BAD_INPUT", "E19"), "8. E19 - BAD_INPUT");
    refusal["errorCode"] = "E06";
    CHECK(rejected(SsiClassifyAck(Answer(Response(refusal))), "DEVICE_BUSY", "E06"), "8. E06 - DEVICE_BUSY");
    // Номер картки чи доріжка в словах термінала: 1С дістає запасний текст (#128), решта слів іде як є.
    refusal["errorCode"] = "E09";
    refusal["errorDescription"] = "Картка 4111 1111 1111 1111";
    refusal["params"]["errorDetails"] = "%B4111111111111111^PETRENKO/IVAN";
    CHECK(SsiClassifyAck(Answer(Response(refusal))).envelope.description == "Термінал не прийняв команду",
          "8. Картка й доріжка у відмові - запасний текст");
    refusal["errorDescription"] = "RRN 402719650123, чек 000139";
    CHECK(SsiClassifyAck(Answer(Response(refusal))).envelope.description == "RRN 402719650123, чек 000139",
          "8. RRN і номер чека у відмові лишаються");
}

static void TestLookup(const LiveRun& run) {
    const AcquiringIntent paid = IntentOf(Sent(run, "C1", "Purchase"));
    const auto look = [&](const AcquiringIntent& intent, const Json& message) {
        return SsiClassifyLookup(intent, Answer(Response(message))).kind;
    };
    CHECK(look(paid, Got(run, "C1", "GetLastResult", LiveRun::kAfter)) == SsiLookup::Own, "9. Свій запис");
    CHECK(look(paid, Got(run, "C1", "GetLastResult")) == SsiLookup::None, "9. Чужий номер з E12 - запису немає");
    CHECK(look(IntentOf(Sent(run, "B2", "Purchase")), Got(run, "B2", "GetResultByUid")) == SsiLookup::Own,
          "9. E21 із нашим номером - свій запис");
    CHECK(look(paid, Got(run, "C12", "GetResultByUid", "E21")) == SsiLookup::None && look(paid, Got(run, "A1", "GetLastResult")) == SsiLookup::None,
          "9. E21 без запису й E20 - запису немає");

    AcquiringIntent noUid = paid;
    noUid.method = "Echo";
    noUid.fields["transactionUid"] = "";
    CHECK(look(paid, Got(run, "C13", "GetLastResult", LiveRun::kAfter)) == SsiLookup::None && look(noUid, Got(run, "C13", "GetLastResult", LiveRun::kAfter)) == SsiLookup::None,
          "9. Запис Echo без номера - ніколи не свій");

    AcquiringIntent otherMethod = paid;
    otherMethod.method = "Void";
    CHECK(look(otherMethod, Got(run, "C1", "GetLastResult", LiveRun::kAfter)) == SsiLookup::UidTaken, "9. Наш номер, інший метод - не свій");

    Json error = Got(run, "C12", "GetResultByUid", "E21");
    error["errorCode"] = "E05";
    const auto unusable = [&](const SsiAskResult& reply, const char* code) {
        const SsiLookupVerdict v = SsiClassifyLookup(paid, reply);
        return v.kind == SsiLookup::Unusable && v.code == code;
    };
    CHECK(unusable(Answer(Response(error)), "E05"), "9. Інший код - ні «є», ні «немає»");
    CHECK(unusable(kBadResponse, "BAD_RESPONSE")
          && unusable(Answer(Response(Got(run, "C1", "Purchase"))), "BAD_RESPONSE"),
          "9. Не розібрано; ні запису, ні коду - BAD_RESPONSE");
    bool ownForm = true;
    for (const char* code : { "OK", "BANK_DECLINED", "E5", "E055", "e05", "E0x" }) {
        Json odd = error;
        odd["errorCode"] = code;
        ownForm = ownForm && unusable(Answer(Response(odd)), "BAD_RESPONSE");
    }
    CHECK(ownForm, "9. Код чужої форми - BAD_RESPONSE, а не наша категорія");
    CHECK(unusable(Answer(Changed(Got(run, "C1", "GetLastResult", LiveRun::kAfter), { { "originalTrnName", nullptr } })), "BAD_RESPONSE")
          && unusable(Answer(Changed(error, { { "transactionUid", paid.fields.at("transactionUid") } })), "E05"),
          "9. Наш номер без методу - не «немає»");
    const Json uidTypes = { { "число", 12 }, { "null", nullptr } };
    for (const auto& type : uidTypes.items())
        CHECK(unusable(Answer(Changed(Got(run, "C1", "GetLastResult", LiveRun::kAfter), { { "transactionUid", type.value() } })),
                       "BAD_RESPONSE"), "9. transactionUid - " + type.key() + ": не «немає»");
    error["errorCode"] = "E06";
    CHECK(SsiClassifyLookup(paid, Answer(Response(error))).kind == SsiLookup::NoAnswer
          && SsiClassifyLookup(paid, kSilence).kind == SsiLookup::NoAnswer, "9. E06 і тиша - без відповіді");
}

static void TestSearch(const LiveRun& run) {
    const AcquiringIntent paid = IntentOf(Sent(run, "C1", "Purchase"));
    const Json ownJson = Got(run, "C1", "GetLastResult", LiveRun::kAfter);
    const SsiAskResult own = Answer(Response(ownJson));
    const SsiAskResult foreign = Answer(Response(Got(run, "C13", "GetLastResult", LiveRun::kAfter)));
    const SsiAskResult absent = Answer(Response(Got(run, "C12", "GetResultByUid", "E21")));
    const SsiAskResult failed = Answer(Changed(ownJson, { { "error", true }, { "transactionResult", "FAILED" }, { "responseCode", "" } }));
    Json errorJson = Got(run, "C12", "GetResultByUid", "E21");
    errorJson["errorCode"] = "E05";
    const SsiAskResult error = Answer(Response(errorJson));

    SsiSearchVerdict v = SsiJudgeSearch(paid, own, own, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Own && v.receiptIsOwn && !v.conflicting, "10. Свій останній запис - чек наш");
    v = SsiJudgeSearch(paid, own, foreign, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Own && v.record && !v.receiptIsOwn, "10. Свій лише за номером - чек чужий");
    CHECK(SsiJudgeSearch(paid, absent, foreign, SsiAck::Accepted).kind == SsiLookup::None, "10. Обидва кажуть «немає»");
    CHECK(SsiJudgeSearch(paid, kSilence, foreign, SsiAck::Accepted).kind == SsiLookup::NoAnswer
          && SsiJudgeSearch(paid, absent, kSilence, SsiAck::Accepted).kind == SsiLookup::NoAnswer,
          "10. Один запит без відповіді - не «не знайдено»");
    v = SsiJudgeSearch(paid, own, kSilence, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::NoAnswer && v.record
          && !SsiJudgeSearch(paid, failed, kSilence, SsiAck::Accepted).record,
          "10. Останній мовчить: про запас лише схвалений запис");
    CHECK(SsiJudgeSearch(paid, kSilence, failed, SsiAck::Accepted).kind == SsiLookup::NoAnswer,
          "10. За номером тиша, останній неуспішний - ще не відмова");
    v = SsiJudgeSearch(paid, kSilence, own, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Own && v.receiptIsOwn, "10. За номером тиша, останній схвалений - результат");
    v = SsiJudgeSearch(paid, absent, error, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Unusable && v.code == "E05", "10. Непридатна відповідь не стає «не знайдено»");
    v = SsiJudgeSearch(paid, error, kBadResponse, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Unusable && v.code == "BAD_RESPONSE", "10. Обидві непридатні - код останньої");
    v = SsiJudgeSearch(paid, own, failed, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Own && v.record && SsiIsSuccess(*v.record) && v.conflicting && !v.receiptIsOwn,
          "10. Схвалений за номером, неуспішний останній - діє схвалений");
    v = SsiJudgeSearch(paid, failed, own, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Own && v.record && SsiIsSuccess(*v.record) && v.conflicting && v.receiptIsOwn,
          "10. Неуспішний за номером, схвалений останній - діє схвалений");

    v = SsiJudgeSearch(paid, error, failed, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Unusable && v.code == "E05" && v.record && v.receiptIsOwn
          && SsiJudgeSearch(paid, error, own, SsiAck::Accepted).kind == SsiLookup::Own,
          "10. За номером непридатна: неуспішний останній чекає, схвалений - ні");
    v = SsiJudgeSearch(paid, failed, error, SsiAck::Accepted);
    CHECK(v.kind == SsiLookup::Unusable && v.code == "E05" && v.record && !v.receiptIsOwn
          && SsiJudgeSearch(paid, own, error, SsiAck::Accepted).kind == SsiLookup::Own,
          "10. Останній непридатний: неуспішний за номером чекає, схвалений - ні");
    const SsiAskResult unclear = Answer(Changed(ownJson, { { "error", true }, { "transactionResult", "FAILED" } }));
    const auto isUnclear = [&](const SsiSearchVerdict& s) {
        return s.kind == SsiLookup::Own && s.record && s.record->params["responseCode"] == "00" && !SsiIsSuccess(*s.record);
    };
    CHECK(isUnclear(SsiJudgeSearch(paid, unclear, failed, SsiAck::Accepted)),
          "10. Суперечливий за номером, відмова останньою - діє суперечливий");
    CHECK(isUnclear(SsiJudgeSearch(paid, failed, unclear, SsiAck::Accepted)),
          "10. Відмова за номером, суперечливий останній - діє суперечливий");

    AcquiringIntent cancel = paid;
    cancel.method = "Void";
    CHECK(SsiJudgeSearch(cancel, own, foreign, SsiAck::Duplicate).kind == SsiLookup::UidTaken
          && SsiJudgeSearch(cancel, own, foreign, SsiAck::Unknown).kind == SsiLookup::None,
          "10. Номер іншої операції - лише за доведеного E22");
}

/// Категорія однакова в синхронному результаті й у розв'язці долі; UNKNOWN_OUTCOME - «доля невідома» з фактами.
static bool HasCategory(const AcquiringIntent& intent, const SsiResponse& r, const std::string& code,
                        const std::string& deviceCode, SsiAck ack = SsiAck::Accepted) {
    const AcquiringOutcome o = SsiOutcomeOf(intent, r, ack, "чек");
    const AcquiringResolution s = SsiResolutionOf(intent, r, ack);
    const bool approved = code == "OK";
    const bool same = r.valid && s.factsCode == code && s.facts["approved"] == approved
        && s.facts["partial"] == (SsiIsSuccess(r) && !approved) && (SsiIsSuccess(r) || NoRequisites(s.facts));
    if (code == "UNKNOWN_OUTCOME")
        return same && !o.known && o.reason.empty() && o.resolution && o.resolution->factsCode == code
            && o.resolution->facts == s.facts && !o.description.empty();
    // Розв'язка відомого результату - рівно там, де гроші рухались або могли рухатись.
    const bool matters = o.envelope.ok || o.envelope.payload.contains("protocolViolation");
    if (o.resolution.has_value() != matters || (matters && o.resolution->facts != s.facts)) return false;
    return same && o.known && o.envelope.code == code && o.envelope.deviceCode == deviceCode
        && o.envelope.ok == (approved || code == "PARTIAL_APPROVED")
        && (o.envelope.ok || NoRequisites(o.envelope.payload));
}

static void TestResultCategories(const LiveRun& run) {
    const Json okJson = Got(run, "C1", "GetLastResult", LiveRun::kAfter);
    const AcquiringIntent paid = IntentOf(Sent(run, "C1", "Purchase"));
    AcquiringIntent cancel = IntentOf(Sent(run, "C3", "Void"));
    cancel.fields["rrn"] = Text(Got(run, "C1", "GetLastResult", LiveRun::kAfter), "rrn");   // RRN вихідної оплати
    const Json cancelJson = Got(run, "C3", "GetLastResult", LiveRun::kAfter);

    CHECK(HasCategory(paid, Response(okJson), "OK", "00"), "11. purchase_ok - OK");
    CHECK(HasCategory(cancel, Response(cancelJson), "OK", "00"), "11. void_ok - OK");
    CHECK(HasCategory(IntentOf(Sent(run, "Refund", "Refund")),
                      Response(Got(run, "Refund", "GetLastResult", LiveRun::kAfter)), "OK", "00"), "11. refund_by_auth_ok - OK");
    CHECK(HasCategory(IntentOf(Sent(run, "C2", "Purchase")),
                      Response(Got(run, "C2", "GetLastResult", LiveRun::kAfter)), "OK", "E22", SsiAck::Duplicate), "11. duplicate_uid - OK після E22");
    CHECK(HasCategory(IntentOf(Sent(run, "B2", "Purchase")),
                      Response(Got(run, "B2", "GetResultByUid")), "TERMINAL_ERROR", "E21"),
          "11. card_timeout - TERMINAL_ERROR, чужого чека немає");
    CHECK(HasCategory(IntentOf(Sent(run, "B3", "Purchase")),
                      Response(Got(run, "B3", "GetLastResult", LiveRun::kAfter)), "CANCELLED_ON_TERMINAL", "E12"), "11. interrupt - CANCELLED_ON_TERMINAL");
    CHECK(HasCategory(IntentOf(Sent(run, "C10", "Purchase")),
                      Response(Got(run, "C10", "GetLastResult", LiveRun::kAfter)), "TERMINAL_ERROR", "E10"), "11. no_internet - TERMINAL_ERROR");

    const nlohmann::json ok = SsiOutcomeOf(paid, Response(okJson), SsiAck::Accepted, "чек").envelope.payload;
    const auto value = [&](const char* key) { return Text(okJson, key); };
    CHECK(ok == nlohmann::json({ { "amount", "1.00" }, { "rrn", value("rrn") }, { "approvalCode", value("authCode") },
                                 { "invoiceNumber", value("invoiceNum") }, { "responseCode", "00" }, { "operation", "Purchase" },
                                 { "transactionUid", value("transactionUid") }, { "pan", value("pan") },
                                 { "receiptText", "чек" } }), "11. Конверт успіху");
    CHECK(SsiResolutionOf(paid, Response(okJson), SsiAck::Accepted).facts
          == nlohmann::json({ { "amount", "1.00" }, { "rrn", value("rrn") }, { "approvalCode", value("authCode") },
                              { "invoiceNumber", value("invoiceNum") }, { "date", value("date") }, { "time", value("time") },
                              { "responseCode", "00" }, { "transactionResult", "APPROVED_ONLINE" }, { "approved", true },
                              { "partial", false }, { "operation", "Purchase" }, { "transactionUid", value("transactionUid") },
                              { "merchant", value("merchantId") }, { "pan", value("pan") } }), "11. facts успіху");

    // Рядки §5.3.7, яких у записі немає, - на зміненій копії.
    struct Row { const char* name; Json changes; const char* code; const char* deviceCode; SsiAck ack = SsiAck::Accepted; };
    const Row rows[] = {
        { "сума менша", { { "transAmount", "50" } }, "PARTIAL_APPROVED", "00" },
        { "сума менша після E22", { { "transAmount", "50" } }, "UNKNOWN_OUTCOME", "", SsiAck::Duplicate },
        { "сума менша, команду не підтверджено", { { "transAmount", "50" } }, "UNKNOWN_OUTCOME", "", SsiAck::Unknown },
        { "повна сума, команду не підтверджено", Json::object(), "OK", "00", SsiAck::Unknown },
        { "сума більша", { { "transAmount", "200" } }, "PARTIAL_APPROVED", "00" },
        { "сума цілим числом", { { "transAmount", 100 } }, "OK", "00" },
        { "сума дробовим числом", { { "transAmount", 100.0 } }, "PARTIAL_APPROVED", "00" },
        { "error:true з APPROVED", { { "error", true } }, "UNKNOWN_OUTCOME", "" },
        { "APPROVED з кодом 10", { { "responseCode", "10" } }, "UNKNOWN_OUTCOME", "" },
        { "APPROVED з кодом null", { { "responseCode", nullptr } }, "UNKNOWN_OUTCOME", "" },
        { "APPROVED_PARTIAL з кодом 00", { { "transactionResult", "APPROVED_PARTIAL" } }, "UNKNOWN_OUTCOME", "" },
        { "дефіс і код 0000", { { "transactionResult", "APPROVED-ONLINE" }, { "responseCode", "0000" } }, "OK", "0000" },
        { "APPROVED_OFFLINE", { { "transactionResult", "APPROVED_OFFLINE" } }, "OK", "00" },
        { "APPROVED", { { "transactionResult", "APPROVED" } }, "OK", "00" },
        { "FAILED з кодом 00", { { "error", true }, { "transactionResult", "FAILED" } }, "UNKNOWN_OUTCOME", "" },
        { "CANCELLED з кодом 00", { { "error", true }, { "transactionResult", "CANCELLED" } }, "UNKNOWN_OUTCOME", "" },
        { "CANCELLED_BEFORE_START", { { "error", true }, { "transactionResult", "CANCELLED_BEFORE_START" }, { "responseCode", "" } },
          "CANCELLED_ON_TERMINAL", "" },
        { "код числом 0", { { "responseCode", 0 } }, "OK", "0" },
        { "відмова банку", { { "error", true }, { "transactionResult", "DECLINED_ONLINE" }, { "responseCode", "05" } },
          "BANK_DECLINED", "05" },
        { "відмова банку з error:false", { { "transactionResult", "DECLINED_ONLINE" }, { "responseCode", "05" } },
          "BANK_DECLINED", "05" },
        { "DECLINED_ONLINE з кодом 00 (тест 21)", { { "transactionResult", "DECLINED_ONLINE" } }, "UNKNOWN_OUTCOME", "" },
        { "результат об'єктом", { { "transactionResult", Json::object() } }, "UNKNOWN_OUTCOME", "" },
    };
    for (const Row& row : rows)
        CHECK(HasCategory(paid, Changed(okJson, row.changes), row.code, row.deviceCode, row.ack),
              std::string("11. ") + row.name + " - " + row.code);

    CHECK(HasCategory(cancel, Changed(cancelJson, { { "rrn", "900000000009" } }), "UNKNOWN_OUTCOME", ""),
          "11. Скасування з іншим RRN - UNKNOWN_OUTCOME, partial");

    const nlohmann::json part = SsiOutcomeOf(paid, Changed(okJson, { { "transAmount", "50" } }), SsiAck::Accepted, "").envelope.payload;
    CHECK(part["amount"] == "0.50" && part["invoiceNumber"] == value("invoiceNum"), "11. Конверт PARTIAL_APPROVED");
    for (const bool error : { false, true }) {
        const SsiResponse declined = Changed(okJson, { { "error", error }, { "transactionResult", "DECLINED_ONLINE" },
                                                       { "responseCode", "05" } });
        CHECK(SsiOutcomeOf(paid, declined, SsiAck::Accepted, "").envelope.payload.contains("protocolViolation") == !error
              && SsiResolutionOf(paid, declined, SsiAck::Accepted).facts.contains("protocolViolation") == !error,
              std::string("11. protocolViolation у конверті й facts: error:") + (error ? "true - немає" : "false - є"));
    }
}

/// Порт із готовою відповіддю: вердикт іде крізь клас операції, як у драйвері.
struct JudgePort : IAcquiringPort {
    std::optional<AcquiringOutcome> answer;   ///< порожньо - обрив, запис знайдено пізніше
    AcquiringResolution             found;
    std::string TargetKey() override { return "ціль"; }
    AcquiringOutcome Perform(AcquiringIntent&, AcquiringContext& ctx) override {
        ctx.OnWire();
        return answer ? *answer : AcquiringOutcome::Unknown("DISCONNECTED");
    }
    std::optional<AcquiringResolution> TryResolve(const AcquiringQuery&, const AcquiringContext&) override { return found; }
    AcquiringJudgement Judge(const AcquiringEvidence& evidence) override { return SsiJudgementOf(evidence); }
};

/// Вердикт відповіді на команду; без відповіді - запису, знайденого після обриву.
static AcquiringJudgement Judged(const AcquiringIntent& intent, std::optional<AcquiringOutcome> answer,
                                 const AcquiringResolution& found = {}) {
    JudgePort port;
    port.answer = std::move(answer);
    port.found = found;
    AcquiringOperation op(port);
    const AcquiringReply reply = op.Run(intent);
    if (port.answer) return reply.judgement;
    CHECK(reply.judgement.verdict == AcquiringVerdict::Pending && !reply.judgement.amount
          && !reply.judgement.description.empty(), "13. Вердикт: доля невідома - pending");
    return op.InquireOf(reply.generation).value_or(AcquiringReply{}).judgement;
}

static bool NoFields(const AcquiringJudgement& j) {
    for (const std::string* s : { &j.rrn, &j.invoiceNumber, &j.approvalCode, &j.pan, &j.dateTime, &j.terminalId,
                                  &j.merchantId, &j.receiptText, &j.reference.rrn, &j.reference.approvalCode,
                                  &j.reference.invoiceNumber, &j.reference.terminalId })
        if (!s->empty()) return false;
    return !j.amount && !j.reference.amount;
}

/// Таблиці §5.1.2 і §5.1.3 спеки стандарту для SSI.
static void TestJudgement(const LiveRun& run) {
    constexpr auto Approved = AcquiringVerdict::Approved;
    constexpr auto Rejected = AcquiringVerdict::Rejected;
    constexpr auto Review = AcquiringVerdict::Review;
    struct Command { AcquiringIntent intent; Json record; std::string dateTime; };
    // Очікувана дата - із запису (дд/мм/рррр), власним розбором тесту.
    const auto command = [](const Json& request, const Json& record) {
        const std::string date = Text(record, "date");
        return Command{ IntentOf(request), record, date.substr(6, 4) + "-" + date.substr(3, 2) + "-" + date.substr(0, 2) + "T" + Text(record, "time") };
    };
    const Command sale = command(Sent(run, "C1", "Purchase"), Got(run, "C1", "GetLastResult", LiveRun::kAfter));
    const Command refund = command(Sent(run, "Refund", "Refund"), Got(run, "Refund", "GetLastResult", LiveRun::kAfter));
    Command cancel = command(Sent(run, "C3", "Void"), Got(run, "C3", "GetLastResult", LiveRun::kAfter));
    cancel.intent.fields["rrn"] = Text(Got(run, "C1", "GetLastResult", LiveRun::kAfter), "rrn");   // RRN вихідної оплати

    const Json less{ { "transAmount", "50" } }, more{ { "transAmount", "200" } };
    const Json declined{ { "transactionResult", "DECLINED_ONLINE" }, { "responseCode", "05" } };
    Json refused = declined;
    refused["error"] = true;
    const Json stopped{ { "error", true }, { "transactionResult", "CANCELLED" }, { "responseCode", "" } };
    const Json failed{ { "error", true }, { "transactionResult", "FAILED" }, { "responseCode", "" },
                       { "errorDetails", "Картку не прикладено" } };
    const Json noAmount = [&] { Json r = sale.record; r["params"].erase("transAmount"); return r; }();

    enum Path { Answer, After };   // відповідь на команду чи запис після обриву
    struct Row {
        const char* name; const Command& command; Path path; SsiAck ack; Json changes;
        AcquiringVerdict verdict; long long amount; const char* text;   // amount 0 - поля й reference порожні
        bool confirmed = false; const char* amountText = "";
    };
    constexpr long long kNoAmount = -1;   // поля заповнено, сума - null
    const SsiAck ok = SsiAck::Accepted, e22 = SsiAck::Duplicate, lost = SsiAck::Unknown;
    const Row rows[] = {
        { "оплата", sale, Answer, ok, Json::object(), Approved, 100, "Оплату схвалено" },
        { "повернення", refund, Answer, ok, Json::object(), Approved, 100, "Повернення проведено" },
        { "скасування", cancel, Answer, ok, Json::object(), Approved, 100, "Оплату скасовано" },
        { "суму не названо", sale, Answer, ok, { { "transAmount", "" } }, Review, kNoAmount, "суму термінал не назвав", true },
        { "сума null", sale, Answer, ok, { { "transAmount", nullptr } }, Review, kNoAmount, "суму термінал не назвав", true },
        { "сума - пробіли", refund, Answer, ok, { { "transAmount", "  " } }, Review, kNoAmount, "суму термінал не назвав", true },
        { "суму не названо після E22", sale, Answer, e22, { { "transAmount", "" } }, Review, 0, "суму термінал не назвав" },
        { "суму не названо, команду не підтверджено", sale, Answer, lost, { { "transAmount", "" } }, Review, 0, "суму термінал не назвав" },
        { "сума менша", sale, Answer, ok, less, Review, 50, "0.50 грн замість 1.00", true },
        { "сума більша", sale, Answer, ok, more, Review, 200, "2.00 грн замість 1.00", true },
        { "повернення, сума більша", refund, Answer, ok, more, Review, 200, "2.00 грн замість 1.00", true },
        { "сума менша після E22", sale, Answer, e22, less, Review, 0, "0.50 грн замість 1.00" },
        { "сума більша після E22", sale, Answer, e22, more, Review, 0, "2.00 грн замість 1.00" },
        { "сума більша, команду не підтверджено", sale, Answer, lost, more, Review, 0, "2.00 грн замість 1.00" },
        { "сума цілим числом", sale, Answer, ok, { { "transAmount", 100 } }, Approved, 100, "Оплату схвалено" },
        { "інша сума цілим числом", sale, Answer, ok, { { "transAmount", 900 } }, Review, 900, "9.00 грн замість 1.00", true },
        { "сума дробовим числом", sale, Answer, ok, { { "transAmount", 100.5 } }, Review, kNoAmount, "не розпізнано («100.5»)", true, "100.5" },
        { "сума від'ємним числом", sale, Answer, ok, { { "transAmount", -100 } }, Review, kNoAmount, "не розпізнано («-100»)", true, "-100" },
        { "сума нуль", sale, Answer, ok, { { "transAmount", "0" } }, Review, kNoAmount, "не розпізнано («0»)", true, "0" },
        { "сума сміттям після E22", sale, Answer, e22, { { "transAmount", "1,00" } }, Review, 0, "не розпізнано («1,00»)" },
        { "сума сміттям, команду не підтверджено", sale, Answer, lost, { { "transAmount", "1,00" } }, Review, 0, "не розпізнано («1,00»)" },
        { "відмова банку", sale, Answer, ok, refused, Rejected, 0, "Банк відхилив операцію" },
        { "protocolViolation", sale, Answer, ok, declined, Review, 0, "код 05" },
        { "суперечливий запис", sale, Answer, ok, { { "error", true } }, Review, 0, "суперечливий" },
        { "скасовано інший RRN", cancel, Answer, ok, { { "rrn", "900000000009" } }, Review, 0, "іншим RRN" },

        { "після обриву, схвалено", sale, After, lost, Json::object(), Approved, 100, "Оплату схвалено" },
        { "після обриву, відмова банку", sale, After, ok, refused, Rejected, 0, "Банк відхилив операцію" },
        { "після обриву, скасовано на терміналі", sale, After, ok, stopped, Rejected, 0, "скасовано на терміналі" },
        { "після обриву, помилка термінала", sale, After, ok, failed, Rejected, 0, "Картку не прикладено" },
        { "після обриву, protocolViolation", sale, After, ok, declined, Review, 0, "код 05" },
        { "після обриву, суму не названо", sale, After, ok, { { "transAmount", "" } }, Review, kNoAmount, "суму термінал не назвав" },
        { "після обриву, суму не названо, без підтвердження", sale, After, lost, { { "transAmount", "" } }, Review, 0,
          "суму термінал не назвав" },
        { "після обриву, сума менша", sale, After, ok, less, Review, 50, "0.50 грн замість 1.00" },
        { "після обриву, сума більша", sale, After, ok, more, Review, 200, "2.00 грн замість 1.00" },
        { "після обриву, сума менша без підтвердження", sale, After, lost, less, Review, 0, "0.50 грн замість 1.00" },
        { "після обриву, сума сміттям", sale, After, ok, { { "transAmount", "1,00" } }, Review, kNoAmount, "не розпізнано («1,00»)", false, "1,00" },
        { "після обриву, скасовано інший RRN", cancel, After, ok, { { "rrn", "900000000009" } }, Review, 0, "іншим RRN" },
        { "після обриву, суперечливий запис", sale, After, ok, { { "error", true } }, Review, 0, "суперечливий" },
    };
    for (const Row& row : rows) {
        const AcquiringIntent& intent = row.command.intent;
        const SsiResponse record = Changed(row.command.record, row.changes);
        const AcquiringJudgement j = row.path == Answer
            ? Judged(intent, SsiOutcomeOf(intent, record, row.ack, "чек"))
            : Judged(intent, std::nullopt, SsiResolutionOf(intent, record, row.ack));
        const Json& p = row.command.record["params"];
        const bool isSale = intent.method == "Purchase";
        const bool fields = row.amount == 0 ? NoFields(j)
            : (row.amount == kNoAmount ? !j.amount : j.amount == row.amount) && j.rrn == p["rrn"] && j.invoiceNumber == p["invoiceNum"]
                && j.approvalCode == p["authCode"] && j.pan == p["pan"] && j.dateTime == row.command.dateTime
                && j.terminalId == p["terminalId"] && j.merchantId == p["merchantId"]
                && j.receiptText == (row.path == Answer ? "чек" : "")
                && j.reference.rrn == (isSale ? j.rrn : "") && j.reference.approvalCode == (isSale ? j.approvalCode : "")
                && j.reference.invoiceNumber == (isSale ? j.invoiceNumber : "")
                && j.reference.terminalId == (isSale ? j.terminalId : "")
                && j.reference.amount == (isSale ? j.amount : std::nullopt);
        const std::string& time = row.command.dateTime;
        const bool named = row.verdict != Approved || j.description.find(": 1.00 грн, чек " + j.invoiceNumber + ", "
            + time.substr(0, 10) + " " + time.substr(11)) != std::string::npos;
        const bool advised = j.description.find("перевірте") != std::string::npos || j.description.find("повторю") != std::string::npos;
        CHECK(j.verdict == row.verdict && fields && named && j.otherAmountConfirmed == row.confirmed
              && j.amountText == row.amountText && j.description.find(row.text) != std::string::npos
              && !advised && j.description.find("лише") == std::string::npos
              && (intent.method == "Void" || j.requested == 100), std::string("13. Вердикт: ") + row.name + ": " + j.description);
    }

    AcquiringResolution unknownCode = SsiResolutionOf(sale.intent, Response(sale.record), ok);
    unknownCode.factsCode = "NEW_CODE";
    ResultEnvelope unknownAnswer = ResultEnvelope::Ok();
    unknownAnswer.code = "NEW_CODE";
    const struct { const char* name; AcquiringJudgement j; const char* text; } unclear[] = {
        { "NOT_FOUND", Judged(sale.intent, std::nullopt, SsiNotFoundResolution()), "не знає операції" },
        { "код термінала", Judged(sale.intent, std::nullopt, SsiCodeResolution("E05")), "E05" },
        { "незнайомий код після обриву", Judged(sale.intent, std::nullopt, unknownCode), "суперечливий" },
        { "незнайомий код у відповіді", Judged(sale.intent, AcquiringOutcome::Known(unknownAnswer)), "суперечливий" } };
    for (const auto& u : unclear)
        CHECK(u.j.verdict == Review && NoFields(u.j) && !u.j.otherAmountConfirmed
              && u.j.description.find(u.text) != std::string::npos
              && u.j.description.find(kAcquiringUnproven) != std::string::npos, std::string("13. Вердикт: ") + u.name + " - review");

    // Повторне скасування того самого чека термінал відхиляє одразу.
    const SsiAckVerdict again = SsiClassifyAck(::Answer(Response(Got(run, "C3", "Void", "E21"))));
    const AcquiringJudgement twice = Judged(cancel.intent, AcquiringOutcome::Refused(again.envelope));
    CHECK(twice.verdict == Rejected && NoFields(twice)
          && twice.description == "Номер чеку не знайдено (можливо, цей чек скасували раніше)"
          && twice.diagnostic == nlohmann::json({ { "code", "TERMINAL_ERROR" }, { "deviceCode", "E21" } }),
          "13. Вердикт: повторне скасування чека - rejected, текст про попереднє скасування");

    // Єдині поля, яких придатний запис не показує.
    const AcquiringJudgement odd = Judged(sale.intent, SsiOutcomeOf(sale.intent, Changed(noAmount,
        { { "pan", "4000001234560002" }, { "rrn", std::string(101, '1') }, { "invoiceNum", "12345678901" },
          { "date", "31.02.2026" } }), ok, ""));
    CHECK(odd.verdict == Review && !odd.amount && odd.pan == "400000******0002" && odd.rrn.empty()
          && odd.invoiceNumber.empty() && odd.dateTime.empty() && odd.approvalCode == Text(sale.record, "authCode")
          && odd.reference.approvalCode.empty(), "13. Єдині поля: маска, задовгі реквізити, неможлива дата, суми немає");
    const struct { const char* pan; const char* masked; } pans[] = {
        { "400000******0001", "400000******0001" }, { "40000012****0001", "400000******0001" },
        { "4000 0012 3456 0002", "4000 00** **** 0002" }, { "12345678", "****5678" }, { "*", "*" } };
    for (const auto& p : pans) CHECK(AcquiringMaskPan(p.pan) == p.masked, std::string("13. Маска картки: ") + p.pan);
    CHECK(AcquiringDateTime("18.12.2026", "16:31:02") == "2026-12-18T16:31:02"
          && AcquiringDateTime("29/02/2028", "23:59:59") == "2028-02-29T23:59:59"
          && AcquiringDateTime("18/12.2026", "16:31:02").empty() && AcquiringDateTime("18/12/2026", "24:00:00").empty(),
          "13. Дата й час: дві форми, межі");
}

static void TestTotals(const LiveRun& run) {
    const Json report = Got(run, "C14", "GetLastReport");
    CHECK(SsiReportTotalsText(report["params"]) ==
          "Оплати: 7, 7.00 грн\nПовернення: 1, 1.00 грн\nСкасування: 6, 6.00 грн\n"
          "Видача готівки: 0, 0.00 грн\nПлатежі: 0, 0.00 грн\nЗавершення авторизації: 0, 0.00 грн",
          "14. Підсумки x_report");
    CHECK(SsiReportTotalsText({ { "totalSaleCount", 7 }, { "totalVoidAmount", "600" }, { "totalNew", "1" } })
          == "Скасування: 6.00 грн", "14. Невідомі й чужого типу ключі пропущено");
}

// 30000 рівнів у межах кадру: без обмеження глибини рекурсивна копія params переповнює стек.
static void TestDeepNesting() {
    const std::string deep = R"({"method":"GetStatus","error":false,"params":{"a":)"
        + std::string(30000, '[') + std::string(30000, ']') + "}}";
    CHECK(deep.size() <= SsiFramer::kMaxDataBytes && !SsiCodec::Parse(FromString(deep)).valid,
          "16. JSON із 30000 рівнів вкладення - valid=false, процес живий");

    // Дужки всередині рядка (і після екранованої лапки в ньому) - не вкладення.
    const std::string brackets = R"({"method":"GetStatus","error":false,"params":{"a":"\"[)"
        + std::string(100, '[') + R"("}})";
    const SsiResponse r = SsiCodec::Parse(FromString(brackets));
    CHECK(r.valid && r.params.value("a", "").size() == 102, "16. Дужки всередині рядка JSON - не вкладення");
}

// ---------------------------------------------------------------------------
// Зв'язок SsiLink (спека §5.3.1, §5.3.2)
// ---------------------------------------------------------------------------

// Дефолти SsiLinkTimings, усі вдесятеро менші.
static const SsiLinkTimings kFast{ 300, 2000, 25, 2000 };
static const char* const kHost = "127.0.0.1";

template <class F>
static bool WaitFor(F&& done) {
    for (int i = 0; i < 300; ++i) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return done();
}

// Власний loopback-слухач, по одному з'єднанню за раз: пам'ятає, чим скінчилось кожне -
// звичайним закриттям (0) чи помилкою recv (код WSA). Нічого не відповідає.
class Listener {
public:
    explicit Listener(bool closeOnAccept = false) : closeOnAccept_(closeOnAccept) {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
        socket_ = Bind(port_);
        listen(socket_, SOMAXCONN);
        thread_ = std::thread([this] { Run(); });
    }
    ~Listener() {
        stop_ = true;
        thread_.join();
        closesocket(socket_);
        WSACleanup();
    }
    int Port() const { return port_; }
    int Accepted() const { return accepted_; }

    /// Чим скінчилось з'єднання номер index (з нуля); -1 - за 3 с не скінчилось.
    int EndOf(std::size_t index) {
        int end = -1;
        WaitFor([&] {
            std::lock_guard<std::mutex> lock(mutex_);
            if (index >= ends_.size()) return false;
            end = ends_[index];
            return true;
        });
        return end;
    }

private:
    static SOCKET Bind(int& port) {
        const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        int size = sizeof(address);
        getsockname(s, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        return s;
    }

    static bool Readable(SOCKET s) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval wait{ 0, 10000 };
        return select(0, &set, nullptr, nullptr, &wait) > 0;
    }

    void Run() {
        while (!stop_) {
            if (!Readable(socket_)) continue;
            const SOCKET client = accept(socket_, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            ++accepted_;
            while (!closeOnAccept_ && !stop_) {
                if (!Readable(client)) continue;
                char buffer[512];
                const int n = recv(client, buffer, sizeof(buffer), 0);
                if (n > 0) continue;
                const int end = n == 0 ? 0 : WSAGetLastError();
                std::lock_guard<std::mutex> lock(mutex_);
                ends_.push_back(end);
                break;
            }
            closesocket(client);
        }
    }

    const bool closeOnAccept_;
    SOCKET socket_ = INVALID_SOCKET;
    int port_ = 0;
    std::atomic<bool> stop_{ false };
    std::atomic<int> accepted_{ 0 };
    std::mutex mutex_;
    std::vector<int> ends_;
    std::thread thread_;
};

static int ProcessThreads() {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    int count = 0;
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
        if (entry.th32OwnerProcessID == GetCurrentProcessId()) ++count;
    CloseHandle(snapshot);
    return count;
}

static void TestLinkThreads() {
    Listener server;
    Listener closing(/*closeOnAccept=*/true);
    const DeadPort dead;
    SsiLink link(kFast);

    // n перевідкриттів, n невдалих відкриттів і n закриттів з боку слухача.
    struct Misses { int opens = 0, dead = 0, drops = 0; };   // що пішло не так, по фазах
    const auto cycle = [&](int n) {
        Misses misses;
        for (int i = 0; i < n; ++i)
            if (!link.Open(kHost, server.Port())) ++misses.opens;
        for (int i = 0; i < n; ++i)
            if (link.Open(kHost, dead.Port())) ++misses.dead;
        link.Open(kHost, closing.Port());
        for (int i = 0; i < n; ++i) {
            if (!WaitFor([&] { return !link.IsChannelOpen(); })) ++misses.drops;
            link.EnsureSession();   // нову сесію слухач теж одразу закриває, тож результат не певний
        }
        link.Close();
        return misses;
    };
    const auto check = [](const Misses& m, int n, const std::string& what) {
        const auto of = [n](int k) { return std::to_string(k) + " з " + std::to_string(n); };
        CHECK(!m.opens, "17. " + what + ": відкриття вдаються (невдалих " + of(m.opens) + ")");
        CHECK(!m.dead, "17. " + what + ": мертвий порт не відповідає (вдалих відкриттів " + of(m.dead) + ")");
        CHECK(!m.drops, "17. " + what + ": закриття слухачем помічено (пропущено " + of(m.drops) + ")");
    };

    const Misses warm = cycle(1);   // перший цикл піднімає службові потоки ОС
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const int before = ProcessThreads();
    const Misses ran = cycle(20);
    const bool back = WaitFor([&] { return ProcessThreads() <= before; });
    check(warm, 1, "Прогрів");
    check(ran, 20, "Цикли");
    CHECK(closing.Accepted() >= 22, "17. Слухач, що закриває, прийняв щонайменше 22 з'єднання (прийняв " +
                                    std::to_string(closing.Accepted()) + ")");
    CHECK(back, "17. Потоків стільки ж, скільки до циклів: було " + std::to_string(before) +
                ", стало " + std::to_string(ProcessThreads()));
}

static void TestLinkReset() {
    Listener server;
    SsiLink link(kFast);
    const bool opened = link.Open(kHost, server.Port());
    const SsiAskResult r = link.Ask("GetStatus", nullptr, 300);
    CHECK(opened && r.status == SsiAskStatus::NoAnswer && !r.response.valid && !link.LastAnswered()
              && !link.IsChannelOpen(), "18. Мовчання - немає відповіді, канал закрито");
    CHECK(server.EndOf(0) == WSAECONNRESET, "18. Після запиту без відповіді слухач бачить скидання");

    const bool again = link.Open(kHost, server.Port());
    link.Close();
    CHECK(again && server.EndOf(1) == 0, "18. Контроль: звичайне закриття - не скидання");
}

static void TestLinkReconnect() {
    SsiTerminalEmulator emulator;
    SsiLink link(kFast);
    const bool opened = emulator.Start() && link.Open(kHost, emulator.Port());
    const auto answered = [&] { return link.Ask("GetStatus").status == SsiAskStatus::Answer; };

    const bool first = answered();
    const bool second = answered();
    CHECK(opened && first && second && emulator.Connections() == 1,
          "19. Без простою запити йдуть тим самим з'єднанням");
    std::this_thread::sleep_for(std::chrono::milliseconds(kFast.idleMs * 5 / 4));
    const bool afterIdle = answered();
    CHECK(afterIdle && emulator.Connections() == 2, "19. Простій понад межу - наступний запит новим з'єднанням");

    emulator.SilenceNext("GetStatus");
    const SsiAskResult silent = link.Ask("GetStatus", nullptr, 300);
    CHECK(silent.status == SsiAskStatus::NoAnswer && !link.LastAnswered() && emulator.Connections() == 2,
          "20. Замовчаний запит - немає відповіді");
    const bool next = answered();
    CHECK(next && link.LastAnswered() && emulator.Connections() == 3,
          "20. Наступний запит - новим з'єднанням і дістає відповідь");
}

/// Журнал на час одного сценарію: він один на процес, тож сценарії з ним ідуть до фонових.
struct ScenarioJournal {
    const unsigned object = Journal::NewObject();
    std::filesystem::path path;

    ScenarioJournal(const char* name, Journal::Level level, Journal::Params params = {})
        : path(std::filesystem::temp_directory_path()
               / ("ecr_ssijson_selftest_" + std::string(name) + "_" + std::to_string(GetCurrentProcessId()) + ".log")) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        Journal::SetParams(std::move(params));
        CHECK(Journal::Enable(object, level, path.wstring()), std::string("Журнал відкрито: ") + name);
    }
    ~ScenarioJournal() {
        Journal::Disable(object);
        Journal::SetParams({});
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    /// Події обміну свого об'єкта за порядком у файлі.
    std::vector<Json> Exchange() const {
        std::vector<Json> events;
        std::ifstream file(path, std::ios::binary);
        for (std::string line; std::getline(file, line);) {
            Json event = Json::parse(line, nullptr, false);
            const std::string ev = event.is_object() ? event.value("ev", "") : "";
            if ((ev == "connect" || ev == "tx" || ev == "rx" || ev == "close") && event.value("obj", 0u) == object)
                events.push_back(std::move(event));
        }
        return events;
    }
};

/// Згортання опитувань: рядки разом із same дають кожне опитування, зміну стану, опитування без відповіді й першу
/// відповідь після перепідключення видно.
static void TestPollFolding() {
    SsiTerminalEmulator emulator;
    emulator.SetStepMs(60000, 60000);   // стан S02 тримається до кінця сценарію
    const ScenarioJournal journal("polls", Journal::Level::Info);
    SsiLinkTimings timings = kFast;
    timings.pauseMs = 100;              // відповідь дійде до журналу раніше за наступний запит
    SsiLink link(timings, journal.object);
    SsiLink cashier(timings);           // інша каса: її обмін у журналі нічий
    const auto poll = [&](int times) {
        bool answered = true;
        for (int i = 0; i < times; ++i) answered = link.Ask("GetStatus").status == SsiAskStatus::Answer && answered;
        return answered;
    };

    bool ran = emulator.Start() && link.Open(kHost, emulator.Port()) && cashier.Open(kHost, emulator.Port()) && poll(4);
    cashier.Ask("Purchase", { { "transAmount", "100" }, { "transCurrency", "980" }, { "merchantId", "MERCHANT0000001" },
                              { "transactionUid", "folding" } });
    ran = ran && emulator.Status() == "S02" && poll(3);
    emulator.SilenceNext("GetStatus");
    ran = ran && link.Ask("GetStatus", nullptr, 400).status == SsiAskStatus::NoAnswer && poll(2);
    for (const char* unknown : { "Q7", "Q8", "Q7" }) {   // таблиця таких кодів не знає: у журналі вони однакові
        emulator.SetError("GetStatus", unknown);
        ran = ran && poll(1);
    }
    link.Close();
    link.FlushExchange();

    std::string seen;
    for (const Json& event : journal.Exchange()) {
        const std::string ev = event["ev"];
        seen += ev;
        if (ev == "rx") seen += ":" + (event["state"] == "frame" ? event["json"].value("status", "?") : event["state"].get<std::string>());
        if (event.contains("same")) seen += "/" + event["same"].dump();
        seen += " ";
    }
    CHECK(ran && emulator.Count("GetStatus") == 13, "Згортання: хід опитувань");
    CHECK(seen == "connect tx rx:S00 tx rx:S02/3 tx rx:S02/1 tx rx:timeout close "
                  "connect tx rx:S02 tx rx:?/1 tx rx:? tx rx:? close ", "Згортання: у файлі " + seen);
}

// ---------------------------------------------------------------------------
// Хід операції EcrSsiJsonDriver проти емулятора. «О<N>» - номер тесту в §5.3.8 спеки.
// ---------------------------------------------------------------------------

using Outcome = SsiTerminalEmulator::Outcome;
using Clock = std::chrono::steady_clock;

/// Робочі числа, усі в k разів менші.
static EcrSsiTimings Scaled(int k) {
    EcrSsiTimings t;
    for (int* ms : { &t.link.connectMs, &t.link.replyMs, &t.link.pauseMs, &t.link.idleMs, &t.operationMs, &t.offlineMs,
                     &t.maturityMs, &t.unusableMs, &t.firstPollMs, &t.pollMs, &t.reconnectMs, &t.inquireMs, &t.reportMs })
        *ms /= k;
    return t;
}

static int MsSince(Clock::time_point from) {
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count());
}

/// Емулятор і драйвер, уже з'єднані.
struct Rig {
    const EcrSsiTimings timings;
    SsiTerminalEmulator emulator;
    EcrSsiJsonDriver driver;
    int port = 0;   ///< куди з'єднується драйвер: емулятор або посередник перед ним
    Clock::time_point brokenAt{};   ///< мить перед обривом у BreakAndClose
    std::future<AcquiringReply> payment;   ///< останнім: деструктор чекає команду, доки живі драйвер і емулятор

    explicit Rig(int k = 20) : Rig(Scaled(k)) {}
    explicit Rig(const EcrSsiTimings& t) : timings(t), driver(timings) {
        emulator.SetStepMs(100, 120);
        driver.SetMerchant("MERCHANT0000001");
        const bool started = emulator.Start();
        port = emulator.Port();
        if (!started || !Reopen()) std::printf("[FAIL] Стенд не піднявся\n"), ++g_failed;
    }
    bool Reopen() { return driver.Open(kHost, port).ok; }
    bool AwaitStatus(const char* status) {
        const bool reached = WaitFor([&] { return emulator.Status() == status; });
        CHECK(reached, std::string("Стенд: термінал у стані ") + status);
        return reached;
    }
    /// Оплата в другому потоці: тест тим часом керує терміналом.
    void Begin(double amount) { payment = std::async(std::launch::async, [this, amount] { return driver.Purchase(amount); }); }
    bool Running() const { return payment.wait_for(std::chrono::seconds(0)) != std::future_status::ready; }
    AcquiringReply AwaitResult() { return payment.get(); }
    /// params останньої команди method, що дійшла до термінала.
    Json LastParams(const std::string& method) const {
        Json params = Json::object();
        for (const Json& request : emulator.Received())
            if (request.value("method", "") == method) params = request.value("params", Json::object());
        return params;
    }
    /// Обрив у стані at (ще через holdMs), потім Close під час перепідключення. Після повернення термінал знову на
    /// зв'язку, драйвер закрито.
    AcquiringReply BreakAndClose(const char* method, const char* at, const std::function<AcquiringReply()>& command,
                                 int holdMs = 0) {
        const int before = emulator.Count(method);
        AcquiringReply env;
        std::thread runner([&] { env = command(); });
        // Стан мусить побачити й драйвер: інакше неуспіх дозріває лише за часом. Другий GetStatus за того самого стану
        // доводить, що відповідь на перший драйвер прочитав. S00 він бачив ще до команди.
        int asked = -1;
        const bool reached = WaitFor([&] {
            if (emulator.Count(method) <= before || emulator.Status() != at) { asked = -1; return false; }
            const int now = emulator.Count("GetStatus");
            if (asked < 0) asked = now;
            return std::string(at) == "S00" || now >= asked + 2;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
        brokenAt = Clock::now();
        emulator.SetOnline(false);
        const bool noticed = WaitFor([&] { return !driver.IsReady(); });
        CHECK(reached && noticed, std::string("Стенд: ") + method + " обірвано в стані " + at + ", драйвер обрив бачить");
        driver.Close();
        runner.join();
        emulator.SetOnline(true);
        return env;
    }
};

static bool IsPending(const AcquiringReply& reply, const char* reason) {
    return reply.code == "UNKNOWN_OUTCOME" && reply.generation != 0 && reply.judgement.verdict == AcquiringVerdict::Pending
        && reply.reason == reason;
}
/// Доля була невідома, тепер вердикт остаточний; factsCode - що знайшов драйвер.
static bool IsSettled(const AcquiringReply& reply, AcquiringVerdict verdict, const std::string& factsCode) {
    return reply.code == "UNKNOWN_OUTCOME" && reply.generation != 0 && reply.judgement.verdict == verdict
        && reply.judgement.diagnostic.value("factsCode", "") == factsCode;
}
/// Питання каси про операцію, чию долю lost назвала невідомою; порожня відповідь - драйвер її не пам'ятає.
static AcquiringReply Inquired(EcrSsiJsonDriver& driver, const AcquiringReply& lost) {
    return driver.InquireOutcomeOf(lost.generation).value_or(AcquiringReply{});
}
static bool HasNoOutcome(EcrSsiJsonDriver& driver) { return !driver.InquireOutcomeOf(1); }
static bool Has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
static OriginalRef OriginalOf(const AcquiringReply& paid) {
    OriginalRef orig;
    orig.rrn = paid.payload.value("rrn", "");
    orig.approvalCode = paid.payload.value("approvalCode", "");
    orig.invoiceNumber = paid.payload.value("invoiceNumber", "");
    return orig;
}

static void TestPurchase() {
    {
        std::mutex mutex;
        std::string states;
        SsiTerminalEmulator emulator;
        emulator.SetLog([&](const std::string& line) {
            std::lock_guard<std::mutex> lock(mutex);
            if (line.rfind("STATE ", 0) == 0) states += line.substr(6) + " ";
        });
        EcrSsiJsonDriver driver(Scaled(20));
        driver.SetMerchant("MERCHANT0000001");
        const bool open = emulator.Start() && driver.Open(kHost, emulator.Port()).ok && driver.IsReady();
        const AcquiringReply env = driver.Purchase(12.34);
        emulator.Stop();
        const Json sent = [&] {
            for (const Json& r : emulator.Received()) if (r["method"] == "Purchase") return r["params"];
            return Json::object();
        }();
        CHECK(open && env.ok && env.code == "OK" && env.payload["amount"] == "12.34" && env.payload["invoiceNumber"] == "000102"
              && env.payload["rrn"] == "900000000001" && env.payload["approvalCode"] == "A00001"
              && Has(env.payload["receiptText"].get<std::string>(), "ОПЕРАЦІЮ СХВАЛЕНО"), "О1: оплата - OK з реквізитами й чеком");
        CHECK(env.judgement.verdict == AcquiringVerdict::Approved && env.judgement.amount == 1234
              && !env.judgement.dateTime.empty() && env.judgement.diagnostic.value("merchantCheck", "") == "match",
              "О1: вердикт судить драйвер");
        CHECK(states == "S02 S01 S04 S01 S00 " && emulator.Count("Purchase") == 1,
              "О1: хід станів: " + states);
        CHECK(sent.value("transAmount", "") == "1234" && sent.value("transCurrency", "") == "980"
              && sent.value("merchantId", "") == "MERCHANT0000001" && sent.value("transactionUid", "").size() == 36,
              "О1: запит на дроті");
    }
    const struct { Outcome outcome; const char* code; const char* name; } failures[] = {
        { Outcome::CardTimeout, "TERMINAL_ERROR", "тайм-аут картки" },
        { Outcome::CancelOnTerminal, "CANCELLED_ON_TERMINAL", "кнопка на терміналі" },
        { Outcome::NoBank, "TERMINAL_ERROR", "немає зв'язку з банком" } };
    for (const auto& f : failures) {
        Rig rig;
        rig.emulator.SetOutcome(f.outcome);
        const AcquiringReply env = rig.driver.Purchase(1.0);
        CHECK(env.code == f.code && !env.ok && NoRequisites(env.payload) && HasNoOutcome(rig.driver),
              std::string("О2: неуспіх - ") + f.name);
    }
}

/// Диск, повільніший за тайм-аут відповіді, результату оплати не змінює: обмін пише власний потік журналу.
static void TestSlowJournal() {
    EcrSsiTimings timings = Scaled(10);
    timings.link.replyMs = 1000;
    timings.operationMs = 4000;   // запис, повернутий на потоки сесії, з'їв би весь ліміт команди за кілька подій
    const auto pay = [&](unsigned object, const std::function<void()>& before) {
        SsiTerminalEmulator emulator;
        emulator.SetStepMs(100, 120);
        EcrSsiJsonDriver driver(timings, object);
        driver.SetMerchant("MERCHANT0000001");
        CHECK(emulator.Start() && driver.Open(kHost, emulator.Port()).ok, "Повільний журнал: з'єднано");
        before();
        return driver.Purchase(1.0);
    };
    const AcquiringReply plain = pay(0, [] {});

    std::atomic<bool> slow{ false };
    std::atomic<int> writes{ 0 };
    Journal::Params params;
    params.limit = std::chrono::milliseconds(60000);   // повільний запис журналу не закриває: повільний кожен
    params.file.beforeWrite = [&] {
        if (!slow) return;
        ++writes;
        std::this_thread::sleep_for(std::chrono::milliseconds(timings.link.replyMs * 5 / 4));
    };
    const ScenarioJournal journal("slow", Journal::Level::Trace, std::move(params));
    const AcquiringReply same = pay(journal.object, [&] { slow = true; });
    const int written = writes;
    slow = false;
    CHECK(plain.ok && same.ok && plain.code == same.code && same.judgement.verdict == plain.judgement.verdict
              && same.judgement.verdict == AcquiringVerdict::Approved && written > 0,
          "Повільний журнал: вердикт той самий, що без журналу: " + same.code + ", повільних записів " + std::to_string(written));
}

static void TestRefusedAndInput() {
    const struct { const char* errorCode; const char* code; } refusals[] = {
        { "E06", "DEVICE_BUSY" }, { "E07", "BAD_INPUT" }, { "E04", "TERMINAL_ERROR" } };
    for (const auto& r : refusals) {
        Rig rig;
        rig.emulator.RejectNext("Purchase", r.errorCode);
        const AcquiringReply env = rig.driver.Purchase(1.0);
        CHECK(env.code == r.code && env.deviceCode == r.errorCode && rig.emulator.Count("Purchase") == 1
              && HasNoOutcome(rig.driver), std::string("О3: команду не прийнято - ") + r.errorCode);
    }
    Rig rig;
    OriginalRef orig;
    orig.invoiceNumber = "000999";
    orig.rrn = "900000000099";
    const AcquiringReply env = rig.driver.Void(1.0, orig);
    CHECK(env.code == "TERMINAL_ERROR" && env.deviceCode == "E21" && rig.emulator.Count("Void") == 1,
          "О3: E21 на скасування - одна команда на дроті");

    // О16
    const AcquiringReply paid = rig.driver.Purchase(1.0);
    orig = OriginalOf(paid);
    CHECK(rig.driver.Void(1.0, orig).ok && rig.LastParams("Void").value("invoiceNum", "") == orig.invoiceNumber,
          "О16: скасування за номером чека");
    OriginalRef noInvoice;
    noInvoice.rrn = orig.rrn;
    noInvoice.approvalCode = orig.approvalCode;
    const AcquiringReply refunded = rig.driver.Refund(1.0, noInvoice);
    const Json sent = rig.LastParams("Refund");
    CHECK(refunded.ok && sent.value("authCode", "") == orig.approvalCode && !sent.contains("rrn"),
          "О16: повернення за кодом авторизації, без rrn");
    CHECK(rig.driver.Refund(1.0, {}).code == "BAD_INPUT" && rig.emulator.Count("Refund") == 1,
          "О16: повернення без коду авторизації не йде на дріт");
}

/// І7: чим скасовувати, вирішує адаптер. Оплата SSI - 100.00 на TERM0001.
static void TestVoidDecision() {
    SsiTerminalEmulator emulator;
    emulator.SetStepMs(20, 20);
    EcrSsiJsonAcquiring adapter;
    const bool open = emulator.Start()
        && adapter.Open({ { "Host", kHost }, { "Port", std::to_string(emulator.Port()) } }).ok;
    const AcquiringReply paid = adapter.Purchase(100.0);
    const AcquiringJudgement::Reference& r = paid.judgement.reference;
    CHECK(open && paid.ok && r.amount == 10000 && !r.rrn.empty() && !r.approvalCode.empty() && !r.invoiceNumber.empty()
          && r.terminalId == "TERM0001", "І7: оплата дає посилання із сумою");

    using Change = void (*)(OriginalRef&);
    const Change same = [](OriginalRef&) {};
    const struct { const char* name; double amount; Change change; const char* code; int voids; } rows[] = {
        { "сума більша", 100.01, same, "BAD_INPUT", 0 },
        { "сума менша", 40.0, same, "UNSUPPORTED", 0 },
        { "сума менша на копійку", 99.99, same, "UNSUPPORTED", 0 },
        { "сума невідома", 100.0, [](OriginalRef& o) { o.amount.reset(); }, "UNSUPPORTED", 0 },
        { "RRN немає", 100.0, [](OriginalRef& o) { o.rrn = " "; }, "UNSUPPORTED", 0 },
        { "термінал інший", 100.0, [](OriginalRef& o) { o.terminalId = "TERM0002"; }, "UNSUPPORTED", 0 },
        { "термінал оплати невідомий", 100.0, [](OriginalRef& o) { o.terminalId.clear(); }, "UNSUPPORTED", 0 },
        { "сума більша, інший термінал", 100.01, [](OriginalRef& o) { o.terminalId = "TERM0002"; }, "BAD_INPUT", 0 },
        { "сума менша, коду авторизації немає", 40.0, [](OriginalRef& o) { o.approvalCode = " "; }, "BAD_INPUT", 0 },
        { "лише номер чека й RRN", 100.0, [](OriginalRef& o) { o = { o.rrn, "", o.invoiceNumber }; }, "BAD_INPUT", 0 },
        { "усе збіглось", 100.0, same, "OK", 1 },   // останнім: оплату скасовано
    };
    for (const auto& row : rows) {
        OriginalRef orig{ r.rrn, r.approvalCode, r.invoiceNumber, r.amount, r.terminalId };
        row.change(orig);
        const std::size_t before = emulator.Received().size();
        const AcquiringReply reply = adapter.Void(row.amount, orig);
        const bool refusal = std::string(row.code) == "BAD_INPUT";
        CHECK(reply.code == row.code && emulator.Count("Void") == row.voids
              && (row.voids || emulator.Received().size() == before)
              && (!refusal || (reply.judgement.verdict == AcquiringVerdict::Rejected && !reply.judgement.description.empty())),
              std::string("І7: ") + row.name + " -> " + row.code + ": " + reply.code + " " + reply.description);
    }

    const AcquiringJudgement::Reference next = adapter.Purchase(5.0).judgement.reference;
    const OriginalRef noInvoice{ next.rrn, next.approvalCode, "", next.amount, next.terminalId };
    adapter.SetRequestId("req-22");
    const AcquiringReply unsupported = adapter.Void(5.0, noInvoice);
    const AcquiringReply refunded = adapter.Refund(5.0, noInvoice);
    std::string uid;
    for (const Json& request : emulator.Received())
        if (request.value("method", "") == "Refund") uid = request["params"].value("transactionUid", "");
    CHECK(unsupported.code == "UNSUPPORTED" && refunded.ok && emulator.Count("Void") == 1 && uid == "req-22",
          "О22: скасування без номера чека лишає ідентифікатор поверненню");
}

static void TestLostReply() {
    Rig rig;
    rig.emulator.DropAfter("Purchase", /*beforeReply=*/true);
    AcquiringReply env = rig.driver.Purchase(1.0);
    CHECK(env.ok && !env.payload["receiptText"].get<std::string>().empty() && rig.emulator.Count("Purchase") == 1
          && rig.emulator.Connections() == 2, "О4: обрив одразу після надсилання - OK за номером");
    rig.emulator.DropWhenStatus("S04");
    env = rig.driver.Purchase(1.0);
    CHECK(env.ok && rig.emulator.Count("Purchase") == 2 && rig.emulator.Connections() == 3, "О4: обрив у S04 - OK за номером");

    // О12: чужа операція стала останньою, доки зв'язку не було.
    rig.Begin(1.0);
    const bool started = rig.AwaitStatus("S04");
    rig.emulator.SetOnline(false);
    const bool done = rig.AwaitStatus("S00");
    rig.emulator.ForeignOperation();
    const int receipts = rig.emulator.Count("GetLastReceipt");
    rig.emulator.SetOnline(true);
    env = rig.AwaitResult();
    CHECK(started && done && env.ok && env.payload["amount"] == "1.00" && env.payload["receiptText"] == ""
          && rig.emulator.Count("GetLastReceipt") == receipts, "О12: свій запис лише за номером - результат без чека");

    // О37: без підтвердження команди часткове схвалення не доведено.
    rig.emulator.SetOutcome(Outcome::Partial);
    rig.emulator.DropAfter("Purchase", true);
    env = rig.driver.Purchase(1.0);
    CHECK(IsSettled(env, AcquiringVerdict::Review, "UNKNOWN_OUTCOME") && NoFields(env.judgement)
          && Has(env.judgement.description, "0.50 грн замість 1.00") && rig.emulator.Count("Void") == 0, "О37: менша сума після втраченої відповіді - review, скасування не йде");
}

static void TestNotFound() {
    const struct { const char* name; void (*prepare)(SsiTerminalEmulator&); } cases[] = {
        { "О7: останній результат чужий", [](SsiTerminalEmulator& e) { e.ForeignOperation(); } },
        { "О7, О31: порожній термінал (E20)", [](SsiTerminalEmulator&) {} },
        { "О9: останній - успішний Echo без номера", [](SsiTerminalEmulator& e) { e.EchoLastResult(); } } };
    for (const auto& c : cases) {
        Rig rig;
        c.prepare(rig.emulator);
        rig.emulator.LoseNext("Purchase");
        const auto started = Clock::now();
        const AcquiringReply env = rig.driver.Purchase(5.0);
        const int took = MsSince(started);
        CHECK(IsSettled(env, AcquiringVerdict::Review, "NOT_FOUND") && NoFields(env.judgement) && env.reason.empty()
              && took >= rig.timings.maturityMs, std::string(c.name) + " - NOT_FOUND, не раніше дозрілості");
        CHECK(rig.driver.Purchase(1.0).ok && rig.emulator.Count("Purchase") == 2, std::string(c.name) + ", наступна оплата йде");
    }
}

static void TestDuplicate() {
    Rig rig;
    rig.driver.SetRequestId("req-10");
    const AcquiringReply paid = rig.driver.Purchase(1.0);
    rig.driver.SetRequestId("req-10");
    AcquiringReply env = rig.driver.Purchase(1.0);
    CHECK(paid.ok && env.ok && env.payload["invoiceNumber"] == paid.payload["invoiceNumber"]
          && env.payload["transactionUid"] == "req-10" && rig.emulator.Count("Purchase") == 2,
          "О10: E22 на тій самій оплаті - її результат, команди не повторено");
    CHECK(paid.judgement.diagnostic.value("deviceCode", "") == "00" && env.judgement.verdict == AcquiringVerdict::Approved
          && env.judgement.diagnostic.value("deviceCode", "") == "E22", "О10: підсумок каже, що результат узято за E22");

    rig.driver.SetRequestId("req-10");
    env = rig.driver.Purchase(3.0);
    CHECK(IsSettled(env, AcquiringVerdict::Review, "UNKNOWN_OUTCOME") && Has(env.judgement.description, "1.00 грн замість 3.00")
          && rig.emulator.Count("Purchase") == 3 && rig.emulator.Count("Void") == 0, "О33: E22 з іншою сумою - review");

    rig.driver.SetRequestId("req-10");
    env = rig.driver.Void(1.0, OriginalOf(paid));
    CHECK(env.code == "BAD_INPUT" && env.deviceCode == "E22" && rig.emulator.Count("Void") == 1,
          "О11: E22 на скасуванні, за номером - оплата: BAD_INPUT");
}

static void TestContradictory() {
    for (const Outcome outcome : { Outcome::ErrorButApproved, Outcome::ApprovedNonZeroCode }) {
        Rig rig;
        rig.emulator.SetOutcome(outcome);
        const AcquiringReply env = rig.driver.Purchase(1.0);
        CHECK(IsSettled(env, AcquiringVerdict::Review, "UNKNOWN_OUTCOME") && Has(env.judgement.description, "суперечливий"),
              std::string("О14: суперечливе схвалення - review, ")
              + (outcome == Outcome::ErrorButApproved ? "error:true" : "код 10"));
    }
    {
        Rig rig;
        const OriginalRef orig = OriginalOf(rig.driver.Purchase(1.0));
        rig.emulator.SetOutcome(Outcome::WrongRrn);
        const AcquiringReply env = rig.driver.Void(1.0, orig);
        CHECK(IsSettled(env, AcquiringVerdict::Review, "UNKNOWN_OUTCOME") && Has(env.judgement.description, "іншим RRN")
              && NoFields(env.judgement), "О13: скасовано інший RRN - review");
    }
    {
        Rig rig(10);
        rig.emulator.SetOutcome(Outcome::ErrorButApproved);
        const AcquiringReply lost = rig.BreakAndClose("Purchase", "S04", [&] { return rig.driver.Purchase(1.0); });
        const bool ready = rig.AwaitStatus("S00") && rig.Reopen();
        const AcquiringReply env = Inquired(rig.driver, lost);
        CHECK(ready && IsSettled(env, AcquiringVerdict::Review, "UNKNOWN_OUTCOME") && Has(env.judgement.description, "суперечливий")
              && NoFields(env.judgement), "О32: суперечливий запис після обриву - review");
    }
}

static void TestPartial() {
    Rig rig;
    rig.emulator.SetOutcome(Outcome::Partial);
    const AcquiringReply part = rig.driver.Purchase(2.0);
    CHECK(part.ok && part.code == "PARTIAL_APPROVED" && part.payload["amount"] == "1.00"
          && HasNoOutcome(rig.driver), "О15: часткове схвалення - результат команди, доля відома");

    rig.emulator.SetOutcome(Outcome::Approve);
    rig.driver.SetRequestId("stale");
    const AcquiringReply cancelled = rig.driver.CancelByReceipt(part.payload["invoiceNumber"], part.payload["rrn"]);
    const Json sent = rig.LastParams("Void");
    CHECK(cancelled.ok && sent.value("invoiceNum", "") == part.payload["invoiceNumber"]
          && sent.value("transactionUid", "").size() == 36, "О27: автоскасування йде, номер згенеровано");

    rig.emulator.SetOutcome(Outcome::Partial);
    const AcquiringReply again = rig.driver.Purchase(2.0);
    rig.driver.SetRequestId("stale");
    const AcquiringReply lost = rig.BreakAndClose("Void", "S04",
        [&] { return rig.driver.CancelByReceipt(again.payload["invoiceNumber"], again.payload["rrn"]); });
    const Json lostParams = rig.LastParams("Void");
    CHECK(IsPending(lost, "STOPPED") && lost.judgement.operation == "void" && lostParams.value("transactionUid", "").size() == 36
          && lostParams.value("invoiceNum", "") == again.payload["invoiceNumber"], "О27: невідома доля автоскасування - «очікує»");

    Rig broken(10);
    broken.emulator.SetOutcome(Outcome::Partial);
    const AcquiringReply torn = broken.BreakAndClose("Purchase", "S04", [&] { return broken.driver.Purchase(2.0); });
    const bool ready = broken.AwaitStatus("S00") && broken.Reopen();
    const AcquiringReply env = Inquired(broken.driver, torn);
    CHECK(ready && IsSettled(env, AcquiringVerdict::Review, "PARTIAL_APPROVED") && env.judgement.amount == 100
          && !env.judgement.otherAmountConfirmed, "О15: часткове схвалення через обрив - review з полями чека");
}

static void TestInterrupted() {
    Rig rig(10);
    rig.emulator.SetStepMs(100, 300);
    const auto started = Clock::now();
    const AcquiringReply lost = rig.BreakAndClose("Purchase", "S04", [&] { return rig.driver.Purchase(1.0); });
    CHECK(IsPending(lost, "STOPPED") && MsSince(started) < rig.timings.offlineMs / 2 && !rig.driver.IsReady(),
          "О23: Close під час перепідключення не чекає ліміту");

    // О8: у з'ясуванні мовчить лише GetResultByUid; ліміт коротший за тайм-аут відповіді.
    const bool ready = rig.AwaitStatus("S00") && rig.Reopen();
    rig.emulator.SilenceNext("GetResultByUid");
    CHECK(ready && IsPending(Inquired(rig.driver, lost), "STOPPED") && rig.emulator.Count("GetResultByUid") == 1,
          "О8: пошук без відповіді - «очікує», не NOT_FOUND");
    const AcquiringReply found = Inquired(rig.driver, lost);
    CHECK(IsSettled(found, AcquiringVerdict::Approved, "OK") && found.judgement.diagnostic.value("merchantCheck", "") == "match"
          && rig.emulator.Count("Purchase") == 1, "О17, О23: з'ясовано - approved, другої команди немає");

    const AcquiringReply paid = rig.driver.Purchase(1.0);
    rig.emulator.SetOutcome(Outcome::CardTimeout);
    const AcquiringReply torn = rig.BreakAndClose("Void", "S02", [&] { return rig.driver.Void(1.0, OriginalOf(paid)); });
    const bool again = rig.AwaitStatus("S00") && rig.Reopen();
    const AcquiringReply failed = Inquired(rig.driver, torn);
    CHECK(paid.ok && again && IsSettled(failed, AcquiringVerdict::Rejected, "TERMINAL_ERROR") && NoFields(failed.judgement)
          && failed.judgement.operation == "void", "О17: неуспішне скасування після обриву - rejected без реквізитів");
}

/// Попередня операція після нової команди (І2, І4) і межа одного питання (І10).
static void TestPreviousOperation() {
    const auto pay = [](Rig& rig, const char* at) {
        return rig.BreakAndClose("Purchase", at, [&rig] { return rig.driver.Purchase(1.0); });
    };
    {
        Rig rig(10);
        rig.emulator.SetStepMs(100, 1000);
        const AcquiringReply lost = pay(rig, "S04");
        const bool ready = rig.Reopen();
        const AcquiringReply refused = rig.driver.Purchase(2.0);
        const AcquiringReply waiting = Inquired(rig.driver, lost);
        const bool busy = rig.emulator.Status() == "S04";
        CHECK(ready && busy && refused.code == "DEVICE_BUSY" && refused.judgement.verdict == AcquiringVerdict::Rejected
              && rig.emulator.Count("Purchase") == 1 && IsPending(waiting, "STOPPED"),
              "І2: термінал зайнятий - нова оплата rejected, попередня далі «очікує»");
        rig.emulator.SetStepMs(50, 50);
        const bool idle = rig.AwaitStatus("S00");
        const AcquiringReply second = rig.driver.Purchase(2.0);
        const AcquiringReply first = Inquired(rig.driver, lost);
        CHECK(idle && second.ok && second.payload["rrn"] == "900000000002" && rig.emulator.Count("Purchase") == 2
              && IsSettled(first, AcquiringVerdict::Approved, "OK") && first.judgement.rrn == "900000000001"
              && first.judgement.amount == 100, "І2, І4: після другої оплати перша - approved зі своїм RRN");
    }
    {
        Rig rig(10);
        AcquiringReply lost[2];
        for (AcquiringReply& each : lost) {
            rig.emulator.LoseNext("Purchase");
            each = pay(rig, "S00");
            rig.Reopen();
        }
        const auto asked = Clock::now();
        AcquiringReply found[2];
        const bool early = IsPending(Inquired(rig.driver, lost[0]), "STOPPED") && IsPending(Inquired(rig.driver, lost[1]), "STOPPED");
        const bool settled = WaitFor([&] {
            for (int i : { 0, 1 }) found[i] = Inquired(rig.driver, lost[i]);
            return !IsPending(found[0], "STOPPED") && !IsPending(found[1], "STOPPED");
        });
        CHECK(early && settled && IsSettled(found[0], AcquiringVerdict::Review, "NOT_FOUND")
              && IsSettled(found[1], AcquiringVerdict::Review, "NOT_FOUND") && MsSince(asked) < rig.timings.maturityMs * 2,
              "І4: питання про дві операції по черзі дозрілості не скидають");
    }
    {
        // Першу загублено, другу термінал веде: зайнятий стан - не доказ, що стартувала перша.
        EcrSsiTimings timings = Scaled(20);
        timings.maturityMs = 4000;
        Rig rig(timings);
        rig.emulator.SetStepMs(50, 700);
        rig.emulator.LoseNext("Purchase");
        const auto sent = Clock::now();
        const AcquiringReply first = pay(rig, "S00");
        rig.Reopen();
        const AcquiringReply second = pay(rig, "S04");
        rig.Reopen();
        const bool busy = IsPending(Inquired(rig.driver, first), "STOPPED") && rig.emulator.Status() != "S00";
        const bool idle = rig.AwaitStatus("S00");
        const AcquiringReply waiting = Inquired(rig.driver, first);
        CHECK(busy && idle && MsSince(sent) < timings.maturityMs && IsPending(waiting, "STOPPED")
              && IsSettled(Inquired(rig.driver, second), AcquiringVerdict::Approved, "OK"),
              "І4: зайнятий стан другої команди дозрілості першій не дає");
    }
    {
        // Перша ще не стартувала й лишила живу сесію; закриває її друга команда. Опитування рідке, щоб ліміт
        // операції скінчився в паузі, а не посеред запиту: обрізаний запит сам закрив би сесію.
        EcrSsiTimings timings = Scaled(20);
        timings.operationMs = 600;
        timings.pollMs = 550;
        timings.maturityMs = 1000;
        Rig rig(timings);
        rig.emulator.SetStartDelayMs(2200);
        const auto sent = Clock::now();
        const AcquiringReply lost = rig.driver.Purchase(1.0);
        const bool alive = IsPending(lost, "TIMEOUT") && rig.driver.HasSomethingToClose() && rig.emulator.Connections() == 1;
        std::this_thread::sleep_until(sent + std::chrono::milliseconds(900));
        rig.emulator.DropAfter("GetStatus", /*beforeReply=*/true);
        const AcquiringReply second = rig.driver.Purchase(2.0);
        const auto closed = Clock::now();
        std::this_thread::sleep_until(sent + std::chrono::milliseconds(1400));
        const AcquiringReply waiting = Inquired(rig.driver, lost);
        const bool before = rig.emulator.Status() == "S00" && MsSince(closed) < timings.maturityMs;
        CHECK(alive && second.code == "NOT_CONNECTED" && before && IsPending(waiting, "TIMEOUT"),
              "І4: сесію першої закрила друга команда - дозрілість від закриття, ще «очікує» (" + lost.reason + ", "
              + (alive ? "сесія жива" : "сесії немає") + ", " + second.code + ", " + std::to_string(MsSince(closed)) + " мс)");
        const bool ran = rig.AwaitStatus("S04") && rig.AwaitStatus("S00");
        CHECK(ran && IsSettled(Inquired(rig.driver, lost), AcquiringVerdict::Approved, "OK"),
              "І4: запис з'явився пізніше - approved");
    }
    {
        // З'єднання повільне: порт відкривається, коли система вже повторює спробу.
        EcrSsiTimings timings = Scaled(20);
        timings.operationMs = 300;
        timings.link.connectMs = 3000;
        timings.link.replyMs = 20000;
        timings.inquireMs = 1500;
        Rig rig(timings);
        rig.emulator.SetOutcome(Outcome::StayInBank);
        const AcquiringReply lost = rig.driver.Purchase(1.0);
        rig.emulator.SetOnline(false);
        const bool broken = WaitFor([&] { return !rig.driver.HasSomethingToClose(); });   // далі питання само з'єднується
        rig.emulator.SetSilent("GetStatus", true);
        const auto ask = [&] {
            const auto started = Clock::now();
            const AcquiringReply reply = Inquired(rig.driver, lost);
            return IsPending(reply, "TIMEOUT") ? MsSince(started) : -1;
        };
        const int unreachable = ask();
        const int statuses = rig.emulator.Count("GetStatus");
        std::thread online([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            rig.emulator.SetOnline(true);
        });
        const int slow = ask();
        online.join();
        const auto within = [&](int took) { return took >= 0 && took < timings.inquireMs + 300; };
        CHECK(broken && within(unreachable), "І10: термінал недосяжний - питання в межах ліміту (" + std::to_string(unreachable) + " мс)");
        CHECK(within(slow) && rig.emulator.Count("GetStatus") == statuses + 1,
              "І10: з'єднання й запит разом у межах ліміту (" + std::to_string(slow) + " мс)");
    }
}

static void TestExclusive() {
    Rig rig;
    rig.emulator.SetStepMs(500, 100);
    rig.Begin(1.0);
    const bool started = rig.AwaitStatus("S02");
    const AcquiringReply second = rig.driver.Purchase(2.0);
    const bool running = rig.Running() && rig.emulator.Status() == "S02";
    CHECK(started && second.code == "CONCURRENT" && running && HasNoOutcome(rig.driver),
          "О18: оплата під час активної - CONCURRENT, та триває");
    const int pings = rig.emulator.Count("PingDevice");
    CHECK(rig.driver.Probe().code == "CONCURRENT" && rig.emulator.Count("PingDevice") == pings,
          "О18: Probe під час активної - CONCURRENT, на дріт не йде");
    const AcquiringReply env = rig.AwaitResult();
    CHECK(env.ok && env.payload["amount"] == "1.00" && rig.emulator.Count("Purchase") == 1,
          "О18: результат активної не змінився");

    // О28: термінал веде операцію іншої каси.
    EcrSsiJsonDriver other(Scaled(20));
    other.SetMerchant("MERCHANT0000001");
    const bool opened = other.Open(kHost, rig.emulator.Port()).ok;
    const auto foreign = std::async(std::launch::async, [&other] { return other.Purchase(1.0); });
    const bool busy = opened && rig.AwaitStatus("S02");
    const AcquiringReply refused = rig.driver.Purchase(1.0);
    CHECK(busy && refused.code == "DEVICE_BUSY" && rig.emulator.Status() == "S02" && rig.emulator.Count("Purchase") == 2
          && HasNoOutcome(rig.driver), "О28: термінал зайнятий іншою касою - DEVICE_BUSY, на дріт не йде");
}

static void TestTargets() {
    const auto elsewhere = [](const AcquiringReply& reply) {
        return IsPending(reply, "STOPPED") && Has(reply.judgement.description, "на іншому терміналі");
    };
    const auto pay = [](Rig& rig) { return rig.BreakAndClose("Purchase", "S04", [&rig] { return rig.driver.Purchase(1.0); }); };
    for (const bool answers : { true, false }) {
        const std::string name = answers ? "І13, О24: оплата на іншому терміналі" : "І13, О34: інший термінал не відповів";
        Rig rig(10);
        rig.emulator.SetStepMs(100, 300);
        SsiTerminalEmulator second;
        second.SetStepMs(50, 50);
        second.SetFirstRrn(700000000001);
        const AcquiringReply lost = pay(rig);
        const bool ready = second.Start() && IsPending(lost, "STOPPED") && rig.AwaitStatus("S00");
        if (!answers) second.DropAfter("PingDevice", /*beforeReply=*/true);
        const bool opened = rig.driver.Open(kHost, second.Port()).ok;
        const bool paid = answers && rig.driver.Purchase(1.0).ok;

        const std::size_t requests = second.Received().size();
        const int connections = second.Connections();
        const AcquiringReply away = Inquired(rig.driver, lost);
        CHECK(ready && opened == answers && paid == answers && second.Count("Purchase") == (answers ? 1 : 0) && elsewhere(away)
              && second.Received().size() == requests && second.Connections() == connections,
              name + " - «очікує», на дріт не йде нічого");

        rig.driver.SetMerchant("MERCHANT0000002");   // операцію провів попередній мерчант
        const bool back = rig.Reopen();
        const AcquiringReply found = Inquired(rig.driver, lost);
        CHECK(back && IsSettled(found, AcquiringVerdict::Approved, "OK") && found.judgement.rrn == "900000000001"
              && found.judgement.diagnostic.value("merchantCheck", "") == "match",
              name + ", повернення - approved з RRN свого термінала");
    }
    {
        Rig rig(10);
        rig.emulator.SetStepMs(100, 300);
        SsiTerminalEmulator second;
        const AcquiringReply lost = pay(rig);
        const bool ready = second.Start() && rig.AwaitStatus("S00") && rig.Reopen();
        for (const char* method : { "GetResultByUid", "GetLastResult" }) rig.emulator.SetError(method, "E05");
        const bool before = IsPending(Inquired(rig.driver, lost), "STOPPED");
        const bool moved = rig.driver.Open(kHost, second.Port()).ok;
        std::this_thread::sleep_for(std::chrono::milliseconds(rig.timings.unusableMs));
        const bool back = rig.Reopen();
        const int searches = rig.emulator.Count("GetLastResult");
        const AcquiringReply after = Inquired(rig.driver, lost);
        CHECK(ready && before && moved && back && rig.emulator.Count("GetLastResult") == searches + 1
              && IsPending(after, "STOPPED") && !elsewhere(after),
              "І13: непридатні відповіді по різні боки паузи операції не завершують");
    }
    const DeadPort dead;   // раніше за rig: драйвер перепідключається на нього і після Open
    Rig rig(10);
    SsiTerminalEmulator second;
    second.SetStepMs(50, 50);
    const bool listening = second.Start();
    rig.Begin(1.0);
    const bool started = listening && rig.AwaitStatus("S04");
    rig.emulator.SetOnline(false);
    const bool lost = WaitFor([&] { return !rig.driver.IsReady(); });
    const bool silent = !rig.driver.Open(kHost, dead.Port()).ok;
    const AcquiringReply torn = rig.AwaitResult();
    CHECK(started && lost && silent && elsewhere(Inquired(rig.driver, torn)),
          "О34: інша адреса під час перепідключення не відповіла - «очікує», STOPPED");
    const bool opened = rig.driver.Open(kHost, second.Port()).ok;
    CHECK(opened && rig.driver.Purchase(1.0).ok && second.Count("Purchase") == 1 && elsewhere(Inquired(rig.driver, torn)),
          "О34: оплата йде на новий термінал, попередня «очікує»");
    rig.emulator.SetOnline(true);
    const bool back = rig.AwaitStatus("S00") && rig.Reopen();
    CHECK(back && IsSettled(Inquired(rig.driver, torn), AcquiringVerdict::Approved, "OK"), "О34: повернення - approved");
}

static void TestMaturity() {
    {
        Rig rig(10);
        rig.emulator.SetStepMs(1500, 100);   // запас: перевідкриття й питання мають скінчитись раніше за операцію
        rig.emulator.DropAfter("Purchase", true);
        const AcquiringReply lost = rig.BreakAndClose("Purchase", "S02", [&] { return rig.driver.Purchase(1.0); });
        const bool ready = rig.Reopen();
        const AcquiringReply early = Inquired(rig.driver, lost);
        const bool busy = rig.emulator.Status() != "S00";
        CHECK(ready && busy, "О25: стан - зв'язок відкрито, операція ще йде");
        CHECK(IsPending(early, "STOPPED"), "О25: операція ще йде - «очікує»");
        CHECK(rig.AwaitStatus("S00") && IsSettled(Inquired(rig.driver, lost), AcquiringVerdict::Approved, "OK"),
              "О25: операція була - approved");
    }
    for (const bool again : { false, true }) {
        const std::string name = again ? "О30: повтор загублено, за номером - стара невдача" : "О25: команду загублено";
        Rig rig(5);
        bool prepared = true;
        if (again) {
            rig.emulator.SetOutcome(Outcome::CardTimeout);
            rig.driver.SetRequestId("req-30");
            prepared = rig.driver.Purchase(1.0).code == "TERMINAL_ERROR";
            rig.emulator.SetOutcome(Outcome::Approve);
            rig.driver.SetRequestId("req-30");
        }
        rig.emulator.LoseNext("Purchase");
        const auto sent = Clock::now();
        const AcquiringReply lost = rig.BreakAndClose("Purchase", "S00", [&] { return rig.driver.Purchase(1.0); });
        prepared = rig.Reopen() && prepared;
        const int searches = rig.emulator.Count("GetLastResult");
        const AcquiringReply early = Inquired(rig.driver, lost);
        const int took = MsSince(sent);
        CHECK(prepared && IsPending(early, "STOPPED") && rig.emulator.Count("GetLastResult") == searches + 1
              && took < rig.timings.maturityMs, name + " - до дозрілості «очікує» (" + std::to_string(took) + " мс)");
        AcquiringReply late;
        const bool resolved = WaitFor([&] { late = Inquired(rig.driver, lost); return !IsPending(late, "STOPPED"); });
        CHECK(resolved && (again ? IsSettled(late, AcquiringVerdict::Rejected, "TERMINAL_ERROR")
                                 : IsSettled(late, AcquiringVerdict::Review, "NOT_FOUND"))
              && MsSince(sent) >= rig.timings.maturityMs, name + " - після дозрілості з'ясовано");
        CHECK(rig.driver.Purchase(1.0).ok, name + " - наступна оплата йде");
    }
    Rig rig(8);
    rig.emulator.SetStartDelayMs(rig.timings.maturityMs / 2);
    rig.Begin(1.0);
    const bool started = WaitFor([&] { return rig.emulator.Count("GetLastResult") >= 1; });
    const bool early = rig.emulator.Status() == "S00" && rig.Running();
    const AcquiringReply env = rig.AwaitResult();
    CHECK(started && early && env.ok && rig.emulator.Count("Purchase") == 1, "О29: термінал ще в S00, потім веде операцію - OK");

    // Відповіді на команду немає: сесія закрилась аж через тайм-аут, і дозрілість рахується звідти.
    Rig silent(10);
    silent.emulator.SetSilent("Purchase", true);
    silent.emulator.SetStartDelayMs(silent.timings.link.replyMs + silent.timings.maturityMs / 2);
    silent.Begin(1.0);
    const bool lost = WaitFor([&] { return silent.emulator.Count("GetLastResult") >= 1; });
    const bool beforeStart = silent.emulator.Status() == "S00" && silent.Running();
    const AcquiringReply paid = silent.AwaitResult();
    CHECK(lost && beforeStart && paid.ok && silent.emulator.Count("Purchase") == 1,
          "О29: команда без відповіді - дозрілість від закриття її сесії: OK, не NOT_FOUND");

    // Команду підтверджено, сесія впала пізніше: операція могла дійти аж із її закриттям, тож відлік - від нього.
    Rig late(10);
    const int maturity = late.timings.maturityMs;
    late.emulator.SetStartDelayMs(maturity * 3);
    const AcquiringReply torn = late.BreakAndClose("Purchase", "S00", [&] { return late.driver.Purchase(1.0); }, maturity / 2);
    const bool reopened = late.Reopen();
    // Відправка - раніше за обрив на maturity / 2, тож від неї вже минуло понад maturityMs, а від обриву - ще ні.
    std::this_thread::sleep_until(late.brokenAt + std::chrono::milliseconds(maturity * 5 / 8));
    const AcquiringReply waiting = Inquired(late.driver, torn);
    const int sinceBreak = MsSince(late.brokenAt);
    CHECK(reopened && IsPending(torn, "STOPPED") && late.emulator.Status() == "S00" && late.emulator.Count("GetLastResult") >= 1
          && sinceBreak < maturity && IsPending(waiting, "STOPPED"),
          "О25: після обриву дозрілість від закриття сесії - ще «очікує» (" + std::to_string(sinceBreak) + " мс від обриву)");
    // До старту операції не питаємо: дозріле «не знайдено» було б правильною відповіддю.
    const bool ran = late.AwaitStatus("S04") && late.AwaitStatus("S00");
    CHECK(ran && IsSettled(Inquired(late.driver, torn), AcquiringVerdict::Approved, "OK"),
          "О25: операція почалась пізніше - approved");
}

static void TestUnusableAnswers() {
    const auto fail = [](Rig& rig, const char* byUid, const char* last) {
        rig.emulator.SetError("GetResultByUid", byUid);
        rig.emulator.SetError("GetLastResult", last);
    };
    const auto searched = [](Rig& rig, int times) {
        return WaitFor([&] { return rig.emulator.Count("GetLastResult") >= times; }) && rig.Running();
    };
    {
        Rig rig(10);
        fail(rig, "E05", "E05");
        rig.Begin(1.0);
        const bool waited = searched(rig, 2);
        fail(rig, "", "");
        CHECK(waited && rig.AwaitResult().ok, "О31: непридатні менше 8 с, потім свій запис - OK");
    }
    {
        Rig rig(10);
        const AcquiringReply lost = rig.BreakAndClose("Purchase", "S04", [&] { return rig.driver.Purchase(1.0); });
        fail(rig, "E05", "E04");
        const bool ready = rig.AwaitStatus("S00") && rig.Reopen();
        const auto first = Clock::now();
        const bool early = IsPending(Inquired(rig.driver, lost), "STOPPED") && MsSince(first) < rig.timings.unusableMs;
        AcquiringReply late;
        WaitFor([&] { late = Inquired(rig.driver, lost); return !IsPending(late, "STOPPED"); });
        const int took = MsSince(first);
        fail(rig, "", "");
        CHECK(ready && early && IsSettled(late, AcquiringVerdict::Review, "E04") && NoFields(late.judgement)
              && took >= rig.timings.unusableMs,
              "О31: непридатні 8 с через кілька спроб - код останньої, раніше «очікує»");
        CHECK(rig.driver.Purchase(1.0).ok && rig.emulator.Count("Purchase") == 2, "О31: наступна оплата йде");
    }
    for (const bool approvedLater : { true, false }) {
        // О38: за номером непридатна, останній - свій неуспішний. Друга каса мусить встигнути до 8 с, тож запас більший.
        Rig rig(approvedLater ? 5 : 10);
        rig.emulator.SetOutcome(Outcome::CardTimeout);
        fail(rig, "E05", "");
        rig.driver.SetRequestId("req-38");
        rig.Begin(1.0);
        const bool first = searched(rig, 1);
        const auto since = Clock::now();
        const bool waited = first && searched(rig, approvedLater ? 2 : 3) && MsSince(since) < rig.timings.unusableMs;
        if (!approvedLater) {
            const AcquiringReply env = rig.AwaitResult();
            CHECK(waited && env.code == "TERMINAL_ERROR" && env.deviceCode == "E21"
                  && MsSince(since) >= rig.timings.unusableMs * 3 / 4, "О38: непридатна весь час - відмова за своїм записом, не раніше 8 с");
            continue;
        }
        // Той самий номер проводить інша каса: емулятор не вміє тримати схвалений запис поруч зі своїм неуспішним останнім.
        EcrSsiJsonDriver other(rig.timings);
        other.SetMerchant("MERCHANT0000001");
        rig.emulator.SetOutcome(Outcome::Approve);
        other.SetRequestId("req-38");
        const bool opened = other.Open(kHost, rig.emulator.Port()).ok;
        const auto foreign = std::async(std::launch::async, [&other] { return other.Purchase(1.0); });
        const bool second = opened && rig.AwaitStatus("S02");
        const bool still = rig.Running() && MsSince(since) < rig.timings.unusableMs;
        fail(rig, "", "");
        const AcquiringReply env = rig.AwaitResult();
        CHECK(waited && second && still && env.ok && env.code == "OK", "О38: непридатна менше 8 с, потім схвалений - OK");
    }
}

/// Посередник перед емулятором: на вибрані методи сам дає непридатну відповідь, решту передає.
class GarblingProxy {
public:
    explicit GarblingProxy(int emulatorPort) {
        server_.Start(0, [this, emulatorPort](TestTcpConnection& client) { Serve(client, emulatorPort); });
    }
    ~GarblingProxy() { server_.Stop(); }
    int Port() const { return server_.Port(); }
    /// broken - JSON не розбирається; foreign - придатний JSON на чужий method.
    void Garble(std::set<std::string> broken, std::set<std::string> foreign) {
        std::lock_guard<std::mutex> lock(mutex_);
        broken_ = std::move(broken);
        foreign_ = std::move(foreign);
    }
    int Garbled() const { return garbled_; }
    /// Правити справжні відповіді термінала на GetLastReport.
    void EditReports(std::function<void(Json&)> edit) {
        std::lock_guard<std::mutex> lock(mutex_);
        editReport_ = std::move(edit);
    }

private:
    void Serve(TestTcpConnection& client, int emulatorPort) {
        SsiLink terminal({ 300, 5000, 0, 60000 });
        terminal.Open(kHost, emulatorPort);
        SsiFramer framer;
        char buffer[4096];
        for (;;) {
            const int n = client.Read(buffer, sizeof(buffer), 100);
            if (n < 0) return;
            for (const Bytes& request : FeedAll(framer, Bytes(buffer, buffer + n))) {
                const Json message = Json::parse(request, nullptr, false);
                const std::string method = message.value("method", "");
                std::string reply;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (broken_.count(method)) reply = R"({"method":)";
                    else if (foreign_.count(method)) reply = R"({"method":"PingDevice","error":false})";
                }
                if (!reply.empty()) ++garbled_;
                else reply = terminal.Ask(method, message.value("params", Json(nullptr))).response.raw;
                if (method == "GetLastReport" && !reply.empty()) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    Json report = Json::parse(reply, nullptr, false);
                    if (editReport_ && report.is_object()) {
                        editReport_(report);
                        reply = report.dump();
                    }
                }
                if (reply.empty()) return;   // термінал мовчить чи недосяжний - рвемо й тут
                const Bytes frame = framer.Wrap(FromString(reply));
                client.Send({ frame.begin(), frame.end() });
            }
        }
    }

    std::mutex mutex_;
    std::set<std::string> broken_, foreign_;
    std::function<void(Json&)> editReport_;
    std::atomic<int> garbled_{ 0 };
    TestTcpServer server_;
};

static void TestGarbledAnswers() {
    Rig rig(10);
    GarblingProxy proxy(rig.emulator.Port());
    rig.port = proxy.Port();
    AcquiringReply lost;
    const auto breakAndReopen = [&] {
        proxy.Garble({}, {});
        const bool opened = rig.Reopen();
        lost = rig.BreakAndClose("Purchase", "S04", [&] { return rig.driver.Purchase(1.0); });
        return opened && IsPending(lost, "STOPPED") && rig.AwaitStatus("S00") && rig.Reopen();
    };

    bool ready = breakAndReopen();
    proxy.Garble({ "GetResultByUid" }, {});
    AcquiringReply env = Inquired(rig.driver, lost);
    CHECK(ready && proxy.Garbled() == 1 && IsSettled(env, AcquiringVerdict::Approved, "OK"),
          "О31: за номером не розібрано, останній - свій схвалений: approved з першої спроби");
    env = rig.driver.Purchase(1.0);
    CHECK(env.ok && !env.payload["receiptText"].get<std::string>().empty() && proxy.Garbled() == 2,
          "О31: те саме в ході команди - OK");

    ready = breakAndReopen();
    proxy.Garble({ "GetResultByUid" }, { "GetLastResult" });
    const int garbled = proxy.Garbled();
    const auto first = Clock::now();
    const bool early = IsPending(Inquired(rig.driver, lost), "STOPPED") && MsSince(first) < rig.timings.unusableMs
        && proxy.Garbled() == garbled + 2;
    WaitFor([&] { env = Inquired(rig.driver, lost); return !IsPending(env, "STOPPED"); });
    CHECK(ready && early && IsSettled(env, AcquiringVerdict::Review, "BAD_RESPONSE") && NoFields(env.judgement)
          && MsSince(first) >= rig.timings.unusableMs, "О31: обидві нерозібрані 8 с - BAD_RESPONSE, раніше «очікує»");
    proxy.Garble({}, {});
    const int purchases = rig.emulator.Count("Purchase");
    CHECK(rig.driver.Purchase(1.0).ok && rig.emulator.Count("Purchase") == purchases + 1, "О31: після BAD_RESPONSE наступна оплата йде");
}

static void TestReports() {
    {
        Rig rig;
        const bool paid = rig.driver.Purchase(1.0).ok;
        const AcquiringReply env = rig.driver.Audit();
        const Json asked = { { "merchantId", "MERCHANT0000001" }, { "isDetailReport", true } };
        CHECK(paid && env.ok && Has(env.payload.value("receipt", ""), "Оплати: 1, 1.00 грн")
              && rig.LastParams("XReport") == asked,
              "О20: X-звіт - підсумки після XReport, не порожній чек звіту");
    }
    // О39: чи робити звірку під невідомою долею, вирішує 1С.
    Rig rig(10);
    const AcquiringReply lost = rig.BreakAndClose("Purchase", "S04", [&] { return rig.driver.Purchase(1.0); });
    const bool ready = rig.AwaitStatus("S00") && rig.Reopen();
    const AcquiringReply done = rig.driver.DayTotals();
    CHECK(ready && IsPending(lost, "STOPPED") && done.ok && rig.emulator.Count("ZReport") == 1
          && rig.emulator.Count("GetResultByUid") == 0 && Has(done.payload.value("receipt", ""), "Оплати: 1, 1.00 грн"),
          "О39: доля «очікує» - звірка йде з першого виклику, один ZReport");

    // Помилка до команди стала: та сама на обох читаннях.
    GarblingProxy proxy(rig.emulator.Port());
    proxy.EditReports([reads = 0](Json& report) mutable {
        if (++reads <= 2) report = { { "method", "GetLastReport" }, { "error", true }, { "errorCode", "E05" } };
    });
    rig.port = proxy.Port();
    const bool reopened = rig.Reopen();
    const AcquiringReply after = rig.driver.Audit();
    CHECK(reopened && after.ok && rig.emulator.Count("XReport") == 1, "Звіт: стала помилка до команди - команда йде, новий - успіх");
}

/// О5, О6, О26 і звірка без нового звіту чекають повних лімітів, тож ідуть паралельно з рештою.
struct SlowResult {
    AcquiringReply env, later;
    int took = 0;
    std::string status;
    int receipts = 0;
};
static SlowResult RunSlow(int number) {
    Rig rig;
    SlowResult r;
    if (number == 6) rig.emulator.SetOutcome(Outcome::StayInBank);
    if (number == 26) rig.emulator.SetSilent("GetLastResult", true);
    const auto started = Clock::now();
    if (number >= 40) {
        // 40 - порожня зміна: GetLastReport після ZReport той самий, що й до нього. 41 - звіт новий, але це X-звіт.
        // 42 - перше читання до команди дало помилку, далі весь час старий Z-звіт.
        GarblingProxy proxy(rig.emulator.Port());
        if (number == 41) {
            proxy.EditReports([](Json& report) {
                Json& params = report["params"];
                if (params.value("originalTrnName", "") == "ZReport") params["originalTrnName"] = "XReport";
            });
            rig.port = proxy.Port();
            if (!rig.driver.Purchase(1.0).ok || !rig.Reopen()) return r;
        }
        if (number == 42) {
            proxy.EditReports([reads = 0](Json& report) mutable {
                report["params"] = { { "originalTrnName", "ZReport" }, { "totalSaleCount", "1" }, { "totalSaleAmount", "100" } };
                if (++reads == 1) { report["error"] = true; report["errorCode"] = "E05"; }
            });
            rig.port = proxy.Port();
            if (!rig.Reopen()) return r;
        }
        r.env = rig.driver.DayTotals();
        r.took = MsSince(started);
        r.status = rig.emulator.Status();
        r.receipts = rig.emulator.Count("ZReport");
        return r;
    }
    rig.Begin(1.0);
    if (number == 5) {
        rig.AwaitStatus("S04");
        rig.emulator.SetOnline(false);
    }
    r.env = rig.AwaitResult();
    r.took = MsSince(started);
    r.status = rig.emulator.Status();
    r.receipts = rig.emulator.Count("GetLastReceipt");
    rig.emulator.SetOnline(true);
    if (number == 5) WaitFor([&] { r.later = Inquired(rig.driver, r.env); return !IsPending(r.later, "DISCONNECTED"); });
    return r;
}

static void CheckSlow(std::future<SlowResult> offline, std::future<SlowResult> stuck, std::future<SlowResult> silent,
                      std::future<SlowResult> sameReport, std::future<SlowResult> otherReport,
                      std::future<SlowResult> oldReport) {
    const EcrSsiTimings t = Scaled(20);
    const SlowResult five = offline.get();
    CHECK(IsPending(five.env, "DISCONNECTED") && five.took >= t.offlineMs && five.took < t.operationMs, "О5: термінал недосяжний до ліміту - «очікує», DISCONNECTED");
    CHECK(five.status == "S00" && IsSettled(five.later, AcquiringVerdict::Approved, "OK"), "О5: знову на зв'язку - approved");
    const SlowResult six = stuck.get();
    CHECK(IsPending(six.env, "TIMEOUT") && six.status == "S04" && six.took >= t.operationMs, "О6: увесь ліміт у S04 - «очікує», TIMEOUT");
    const SlowResult last = silent.get();
    CHECK(last.env.ok && last.env.payload["receiptText"] == "" && last.receipts == 0 && last.took >= t.operationMs,
          "О26: GetLastResult мовчить до кінця ліміту - OK без чека");
    const SlowResult report = sameReport.get();
    CHECK(!report.env.ok && report.env.code == "TIMEOUT" && Has(report.env.description, "Результат звірки невідомий")
          && report.receipts == 1 && report.status == "S00" && report.took >= t.operationMs,
          "Звірка: GetLastReport після ZReport не змінився - невідомо, не успіх");
    const SlowResult other = otherReport.get();
    CHECK(!other.env.ok && other.env.code == "TIMEOUT" && Has(other.env.description, "Результат звірки невідомий")
          && other.receipts == 1, "Звірка: новий звіт - чужий XReport - невідомо, не успіх");
    const SlowResult old = oldReport.get();
    CHECK(!old.env.ok && old.env.code == "TIMEOUT" && Has(old.env.description, "Результат звірки невідомий")
          && old.receipts == 1, "Звірка: до команди тимчасова помилка, далі старий Z-звіт - невідомо, не успіх");
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--journal") {   // лише сценарії з журналом
        TestPollFolding();
        TestSlowJournal();
        std::printf("\n%s (FAIL: %d)\n", g_failed ? "FAILED" : "OK", g_failed.load());
        return g_failed ? 1 : 0;
    }
    LiveRun run;
    CHECK(run.Load(SSI_LIVE_RUN_DIR), "Еталон прогону читається");
    TestRunFrames(run);
    TestRunRequests(run);
    TestFramer();
    TestMoney();
    TestReceipt(run);
    TestClassifier();
    TestNegativeControl(run);
    TestAck(run);
    TestLookup(run);
    TestSearch(run);
    TestResultCategories(run);
    TestJudgement(run);
    TestTotals(run);
    TestDeepNesting();
    TestLinkThreads();
    TestLinkReset();
    TestLinkReconnect();
    TestPollFolding();    // журнал один на процес: сценарії з ним - до фонових
    TestSlowJournal();

    auto offline = std::async(std::launch::async, RunSlow, 5);
    auto stuck = std::async(std::launch::async, RunSlow, 6);
    auto silent = std::async(std::launch::async, RunSlow, 26);
    auto sameReport = std::async(std::launch::async, RunSlow, 40);
    auto otherReport = std::async(std::launch::async, RunSlow, 41);
    auto oldReport = std::async(std::launch::async, RunSlow, 42);
    TestPurchase();
    TestRefusedAndInput();
    TestVoidDecision();
    TestLostReply();
    TestNotFound();
    TestDuplicate();
    TestContradictory();
    TestPartial();
    TestInterrupted();
    TestPreviousOperation();
    TestExclusive();
    TestTargets();
    TestMaturity();
    TestUnusableAnswers();
    TestGarbledAnswers();
    TestReports();
    CheckSlow(std::move(offline), std::move(stuck), std::move(silent), std::move(sameReport), std::move(otherReport),
              std::move(oldReport));
    std::printf("\n%s (FAIL: %d)\n", g_failed ? "FAILED" : "OK", g_failed.load());
    return g_failed ? 1 : 0;
}
