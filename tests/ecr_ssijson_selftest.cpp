// ecr_ssijson_selftest - кадрувальник, кодек, класифікатор, суми, чек і вердикт SSI JSON на фікстурах
// tests/data/ssi і зв'язок SsiLink на loopback, без 1С і без термінала. pch тут НЕ підключаємо.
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
#include "support/SsiTerminalEmulator.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static int g_failed = 0;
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

struct Fixture {
    std::string name;
    Json steps;
};

static std::vector<Fixture> LoadFixtures() {
    std::vector<Fixture> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(std::filesystem::u8path(SSI_FIXTURES_DIR), ec)) {
        if (e.path().extension() != ".json") continue;
        std::ifstream in(e.path(), std::ios::binary);
        Json j = Json::parse(in, nullptr, false);
        const bool ok = !j.is_discarded() && j.contains("steps");
        if (!ok) CHECK(false, "Фікстура читається: " + e.path().filename().u8string());
        else out.push_back({ e.path().filename().u8string(), j["steps"] });
    }
    std::sort(out.begin(), out.end(), [](const Fixture& a, const Fixture& b) { return a.name < b.name; });
    return out;
}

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

// Вердикт п. 1 по кроках однієї фікстури.
struct FrameCheck {
    bool ok = true;
    int frames = 0;
    int broken = 0;
};

