// ecr_ssijson_selftest - кадрувальник, кодек, класифікатор, суми й чек SSI JSON на фікстурах
// tests/data/ssi, без 1С і без термінала. pch тут НЕ підключаємо.
#include "../src/drivers/ecr_ssijson/SsiFramer.h"
#include "../src/drivers/ecr_ssijson/SsiCodec.h"
#include "../src/drivers/ecr_ssijson/SsiClassifier.h"
#include "../src/drivers/ecr_ssijson/SsiMoney.h"
#include "../src/drivers/ecr_ssijson/SsiReceipt.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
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

int main() {
    const std::vector<Fixture> fixtures = LoadFixtures();
    TestFixtureFrames(fixtures);
    TestFixtureRequests(fixtures);
    TestFramer();
    TestMoney();
    TestReceipt(fixtures);
    TestClassifier();
    TestNegativeControl(fixtures);
    std::printf("\n%s (FAIL: %d)\n", g_failed ? "FAILED" : "OK", g_failed);
    return g_failed ? 1 : 0;
}