static FrameCheck CheckStepFrames(const Json& steps) {
    FrameCheck r;
    for (const auto& step : steps) {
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

static void TestFixtureFrames(const std::vector<Fixture>& fixtures) {
    int frames = 0, broken = 0;
    for (const auto& f : fixtures) {
        const FrameCheck r = CheckStepFrames(f.steps);
        frames += r.frames;
        broken += r.broken;
        CHECK(r.ok, "1. Кадри фікстури: " + f.name);
    }
    CHECK(frames > 0, "1. Опрацьовано кадрів: " + std::to_string(frames));
    CHECK(broken == 2, "1. Навмисно битих кадрів (не віддаються): " + std::to_string(broken));
}

static void TestFixtureRequests(const std::vector<Fixture>& fixtures) {
    int requests = 0, broken = 0;
    for (const auto& f : fixtures) {
        bool ok = true;
        for (const auto& step : f.steps) {
            if (step.value("ev", "") != "tx" || !step.contains("json") || !step.contains("hex")) continue;
            const Bytes frame = FromHex(step["hex"].get<std::string>());
            if (IsBrokenFrame(frame)) { ++broken; continue; }
            const Json& q = step["json"];
            SsiFramer framer;
            const Json params = q.contains("params") ? q["params"] : Json(nullptr);
            ok = ok && framer.Wrap(SsiCodec::Request(q["method"].get<std::string>(), params)) == frame;
            ++requests;
        }
        CHECK(ok, "2. Запити фікстури: " + f.name);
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
}

static void TestReceipt(const std::vector<Fixture>& fixtures) {
    std::string receipt;
    for (const auto& f : fixtures) {
        if (f.name != "purchase_ok.json") continue;
        for (const auto& step : f.steps) {
            if (step.value("ev", "") != "rx" || !step.contains("json")) continue;
            const SsiResponse r = SsiCodec::Parse(FromString(step["json"].dump()));
            if (r.valid && r.method == "GetLastReceipt" && r.params.contains("receipt"))
                receipt = r.params["receipt"].get<std::string>();
        }
    }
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
        "Номер картки:   400000******0001\n"
        "     Безконтактна операція\n"
        "A0000000031010\n"
        "Термінал №:         Торговець №:\n"
        " TERM0001        MERCHANT0000001\n"
        "        18/12/2026 16:31\n"
        "Код авторизації:          A00001\n"
        "Номер чеку:               000102\n"
        "Номер операції:     900000000001\n"
        "       ОПЕРАЦІЮ СХВАЛЕНО\n"
        "\n"
        "          Чек торговця\n"
        "S/N SN00000001 Версія 2.2.00.086\n";
    CHECK(SsiReceiptToText(receipt) == expected, "5. Чек purchase_ok - точний текст");
    const std::string xml = "<slip><line>1.00</line></slip>";
    CHECK(SsiReceiptToText(xml) == xml, "5. Не JSON - як є");
    CHECK(SsiReceiptToText("").empty(), "5. Порожній - порожній");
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

static void TestNegativeControl(const std::vector<Fixture>& fixtures) {
    Json steps = Json::array();
    for (const auto& f : fixtures)
        if (f.name == "purchase_ok.json") steps = f.steps;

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

/// Повідомлення кроку фікстури; немає - порожній об'єкт, з якого вийде valid=false.
static Json StepJson(const std::vector<Fixture>& fixtures, const std::string& name, std::size_t step) {
    for (const auto& f : fixtures)
        if (f.name == name + ".json" && step < f.steps.size() && f.steps[step].contains("json"))
            return f.steps[step]["json"];
    CHECK(false, "Крок фікстури є: " + name + " " + std::to_string(step));
    return Json::object();
}

static SsiResponse Response(const Json& message) { return SsiCodec::Parse(FromString(message.dump())); }

/// Те, що віддав би SsiLink: придатна відповідь.
static SsiAskResult Answer(const SsiResponse& r) { return { SsiAskStatus::Answer, r }; }
static const SsiAskResult kSilence{ SsiAskStatus::NoAnswer, {} };
static const SsiAskResult kBadResponse{ SsiAskStatus::BadResponse, {} };

/// intent за запитом фікстури; для скасування rrn вихідної оплати задає сам тест.
static AcquiringIntent IntentOf(const Json& request) {
    AcquiringIntent intent;
    intent.method = request["method"].get<std::string>();
    TrySsiAmountFromWire(request["params"].value("transAmount", ""), intent.amount);
    intent.fields = { { "transactionUid", request["params"]["transactionUid"].get<std::string>() },
                      { "rrn", "" }, { "approvalCode", "" }, { "invoiceNumber", "" },
                      { "merchantId", "MERCHANT0000001" }, { "merchantIndex", "" } };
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

static void TestAck(const std::vector<Fixture>& fixtures) {
    const auto ack = [&](const char* name, std::size_t step) {
        return SsiClassifyAck(Answer(Response(StepJson(fixtures, name, step))));
    };
    const auto rejected = [](const SsiAckVerdict& v, const char* code, const char* deviceCode) {
        return v.ack == SsiAck::Rejected && !v.envelope.ok && v.envelope.code == code
            && v.envelope.deviceCode == deviceCode && v.envelope.source == "terminal";
    };
    CHECK(ack("purchase_ok", 6).ack == SsiAck::Accepted, "8. Команду прийнято");
    CHECK(SsiClassifyAck(kSilence).ack == SsiAck::Unknown && SsiClassifyAck(kBadResponse).ack == SsiAck::Unknown,
          "8. Відповіді на команду немає або вона непридатна - доля невідома");
    CHECK(ack("duplicate_uid", 6).ack == SsiAck::Duplicate, "8. E22 - не відмова");
    CHECK(rejected(ack("void_ok_and_rejected", 26), "TERMINAL_ERROR", "E21"), "8. E21 на скасування - TERMINAL_ERROR");
    CHECK(rejected(ack("purchase_rejected", 6), "BAD_INPUT", "E07"), "8. E07 - BAD_INPUT");
    Json refusal = StepJson(fixtures, "purchase_rejected", 6);
    refusal["errorCode"] = "E19";
    CHECK(rejected(SsiClassifyAck(Answer(Response(refusal))), "BAD_INPUT", "E19"), "8. E19 - BAD_INPUT");
    refusal["errorCode"] = "E06";
    CHECK(rejected(SsiClassifyAck(Answer(Response(refusal))), "DEVICE_BUSY", "E06"), "8. E06 - DEVICE_BUSY");
}

static void TestLookup(const std::vector<Fixture>& fixtures) {
    const AcquiringIntent paid = IntentOf(StepJson(fixtures, "purchase_ok", 5));
    const auto look = [&](const AcquiringIntent& intent, const char* name, std::size_t step) {
        return SsiClassifyLookup(intent, Answer(Response(StepJson(fixtures, name, step)))).kind;
    };
    CHECK(look(paid, "purchase_ok", 18) == SsiLookup::Own, "9. Свій запис");
    CHECK(look(paid, "purchase_ok", 4) == SsiLookup::None, "9. Чужий номер з E12 - запису немає");
    CHECK(look(IntentOf(StepJson(fixtures, "card_timeout", 5)), "card_timeout", 16) == SsiLookup::Own,
          "9. E21 із нашим номером - свій запис");
    CHECK(look(paid, "find_by_uid", 2) == SsiLookup::None && look(paid, "read_only", 16) == SsiLookup::None,
          "9. E21 без запису й E20 - запису немає");

    AcquiringIntent noUid = paid;
    noUid.method = "Echo";
    noUid.fields["transactionUid"] = "";
    CHECK(look(paid, "echo_overwrites", 14) == SsiLookup::None && look(noUid, "echo_overwrites", 14) == SsiLookup::None,
          "9. Запис Echo без номера - ніколи не свій");

    AcquiringIntent otherMethod = paid;
    otherMethod.method = "Void";
    CHECK(look(otherMethod, "purchase_ok", 18) == SsiLookup::UidTaken, "9. Наш номер, інший метод - не свій");

    Json error = StepJson(fixtures, "find_by_uid", 2);
    error["errorCode"] = "E05";
    const auto unusable = [&](const SsiAskResult& reply, const char* code) {
        const SsiLookupVerdict v = SsiClassifyLookup(paid, reply);
        return v.kind == SsiLookup::Unusable && v.code == code;
    };
    CHECK(unusable(Answer(Response(error)), "E05"), "9. Інший код - ні «є», ні «немає»");
    CHECK(unusable(kBadResponse, "BAD_RESPONSE")
          && unusable(Answer(Response(StepJson(fixtures, "purchase_ok", 6))), "BAD_RESPONSE"),
          "9. Не розібрано; ні запису, ні коду - BAD_RESPONSE");
    CHECK(unusable(Answer(Changed(StepJson(fixtures, "purchase_ok", 18), { { "originalTrnName", nullptr } })), "BAD_RESPONSE")
          && unusable(Answer(Changed(error, { { "transactionUid", "uid-000000000012" } })), "E05"),
          "9. Наш номер без методу - не «немає»");
    error["errorCode"] = "E06";
    CHECK(SsiClassifyLookup(paid, Answer(Response(error))).kind == SsiLookup::NoAnswer
          && SsiClassifyLookup(paid, kSilence).kind == SsiLookup::NoAnswer, "9. E06 і тиша - без відповіді");
}

static void TestSearch(const std::vector<Fixture>& fixtures) {
    const AcquiringIntent paid = IntentOf(StepJson(fixtures, "purchase_ok", 5));
    const Json ownJson = StepJson(fixtures, "purchase_ok", 18);
    const SsiAskResult own = Answer(Response(ownJson));
    const SsiAskResult foreign = Answer(Response(StepJson(fixtures, "echo_overwrites", 14)));
    const SsiAskResult absent = Answer(Response(StepJson(fixtures, "find_by_uid", 2)));
    const SsiAskResult failed = Answer(Changed(ownJson, { { "error", true }, { "transactionResult", "FAILED" }, { "responseCode", "" } }));
    Json errorJson = StepJson(fixtures, "find_by_uid", 2);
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

    AcquiringIntent cancel = paid;
    cancel.method = "Void";
    CHECK(SsiJudgeSearch(cancel, own, foreign, SsiAck::Duplicate).kind == SsiLookup::UidTaken
          && SsiJudgeSearch(cancel, own, foreign, SsiAck::Unknown).kind == SsiLookup::None,
          "10. Номер іншої операції - лише за доведеного E22");
}

/// Категорія однакова в синхронному результаті й у знімку; UNKNOWN_OUTCOME - «доля невідома» з фактами.
static bool HasCategory(const AcquiringIntent& intent, const SsiResponse& r, const std::string& code,
                        const std::string& deviceCode, SsiAck ack = SsiAck::Accepted) {
    const AcquiringOutcome o = SsiOutcomeOf(intent, r, ack, "чек");
    const AcquiringResolution s = SsiResolutionOf(intent, r, ack);
    const bool approved = code == "OK";
    const bool same = r.valid && s.factsOk && s.terminalIdle && s.factsCode == code && s.facts["approved"] == approved
        && s.facts["partial"] == (SsiIsSuccess(r) && !approved) && (SsiIsSuccess(r) || NoRequisites(s.facts));
    if (code == "UNKNOWN_OUTCOME")
        return same && !o.known && o.reason.empty() && o.resolution && o.resolution->factsCode == code
            && o.resolution->facts == s.facts && !o.description.empty();
    return same && o.known && o.envelope.code == code && o.envelope.deviceCode == deviceCode
        && o.envelope.ok == (approved || code == "PARTIAL_APPROVED")
        && (o.envelope.ok || NoRequisites(o.envelope.payload));
}

static void TestResultCategories(const std::vector<Fixture>& fixtures) {
    const Json okJson = StepJson(fixtures, "purchase_ok", 18);
    const AcquiringIntent paid = IntentOf(StepJson(fixtures, "purchase_ok", 5));
    AcquiringIntent cancel = IntentOf(StepJson(fixtures, "void_ok_and_rejected", 5));
    cancel.fields["rrn"] = "900000000001";
    const Json cancelJson = StepJson(fixtures, "void_ok_and_rejected", 16);

    CHECK(HasCategory(paid, Response(okJson), "OK", "00"), "11. purchase_ok - OK");
    CHECK(HasCategory(cancel, Response(cancelJson), "OK", "00"), "11. void_ok - OK");
    CHECK(HasCategory(IntentOf(StepJson(fixtures, "refund_by_auth_ok", 5)),
                      Response(StepJson(fixtures, "refund_by_auth_ok", 16)), "OK", "00"), "11. refund_by_auth_ok - OK");
    CHECK(HasCategory(IntentOf(StepJson(fixtures, "duplicate_uid", 5)),
                      Response(StepJson(fixtures, "duplicate_uid", 8)), "OK", "00", SsiAck::Duplicate), "11. duplicate_uid - OK після E22");
    CHECK(HasCategory(IntentOf(StepJson(fixtures, "card_timeout", 5)),
                      Response(StepJson(fixtures, "card_timeout", 16)), "TERMINAL_ERROR", "E21"),
          "11. card_timeout - TERMINAL_ERROR, чужого чека немає");
    CHECK(HasCategory(IntentOf(StepJson(fixtures, "interrupt", 5)),
                      Response(StepJson(fixtures, "interrupt", 16)), "CANCELLED_ON_TERMINAL", "E12"), "11. interrupt - CANCELLED_ON_TERMINAL");
    CHECK(HasCategory(IntentOf(StepJson(fixtures, "no_internet", 5)),
                      Response(StepJson(fixtures, "no_internet", 18)), "TERMINAL_ERROR", "E10"), "11. no_internet - TERMINAL_ERROR");

    const nlohmann::json ok = SsiOutcomeOf(paid, Response(okJson), SsiAck::Accepted, "чек").envelope.payload;
    CHECK(ok == nlohmann::json({ { "amount", "1.00" }, { "rrn", "900000000001" }, { "approvalCode", "A00001" },
                                 { "invoiceNumber", "000102" }, { "responseCode", "00" }, { "operation", "Purchase" },
                                 { "transactionUid", "uid-000000000012" }, { "pan", "400000******0001" },
                                 { "receiptText", "чек" } }), "11. Конверт успіху");
    CHECK(SsiResolutionOf(paid, Response(okJson), SsiAck::Accepted).facts
          == nlohmann::json({ { "amount", "1.00" }, { "rrn", "900000000001" }, { "approvalCode", "A00001" },
                              { "invoiceNumber", "000102" }, { "date", "18/12/2026" }, { "time", "16:31:02" },
                              { "responseCode", "00" }, { "transactionResult", "APPROVED_ONLINE" }, { "approved", true },
                              { "partial", false }, { "operation", "Purchase" }, { "transactionUid", "uid-000000000012" },
                              { "merchant", "MERCHANT0000001" }, { "pan", "400000******0001" } }), "11. facts успіху");

    // Рядки §5.3.7, яких у записі немає, - на зміненій копії.
    struct Row { const char* name; Json changes; const char* code; const char* deviceCode; SsiAck ack = SsiAck::Accepted; };
    const Row rows[] = {
        { "сума менша", { { "transAmount", "50" } }, "PARTIAL_APPROVED", "00" },
        { "сума менша після E22", { { "transAmount", "50" } }, "UNKNOWN_OUTCOME", "", SsiAck::Duplicate },
        { "сума менша, команду не підтверджено", { { "transAmount", "50" } }, "UNKNOWN_OUTCOME", "", SsiAck::Unknown },
        { "повна сума, команду не підтверджено", Json::object(), "OK", "00", SsiAck::Unknown },
        { "сума більша", { { "transAmount", "200" } }, "UNKNOWN_OUTCOME", "" },
        { "сума числом", { { "transAmount", 100 } }, "UNKNOWN_OUTCOME", "" },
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
    CHECK(part["partial"] == true && part["approvedAmount"] == "0.50" && part["requestedAmount"] == "1.00"
          && part["invoiceNumber"] == "000102", "11. Конверт PARTIAL_APPROVED");
    for (const bool error : { false, true }) {
        const SsiResponse declined = Changed(okJson, { { "error", error }, { "transactionResult", "DECLINED_ONLINE" },
                                                       { "responseCode", "05" } });
        CHECK(SsiOutcomeOf(paid, declined, SsiAck::Accepted, "").envelope.payload.contains("protocolViolation") == !error
              && SsiResolutionOf(paid, declined, SsiAck::Accepted).facts.contains("protocolViolation") == !error,
              std::string("11. protocolViolation у конверті й facts: error:") + (error ? "true - немає" : "false - є"));
    }
}

static void TestGateText(const std::vector<Fixture>& fixtures) {
    const auto has = [](const std::string& s, const char* part) { return s.find(part) != std::string::npos; };
    AcquiringIntent intent = IntentOf(StepJson(fixtures, "purchase_ok", 5));
    const Json okJson = StepJson(fixtures, "purchase_ok", 18);

    CHECK(has(SsiGateText(intent, nullptr), "ще з'ясовується"), "12. Гейт: ще невідомо");
    AcquiringResolution r = SsiResolutionOf(intent, Response(okJson), SsiAck::Accepted);
    const std::string approved = SsiGateText(intent, &r);
    CHECK(has(approved, "СХВАЛЕНО") && has(approved, "1.00") && has(approved, "000102") && !has(approved, "овтор"),
          "12. Гейт: схвалено - сума, чек, без «повторіть»");

    r = SsiResolutionOf(intent, Changed(okJson, { { "error", true }, { "transactionResult", "FAILED" }, { "responseCode", "" } }), SsiAck::Accepted);
    const std::string purchase = SsiGateText(intent, &r);
    intent.method = "Refund";
    const std::string refund = SsiGateText(intent, &r);
    intent.method = "Void";
    const std::string cancel = SsiGateText(intent, &r);
    CHECK(has(purchase, "гроші не списано") && has(purchase, "Повторіть"), "12. Гейт: неуспішна оплата");
    CHECK(has(refund, "гроші не повернуто") && !has(refund, "не списано"), "12. Гейт: неуспішне повернення");
    CHECK(has(cancel, "вона чинна") && !has(cancel, "не списано"), "12. Гейт: неуспішне скасування - оплата чинна");

    intent.method = "Purchase";
    const AcquiringResolution unclear[] = {
        SsiResolutionOf(intent, Changed(okJson, { { "transAmount", "50" } }), SsiAck::Accepted),
        SsiResolutionOf(intent, Changed(okJson, { { "error", true } }), SsiAck::Accepted),
        SsiResolutionOf(intent, Changed(okJson, { { "transactionResult", "DECLINED_ONLINE" }, { "responseCode", "05" } }), SsiAck::Accepted),
        SsiNotFoundResolution(true), SsiNotFoundResolution(false), SsiCodeResolution("E05") };
    const char* codes[] = { "PARTIAL_APPROVED", "UNKNOWN_OUTCOME", "BANK_DECLINED", "NOT_FOUND", "TARGET_CHANGED", "E05" };
    for (std::size_t i = 0; i < std::size(codes); ++i) {
        const std::string text = SsiGateText(intent, &unclear[i]);
        CHECK(unclear[i].factsCode == codes[i] && has(text, "Перевірте операцію на терміналі") && !has(text, "Повторіть"),
              std::string("12. Гейт: перевірити на терміналі - ") + codes[i]);
    }
}

static void TestMaskAndTotals(const std::vector<Fixture>& fixtures) {
    const Json report = StepJson(fixtures, "x_report", 8);
    const std::string masked = SsiMaskForLog(report.dump());
    CHECK(report.dump().find("400000******0001") != std::string::npos && masked.find("******") == std::string::npos
          && masked.find("4000000000000001") != std::string::npos, "13. x_report: pan у transactions[] замасковано");

    const std::string own = R"({"method":"M","params":{"pan":"4000001234560001","list":[[{"pan":4000001234560001,)"
        R"("track2":"4000001234560001=2512","cardHolderName":"IVAN П'ЯТИЙ","firstName":"Іван","familyName":["Ko"]}]],)"
        R"("receipt":"4000001234560001"}})";
    CHECK(SsiMaskForLog(own) ==
          R"({"method":"M","params":{"pan":"4000000000000001","list":[[{"pan":"4000000000000001",)"
          R"("track2":"0000000000000000=0000","cardHolderName":"AAAA A'AAAA","firstName":"AAAA","familyName":["AA"]}]],)"
          R"("receipt":"<16 байтів>"}})", "13. Маскування на всіх рівнях, чек - лише довжина");
    CHECK(SsiMaskForLog("pan=4000001234560001") == "не розібрано <20 байтів>", "13. Не JSON - лише довжина");
    CHECK(SsiMaskForLog(R"({"PAN":"4000001234560001","maskedPan":"4000001234560001","Track1":"B40=IVAN","track3Data":"99",)"
                        R"("CARDHOLDER":"IVAN","Receipt":"4000"})") ==
          R"({"PAN":"4000000000000001","maskedPan":"4000000000000001","Track1":"A00=AAAA","track3Data":"00",)"
          R"("CARDHOLDER":"AAAA","Receipt":"<4 байтів>"})", "13. Маскування: регістр і варіанти назв");

    CHECK(SsiReportTotalsText(report["params"]) ==
          "Оплати: 7, 7.00 грн\nПовернення: 1, 1.00 грн\nСкасування: 6, 6.00 грн\n"
          "Видача готівки: 0, 0.00 грн\nПлатежі: 0, 0.00 грн\nЗавершення авторизації: 0, 0.00 грн",
          "14. Підсумки x_report");
    CHECK(SsiReportTotalsText({ { "totalSaleCount", 7 }, { "totalVoidAmount", "600" }, { "totalNew", "1" } })
          == "Скасування: 6.00 грн", "14. Невідомі й чужого типу ключі пропущено");
}

static void TestInterruptStates() {
    bool ok = true;
    for (const char* s : { "S00", "S01", "S02", "S03", "S04", "S05", "S06", "S07", "S08", "S99", "" }) {
        const std::string status = s;
        ok = ok && SsiCanInterrupt(status) == (status == "S02" || status == "S03" || status == "S08");
    }
    CHECK(ok, "15. Interrupt - лише в S02, S03, S08");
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

    /// Порт, на якому ніхто не слухає.
    static int FreePort() {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
        int port = 0;
        closesocket(Bind(port));
        WSACleanup();
        return port;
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
    const int dead = Listener::FreePort();
    SsiLink link(kFast);

    // n перевідкриттів, n невдалих відкриттів і n закриттів з боку слухача.
    const auto cycle = [&](int n) {
        bool ok = true;
        for (int i = 0; i < n; ++i) ok = link.Open(kHost, server.Port()) && ok;
        for (int i = 0; i < n; ++i) ok = !link.Open(kHost, dead) && ok;
        link.Open(kHost, closing.Port());
        for (int i = 0; i < n; ++i) {
            ok = WaitFor([&] { return !link.IsChannelOpen(); }) && ok;
            link.EnsureSession();   // нову сесію слухач теж одразу закриває, тож результат не певний
        }
        link.Close();
        return ok;
    };

    const bool warm = cycle(1);   // перший цикл піднімає службові потоки ОС
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const int before = ProcessThreads();
    const bool ran = cycle(20);
    const bool back = WaitFor([&] { return ProcessThreads() <= before; });
    CHECK(warm && ran && closing.Accepted() >= 22, "17. Цикли відкриттів і закриттів пройшли як задумано");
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

int main() {
    const std::vector<Fixture> fixtures = LoadFixtures();
    TestFixtureFrames(fixtures);
    TestFixtureRequests(fixtures);
    TestFramer();
    TestMoney();
    TestReceipt(fixtures);
    TestClassifier();
    TestNegativeControl(fixtures);
    TestAck(fixtures);
    TestLookup(fixtures);
    TestSearch(fixtures);
    TestResultCategories(fixtures);
    TestGateText(fixtures);
    TestMaskAndTotals(fixtures);
    TestInterruptStates();
    TestDeepNesting();
    TestLinkThreads();
    TestLinkReset();
    TestLinkReconnect();
    std::printf("\n%s (FAIL: %d)\n", g_failed ? "FAILED" : "OK", g_failed);
    return g_failed ? 1 : 0;
}
