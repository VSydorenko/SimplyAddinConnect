//
// @file tests/prro_fs_state_selftest.cpp
// @brief Рівень L-f1 гейта: чиста логіка імітації фіскального сервера ДПС (стан,
//        нумерація, підсумки, збої) і диспозиції MiniHttpServer. Без UAPKI, без 1С.
//        Опис рівня L-f1 — секція L-f1 у run_tests.ps1, docs/integration-1c/uapki.md §9.2.
//        Критерій гейта — exit 0; кожна перевірка друкує [PASS]/[FAIL].
//
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif

#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "support/MiniHttpServer.h"   // winsock2.h — до windows.h
#include "support/MiniHttpClient.h"
#include "support/FiscalServerState.h"
#include "support/FaultPlan.h"
#include "support/PrroFsFixtures.h"

#include <windows.h>

static int g_failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::printf("[FAIL] %s\n", msg); ++g_failures; } \
                              else { std::printf("[PASS] %s\n", msg); } } while(0)

#ifndef PRRO_FS_DATA_DIR
#  define PRRO_FS_DATA_DIR ""
#endif

static const char* kReg1       = "4000000001";
static const char* kReg2       = "4000000002";
static const char* kRegUnknown = "4999999999";

static std::string Fx(const char* name, long long n, const char* reg = kReg1) {
    return prrofs::LoadFixture(PRRO_FS_DATA_DIR, name, n, reg);
}

static prrofs::SubmitResult SubmitFx(prrofs::FiscalServerState& st, const char* name,
                                     long long n, const char* reg = kReg1) {
    const std::string xml = Fx(name, n, reg);
    prrofs::ParsedDoc d;
    std::string err;
    if (xml.empty() || !prrofs::ParseDocument(xml, d, err)) {
        std::printf("[FAIL] фікстура %s не розібралась: %s\n", name, err.c_str());
        ++g_failures;
        prrofs::SubmitResult bad;
        bad.errorCode = -1;
        return bad;
    }
    return st.Submit(d, xml, "2026-09-24T12:00:00+03:00", 1790240400LL);
}

static void TestMoney() {
    std::printf("== Гроші й перекодування ==\n");
    int64_t v = 0;
    CHECK(prrofs::ParseMoney("150.00", v) && v == 15000, "ParseMoney 150.00 -> 15000");
    CHECK(prrofs::ParseMoney("0.05", v) && v == 5, "ParseMoney 0.05 -> 5");
    CHECK(prrofs::ParseMoney("20", v) && v == 2000, "ParseMoney 20 -> 2000");
    CHECK(prrofs::ParseMoney("-1.5", v) && v == -150, "ParseMoney -1.5 -> -150");
    CHECK(!prrofs::ParseMoney("1.234", v) && !prrofs::ParseMoney("abc", v) && !prrofs::ParseMoney("", v),
          "ParseMoney відхиляє три знаки, нечисло й порожнечу");
    CHECK(prrofs::FormatMoney(15000) == "150.00" && prrofs::FormatMoney(-5) == "-0.05"
          && prrofs::FormatMoney(0) == "0.00", "FormatMoney");
    CHECK(prrofs::Utf8ToCp1251("ГОТІВКА") == "\xC3\xCE\xD2\xB2\xC2\xCA\xC0"
          && prrofs::Cp1251ToUtf8("\xC3\xCE\xD2\xB2\xC2\xCA\xC0") == "ГОТІВКА",
          "перекодування UTF-8 <-> windows-1251 (включно з українською І)");
}

static void TestParsing() {
    std::printf("== Розбір документів ==\n");
    prrofs::ParsedDoc d;
    std::string err;
    CHECK(prrofs::ParseDocument(Fx("check_sale_1251.xml", 7), d, err), "check_sale_1251 розібрано");
    CHECK(d.klass == prrofs::DocClass::Check && d.docType == 0 && d.docSubType == 0 && d.orderNum == 7
          && d.cashRegisterNum == kReg1, "заголовок: CHECK, DOCTYPE 0, DOCSUBTYPE 0, ORDERNUM, CASHREGISTERNUM");
    CHECK(d.cashier == "Тестовий Касир", "CASHIER перекодовано з windows-1251 у UTF-8");
    CHECK(d.totalSum == 15000 && d.pays.size() == 2 && !d.pays.empty() && d.pays[0].name == "ГОТІВКА",
          "CHECKTOTAL і CHECKPAY розібрано, PAYFORMNM у UTF-8");
    CHECK(d.taxes.size() == 1 && !d.taxes[0].sign && d.taxes[0].turnoverDiscount == d.taxes[0].turnover,
          "відсутні SIGN=false і TURNOVERDISCOUNT=TURNOVER (припущення імітації: зразки ДПС цих полів не містять)");

    prrofs::ParsedDoc u;
    CHECK(prrofs::ParseDocument(Fx("check_sale_utf8.xml", 3), u, err), "UTF-8 з BOM перед декларацією розібрано (так лежать зразки ДПС)");
    CHECK(u.taxes.size() == 1 && u.taxes[0].sign && u.taxes[0].turnoverDiscount == 9000,
          "наявні SIGN і TURNOVERDISCOUNT узято з документа");

    prrofs::ParsedDoc z;
    CHECK(prrofs::ParseDocument(Fx("zrep_1251.xml", 4), z, err) && z.klass == prrofs::DocClass::ZRep
          && z.orderNum == 4, "ZREP розібрано: клас ZRep, ORDERNUM з ZREPHEAD");

    prrofs::ParsedDoc bad;
    CHECK(!prrofs::ParseDocument("<FOO/>", bad, err), "невідомий корінь — відмова");
    CHECK(!prrofs::ParseDocument("<?xml version=\"1.0\" encoding=\"koi8-u\"?><CHECK/>", bad, err),
          "непідтримуване кодування — відмова");
    CHECK(!prrofs::ParseDocument("<CHECK><CHECKHEAD><ORDERNUM>x</ORDERNUM><CASHREGISTERNUM>1</CASHREGISTERNUM></CHECKHEAD></CHECK>", bad, err),
          "нечисловий ORDERNUM — відмова");
}

static void TestInsertOrderTaxNum() {
    std::printf("== Вставка ORDERTAXNUM ==\n");
    const std::string x = Fx("check_sale_1251.xml", 2);
    const std::string elem = "<ORDERTAXNUM>100000002</ORDERTAXNUM>";
    std::string y;
    CHECK(prrofs::InsertOrderTaxNum(x, "100000002", y), "вставка в чек виконана");
    const size_t xClose = x.find("</CHECKHEAD>");
    const size_t yClose = y.find("</CHECKHEAD>");
    CHECK(yClose != std::string::npos && yClose >= elem.size()
          && y.compare(yClose - elem.size(), elem.size(), elem) == 0,
          "ORDERTAXNUM — останній елемент CHECKHEAD");
    CHECK(xClose != std::string::npos && y.size() == x.size() + elem.size()
          && y.compare(0, xClose, x, 0, xClose) == 0
          && y.compare(yClose, std::string::npos, x, xClose, std::string::npos) == 0,
          "решта байтів не змінена (кодування windows-1251 збережено)");
    std::string z;
    CHECK(prrofs::InsertOrderTaxNum(y, "100000099", z), "повторна вставка виконана");
    size_t count = 0;
    for (size_t p = z.find("<ORDERTAXNUM>"); p != std::string::npos; p = z.find("<ORDERTAXNUM>", p + 1)) ++count;
    CHECK(count == 1 && z.find("<ORDERTAXNUM>100000099</ORDERTAXNUM>") != std::string::npos,
          "наявний ORDERTAXNUM замінено, а не продубльовано");
    CHECK(!prrofs::InsertOrderTaxNum(Fx("zrep_1251.xml", 1), "1", z), "ZREP без CHECKHEAD — відмова");
}

static void TestStateFlow() {
    std::printf("== FiscalServerState: зміна й нумерація ==\n");
    prrofs::FiscalServerState st;
    st.Reset({ { kReg1, 1 }, { kReg2, 10 } });
    const prrofs::RegistrarState* r = st.Find(kReg1);
    CHECK(r && r->nextLocalNum == 1 && !r->shiftOpen && st.Find(kReg2) && st.Find(kReg2)->numLocal == 2,
          "reset: два ПРРО, NextLocalNum із сіду, зміна закрита, порядковий номер");

    prrofs::SubmitResult x = SubmitFx(st, "check_sale_1251.xml", 1);
    CHECK(x.errorCode == prrofs::kShiftNotOpened
          && SubmitFx(st, "check_sale_1251.xml", 7).errorCode == prrofs::kShiftNotOpened,
          "чек при закритій зміні -> 5 ShiftNotOpened, зокрема з хибним номером");
    x = SubmitFx(st, "open_shift_1251.xml", 2);
    CHECK(x.errorCode == prrofs::kCheckLocalNumberInvalid && prrofs::LastNumber(x.errorText) == 1,
          "неправильний номер -> 7, останнє число тексту N = 1");
    CHECK(x.errorText.find("Номер документа повинен дорівнювати") != std::string::npos,
          "текст коду 7 містить фразу споживача");
    CHECK(st.Find(kReg1)->nextLocalNum == 1 && st.Docs().empty(),
          "відхилені документи номер не займають і не зберігаються");
    CHECK(SubmitFx(st, "open_shift_1251.xml", 1, kRegUnknown).errorCode == prrofs::kTransactionsRegistrarAbsent,
          "невідомий ПРРО -> 1 TransactionsRegistrarAbsent");

    x = SubmitFx(st, "open_shift_1251.xml", 1);
    r = st.Find(kReg1);
    CHECK(x.errorCode == prrofs::kOk && x.fiscalNum == "100000001", "відкриття прийнято, перший фіскальний номер 100000001");
    CHECK(r->shiftOpen && r->shiftId == 1 && r->firstLocalNum == 1 && r->nextLocalNum == 2
          && r->openShiftFiscalNum == "100000001" && r->lastFiscalNum == "100000001",
          "стан після відкриття: зміна 1, FirstLocalNum 1, NextLocalNum 2, LastFiscalNum");
    CHECK(r->name == "Тестовий Касир", "Name = CASHIER документа відкриття (UTF-8)");
    CHECK(SubmitFx(st, "open_shift_1251.xml", 2).errorCode == prrofs::kShiftAlreadyOpened,
          "повторне відкриття -> 4 ShiftAlreadyOpened");
    CHECK(SubmitFx(st, "check_sale_1251.xml", 2).errorCode == prrofs::kOk, "чек №2 прийнято");
    CHECK(SubmitFx(st, "close_shift_1251.xml", 3).errorCode == prrofs::kLastDocumentMustBeZRep,
          "закриття без Z-звіту -> 6 LastDocumentMustBeZRep");
    x = SubmitFx(st, "zrep_1251.xml", 3);
    r = st.Find(kReg1);
    CHECK(x.errorCode == prrofs::kOk && r->zRepPresent && !r->shifts.empty()
          && r->shifts.back().zRepFiscalNum == x.fiscalNum, "Z-звіт прийнято, ZRepFiscalNum у зміні");
    CHECK(SubmitFx(st, "zrep_1251.xml", 4).errorCode == prrofs::kZRepAlreadyRegistered,
          "другий Z-звіт -> 8 ZRepAlreadyRegistered");
    x = SubmitFx(st, "close_shift_1251.xml", 4);
    r = st.Find(kReg1);
    CHECK(x.errorCode == prrofs::kOk && !r->shiftOpen && r->lastFiscalNum.empty()
          && !r->shifts.back().closed.empty() && r->shifts.back().closeShiftFiscalNum == x.fiscalNum,
          "закриття: зміна закрита, LastFiscalNum порожній (null), Closed заповнено");

    x = SubmitFx(st, "open_shift_1251.xml", 10, kReg2);
    CHECK(x.errorCode == prrofs::kOk && x.fiscalNum == "100000005",
          "фіскальна нумерація наскрізна між ПРРО (п'ятий прийнятий -> 100000005)");

    const prrofs::StoredDoc* d = st.FindDoc(kReg1, 2);
    CHECK(d && d->originalXml == Fx("check_sale_1251.xml", 2) && d->fiscalNum == "100000002" && d->shiftId == 1,
          "документ №2 збережено побайтово, з фіскальним номером і зміною");
    CHECK(st.FindDocByFiscal(kReg1, "100000002") == d && st.FindDoc(kReg1, 99) == nullptr,
          "пошук за фіскальним номером; неіснуючий -> nullptr");
}

static void TestTotals() {
    std::printf("== FiscalServerState: підсумки зміни ==\n");
    prrofs::FiscalServerState st;
    st.Reset({ { kReg1, 1 } });
    SubmitFx(st, "open_shift_1251.xml", 1);
    const prrofs::ShiftTotals& t0 = st.Find(kReg1)->totals;
    CHECK(t0.real.ordersCount == 0 && t0.real.payForms.empty() && t0.ret.ordersCount == 0 && t0.serviceInput == 0,
          "підсумки відкритої зміни без чеків — нулі");
    const bool allOk =
        SubmitFx(st, "check_sale_1251.xml", 2).errorCode == prrofs::kOk &&
        SubmitFx(st, "check_sale_utf8.xml", 3).errorCode == prrofs::kOk &&
        SubmitFx(st, "check_return_1251.xml", 4).errorCode == prrofs::kOk &&
        SubmitFx(st, "check_deposit_1251.xml", 5).errorCode == prrofs::kOk &&
        SubmitFx(st, "check_issue_1251.xml", 6).errorCode == prrofs::kOk &&
        SubmitFx(st, "check_storno_1251.xml", 7).errorCode == prrofs::kOk;
    CHECK(allOk, "шість чеків різних підтипів прийнято");
    const prrofs::ShiftTotals& t = st.Find(kReg1)->totals;
    CHECK(t.real.ordersCount == 2 && t.real.sum == 25000, "Real: 2 чеки на 250.00 (сторно не враховано)");
    CHECK(t.ret.ordersCount == 1 && t.ret.sum == 4000, "Ret: 1 повернення на 40.00");
    CHECK(t.serviceInput == 50000 && t.serviceOutput == 20000, "ServiceInput 500.00, ServiceOutput 200.00");
    CHECK(t.real.payForms.size() == 2 && t.real.payForms[0].code == 0 && t.real.payForms[0].sum == 20000
          && t.real.payForms[1].code == 1 && t.real.payForms[1].sum == 5000, "PayForm агреговано за парою код + назва");
    CHECK(!t.real.payForms.empty() && t.real.payForms[0].name == "ГОТІВКА", "PayFormName у UTF-8");
    const prrofs::TaxTotal* noSign = nullptr;
    const prrofs::TaxTotal* withSign = nullptr;
    for (const prrofs::TaxTotal& x : t.real.taxes) (x.sign ? withSign : noSign) = &x;
    CHECK(t.real.taxes.size() == 2, "Tax: різний SIGN -> два окремі рядки");
    CHECK(noSign && noSign->turnover == 15000 && noSign->turnoverDiscount == 15000 && noSign->sum == 2500
          && noSign->prc == 2000 && noSign->letter == "А" && noSign->name == "ПДВ",
          "рядок без SIGN: суми, відсоток, літера й назва; TurnoverDiscount = Turnover");
    CHECK(withSign && withSign->turnoverDiscount == 9000 && withSign->sourceSum == 10000,
          "рядок із SIGN: TurnoverDiscount з документа");
}

// Чек часткової сплати: total — вміст CHECKTOTAL після SUM, pay — сума оплати ("" — без
// CHECKPAY), row — вміст рядка товару після COST.
static std::string PartPayXml(long long n, const std::string& total, const std::string& pay,
                              const std::string& row, int subType = 0) {
    return "<CHECK><CHECKHEAD><DOCTYPE>0</DOCTYPE><DOCSUBTYPE>" + std::to_string(subType)
         + "</DOCSUBTYPE><ORDERNUM>" + std::to_string(n) + "</ORDERNUM><CASHREGISTERNUM>" + kReg1
         + "</CASHREGISTERNUM></CHECKHEAD><CHECKTOTAL><SUM>115.00</SUM>" + total + "</CHECKTOTAL>"
         + (pay.empty() ? std::string() : "<CHECKPAY><ROW ROWNUM=\"1\"><PAYFORMCD>0</PAYFORMCD><SUM>" + pay + "</SUM></ROW></CHECKPAY>")
         + "<CHECKBODY><ROW ROWNUM=\"1\"><NAME>T</NAME><COST>115.00</COST>" + row + "</ROW></CHECKBODY></CHECK>";
}

// Очікування — вимір на бойовому ДПС 2026-12-16 (issue #82).
static void TestPartPay() {
    std::printf("== Часткова сплата (PARTPAY*) ==\n");
    prrofs::FiscalServerState st;
    st.Reset({ { kReg1, 1 } });
    SubmitFx(st, "open_shift_1251.xml", 1);
    auto submit = [&st](const std::string& xml) {
        prrofs::ParsedDoc d;
        prrofs::SubmitResult bad;
        bad.errorCode = -1;
        if (!prrofs::ParseDocument(xml, d, bad.errorText)) return bad;
        return st.Submit(d, xml, "2026-12-16T12:00:00+02:00", 1797415200LL);
    };
    auto total = [](const char* type, const char* sum, const char* num) {
        return std::string("<PARTPAYTYPE>") + type + "</PARTPAYTYPE><PARTPAYSUM>" + sum + "</PARTPAYSUM>" + num;
    };
    const char* kNum = "<PARTPAYORDPREPAYNUM>999999999</PARTPAYORDPREPAYNUM>";
    const std::string row15 = "<PARTPAYSUM>15.00</PARTPAYSUM>", row20 = "<PARTPAYSUM>20.00</PARTPAYSUM>";
    auto rejected = [&](const std::string& xml, const char* text, const char* msg) {   // код 9
        const prrofs::SubmitResult r = submit(xml);
        const bool ok = r.errorCode == prrofs::kDocumentValidationError && r.errorText == text
                        && st.Find(kReg1)->nextLocalNum == 2;
        if (!ok) std::printf("  отримано: %d %s\n", r.errorCode, r.errorText.c_str());
        CHECK(ok, msg);
    };
    rejected(PartPayXml(2, total("2", "15.00", "<PARTPAYORDPREPAYNUM></PARTPAYORDPREPAYNUM>"), "15.00", row15),
             "Елемент XML '/CHECK/CHECKTOTAL/PARTPAYORDPREPAYNUM' повинен бути визначеним в документі",
             "тип 2 з порожнім номером передплати -> 9, номер не зайнято");
    rejected(PartPayXml(2, total("1", "15.00", ""), "20.00", row15),
             "Підсумки по формах оплати. Сума по рядкам 20.00 не дорівнює загальній сумі часткової сплати в документі 15.00 з урахуванням суми комісії 0.00",
             "оплата не дорівнює PARTPAYSUM -> 9");
    rejected(PartPayXml(2, total("1", "15.00", ""), "15.00", row20),
             "Розрахована загальна сума часткової сплати 20.00 не дорівнює загальній сумі часткової сплати в документі 15.00",
             "рядкові PARTPAYSUM не дорівнюють підсумковому -> 9");
    rejected(PartPayXml(2, total("1", "15.00", ""), "15.00", row15 + "<DISCOUNTTYPE>0</DISCOUNTTYPE>"),
             "Помилки валідації XML: Error: The element 'ROW' has invalid child element 'DISCOUNTTYPE'. List of possible elements expected: 'COMMENT, EXCISELABELS'.",
             "PARTPAYSUM перед DISCOUNTTYPE -> 9, текст XSD");

    const std::string rnd = "<RNDSUM>0.04</RNDSUM>", noRnd = "<NORNDSUM>25.34</NORNDSUM>", t2530 = total("1", "25.30", "");
    rejected(PartPayXml(2, rnd + noRnd + t2530, "25.30", "<PARTPAYSUM>25.30</PARTPAYSUM>"),
             "Розрахована загальна сума часткової сплати 25.30 не дорівнює загальній сумі часткової сплати в документі 25.34",
             "заокруглення: рядки звіряються з NORNDSUM, а не з PARTPAYSUM");
    rejected(PartPayXml(2, rnd + t2530, "25.30", "<PARTPAYSUM>25.34</PARTPAYSUM>"),
             "Загальна сума 25.30 не дорівнює загальній сумі без заокруглення 0.00 з відрахунком заокруглення 0.04",
             "RNDSUM без NORNDSUM -> 9");
    rejected(PartPayXml(2, "<PARTPAYSUM>15.00</PARTPAYSUM>", "15.00", ""),
             "Елемент XML '/CHECK/CHECKTOTAL/PARTPAYSUM' не може бути визначеним в документі", "PARTPAYSUM без PARTPAYTYPE -> 9");
    rejected(PartPayXml(2, "", "100.00", ""),
             "Підсумки по формах оплати. Сума по рядкам 100.00 не дорівнює загальній сумі в документі 115.00 з урахуванням суми комісії 0.00",
             "звичайний чек: оплата не дорівнює SUM -> 9");
    // Порядок перевірок: XSD -> номер -> вміст.
    CHECK(submit(PartPayXml(9, total("1", "15.00", ""), "20.00", row15)).errorCode == prrofs::kCheckLocalNumberInvalid
          && submit(PartPayXml(9, total("1", "15.00", ""), "15.00", row15 + "<DISCOUNTTYPE>0</DISCOUNTTYPE>")).errorCode
                 == prrofs::kDocumentValidationError,
          "хибний номер: сильніший за вміст (7), слабший за XSD (9)");

    const bool chain = submit(PartPayXml(2, total("1", "15.00", ""), "15.00", row15)).errorCode == prrofs::kOk
        && submit(PartPayXml(3, total("3", "15.00", kNum), "15.00", "")).errorCode == prrofs::kOk
        && submit(PartPayXml(4, total("2", "85.00", kNum), "85.00", "<PARTPAYSUM>85.00</PARTPAYSUM>")).errorCode == prrofs::kOk;
    const prrofs::ShiftTotals& t = st.Find(kReg1)->totals;
    CHECK(chain && t.real.sum == 11500 && t.real.ordersCount == 3, "ланцюг 15 + 15 + 85 -> Real 115.00, 3 чеки (не 345.00)");
    CHECK(submit(PartPayXml(5, total("2", "0.00", kNum), "", "")).errorCode == prrofs::kOk
          && t.real.sum == 11500 && t.real.ordersCount == 4, "остаточний 0.00 без CHECKPAY: сума та сама, чеків +1");
    CHECK(submit(PartPayXml(6, total("1", "15.00", ""), "15.00", row15, 1)).errorCode == prrofs::kOk
          && t.ret.sum == 1500, "повернення передплати -> Ret за PARTPAYSUM");
    CHECK(submit(PartPayXml(7, rnd + noRnd + t2530, "25.30",
                            "<PARTPAYSUM>25.34</PARTPAYSUM>")).errorCode == prrofs::kOk,
          "заокруглення, числа зразка ДПС: рядки = NORNDSUM -> прийнято");
    const int64_t before = t.real.sum;
    CHECK(submit(PartPayXml(8, "<COMMISSION>1.00</COMMISSION>" + total("1", "15.00", ""), "16.00", row15)).errorCode == prrofs::kOk
          && submit(PartPayXml(9, "<COMMISSION>1.00</COMMISSION>" + total("1", "15.00", ""), "15.00", row15)).errorCode == prrofs::kOk
          && t.real.sum == before + 3000 && t.real.commission == 200, "комісія: оплата з нею і без неї прийнята, у Sum не входить");
    // Відвантаження, яке аванс покрив цілком (SMP #122): CHECKPAY немає (кейс вище) або рядок 0.00.
    CHECK(submit(PartPayXml(10, total("2", "0.00", kNum), "0.00", "")).errorCode == prrofs::kOk,
          "відвантаження з PARTPAYSUM 0 і рядком CHECKPAY 0.00 прийнято");
    CHECK(submit(PartPayXml(11, total("2", "15.00", "<PARTPAYORDPREPAYNUM>Платіж 0000-000001 від 18.12.2026</PARTPAYORDPREPAYNUM>"),
                            "15.00", row15)).errorCode == prrofs::kOk,
          "PARTPAYORDPREPAYNUM довільним текстом (аванс не через ПРРО) прийнято");
}

// Звичайний чек (типово продаж на 115.00) з довільним вмістом CHECKPAY.
static std::string SaleXml(long long n, const std::string& payRows, int subType = 0, const std::string& sum = "115.00") {
    return "<CHECK><CHECKHEAD><DOCTYPE>0</DOCTYPE><DOCSUBTYPE>" + std::to_string(subType) + "</DOCSUBTYPE><ORDERNUM>"
         + std::to_string(n) + "</ORDERNUM><CASHREGISTERNUM>" + kReg1 + "</CASHREGISTERNUM></CHECKHEAD><CHECKTOTAL><SUM>"
         + sum + "</SUM></CHECKTOTAL><CHECKPAY>" + payRows + "</CHECKPAY><CHECKBODY><ROW ROWNUM=\"1\"><NAME>T</NAME>"
         + "<COST>" + sum + "</COST></ROW></CHECKBODY></CHECK>";
}

static std::string PayRow(int rowNum, int code, const char* sum, const std::string& paySys = "",
                          const char* name = "КАРТКА") {
    return "<ROW ROWNUM=\"" + std::to_string(rowNum) + "\"><PAYFORMCD>" + std::to_string(code)
         + "</PAYFORMCD><PAYFORMNM>" + name + "</PAYFORMNM><SUM>" + sum + "</SUM>" + paySys + "</ROW>";
}

// Z-звіт: заявлені підсумки; порожній рядок — блок чи поле не пишеться.
struct ZFields {
    std::string realSum = "165.00", realCnt = "2", commission = "2.00", payForms, retSum = "40.00", retCnt = "1",
                retPayForms, in = "500.00", out = "200.00";
    bool        withRet = true;
};

static std::string ZRepXml(long long n, const ZFields& f) {
    std::string x = "<ZREP><ZREPHEAD><ORDERNUM>" + std::to_string(n) + "</ORDERNUM><CASHREGISTERNUM>" + kReg1
                  + "</CASHREGISTERNUM></ZREPHEAD><ZREPREALIZ><SUM>" + f.realSum + "</SUM><ORDERSCNT>" + f.realCnt
                  + "</ORDERSCNT>";
    if (!f.commission.empty()) x += "<TOTALCURRENCYCOMMISSION>" + f.commission + "</TOTALCURRENCYCOMMISSION>";
    if (!f.payForms.empty())   x += "<PAYFORMS>" + f.payForms + "</PAYFORMS>";
    x += "</ZREPREALIZ>";
    if (f.withRet) x += "<ZREPRETURN><SUM>" + f.retSum + "</SUM><ORDERSCNT>" + f.retCnt + "</ORDERSCNT>"
                      + (f.retPayForms.empty() ? std::string() : "<PAYFORMS>" + f.retPayForms + "</PAYFORMS>") + "</ZREPRETURN>";
    return x + "<ZREPBODY><SERVICEINPUT>" + f.in + "</SERVICEINPUT><SERVICEOUTPUT>" + f.out
             + "</SERVICEOUTPUT></ZREPBODY></ZREP>";
}

static void TestPayFormsAndZRep() {
    std::printf("== Повтор форми оплати (#85) і звірка Z-звіту (#83) ==\n");
    prrofs::FiscalServerState st;
    st.Reset({ { kReg1, 1 } });
    SubmitFx(st, "open_shift_1251.xml", 1);
    auto submit = [&st](const std::string& xml) {
        prrofs::ParsedDoc d;
        prrofs::SubmitResult bad;
        bad.errorCode = -1;
        if (!prrofs::ParseDocument(xml, d, bad.errorText)) return bad;
        return st.Submit(d, xml, "2026-12-18T12:00:00+02:00", 1797588000LL);
    };
    auto rejected = [&](const std::string& xml, long long next, const char* text, const char* msg) {   // код 9
        const prrofs::SubmitResult r = submit(xml);
        const bool ok = r.errorCode == prrofs::kDocumentValidationError && r.errorText == text
                        && st.Find(kReg1)->nextLocalNum == next;
        if (!ok) std::printf("  отримано: %d %s\n", r.errorCode, r.errorText.c_str());
        CHECK(ok, msg);
    };

    // #85, виміряно: ключ повтору — пара «код + назва». Суми рівні (115 = 35 + 80), тож відмова — саме за повтором.
    rejected(SaleXml(2, PayRow(1, 1, "35.00") + PayRow(2, 1, "80.00")), 2,
             "Підсумки по формах оплати. Рядок 2. Код і найменування форми оплати не може дублюватись",
             "два рядки CHECKPAY «1 КАРТКА» -> 9, номер повтору «Рядок 2»");
    rejected(SaleXml(2, PayRow(1, 1, "20.00") + PayRow(2, 1, "20.00"), 1, "40.00"), 2,
             "Підсумки по формах оплати. Рядок 2. Код і найменування форми оплати не може дублюватись",
             "повтор пари в чеку повернення -> 9");
    CHECK(submit(SaleXml(2, PayRow(1, 1, "35.00") + PayRow(2, 1, "80.00", "", "ПІСЛЯПЛАТА"))).errorCode == prrofs::kOk,
          "код 1 з різними назвами («КАРТКА», «ПІСЛЯПЛАТА») прийнято");
    CHECK(st.Find(kReg1)->totals.real.payForms.size() == 2, "у підсумках це дві окремі форми, як у X-звіті ДПС");

    // Зміна для Z: продаж 115 вище (КАРТКА 35, ПІСЛЯПЛАТА 80), часткова сплата 15 з комісією 2 (форма 0
    // без назви, 17.00), повернення 40 (ГОТІВКА), внесення 500, видача 200. Реалізація 130.00 / 2 чеки.
    CHECK(SubmitFx(st, "check_return_1251.xml", 3).errorCode == prrofs::kOk
          && SubmitFx(st, "check_deposit_1251.xml", 4).errorCode == prrofs::kOk
          && SubmitFx(st, "check_issue_1251.xml", 5).errorCode == prrofs::kOk
          && submit(PartPayXml(6, "<COMMISSION>2.00</COMMISSION><PARTPAYTYPE>1</PARTPAYTYPE><PARTPAYSUM>15.00</PARTPAYSUM>",
                               "17.00", "<PARTPAYSUM>15.00</PARTPAYSUM>")).errorCode == prrofs::kOk,
          "зміну для Z наповнено");
    ZFields ok;
    ok.realSum     = "130.00";
    ok.payForms    = PayRow(1, 1, "35.00") + PayRow(2, 1, "80.00", "", "ПІСЛЯПЛАТА") + PayRow(3, 0, "17.00", "", "");
    ok.retPayForms = PayRow(1, 0, "40.00", "", "ГОТІВКА");
    auto with = [&ok](void (*change)(ZFields&)) { ZFields f = ok; change(f); return f; };

    rejected(ZRepXml(7, with([](ZFields& f) { f.realSum = "131.00"; f.in = "501.00"; })), 7,
             "Підсумки реалізації. Розрахована загальна сума 130.00 не дорівнює сумі в документі 131.00",
             "Z: сума реалізації (разом зі зіпсованим внесенням названо суму — виміряно)");
    rejected(ZRepXml(7, with([](ZFields& f) { f.realCnt = "3"; })), 7,
             "Підсумки реалізації. Розрахована кількість чеків 2 не дорівнює кількості в документі 3",
             "Z: кількість чеків реалізації");
    rejected(ZRepXml(7, with([](ZFields& f) { f.commission.clear(); })), 7,
             "Підсумки реалізації. Розрахована сума комісії від переказів коштів 2.00 не дорівнює сумі в документі 0.00",
             "Z: без TOTALCURRENCYCOMMISSION при комісії в зміні");
    rejected(ZRepXml(7, with([](ZFields& f) { f.payForms = PayRow(1, 1, "35.00") + PayRow(2, 1, "80.00", "", "ПІСЛЯПЛАТА"); })), 7,
             "Підсумки реалізації по формам оплати. Розрахована кількість записів 3 не дорівнює кількості записів в документі 2",
             "Z: без рядка форми зі зміни -> кількість записів");
    rejected(ZRepXml(7, with([](ZFields& f) { f.payForms += PayRow(4, 2, "0.00", "", "ПОПЕРЕДНЯ ОПЛАТА"); })), 7,
             "Підсумки реалізації по формам оплати. Розрахована кількість записів 3 не дорівнює кількості записів в документі 4",
             "Z: зайвий рядок на 0.00 -> кількість записів");
    rejected(ZRepXml(7, with([](ZFields& f) {
                 f.payForms = PayRow(1, 1, "35.00") + PayRow(2, 1, "80.00", "", "ПІСЛЯПЛАТА") + PayRow(3, 0, "10.00", "", "")
                            + PayRow(4, 0, "7.00", "", "ГОТІВКА ІНША"); })), 7,
             "Підсумки реалізації по формам оплати. Розрахована кількість записів 3 не дорівнює кількості записів в документі 4",
             "Z: код 0 під двома назвами -> окремий запис, кількість записів раніше за суми (виміряно)");
    rejected(ZRepXml(7, with([](ZFields& f) {
                 f.payForms = PayRow(3, 0, "16.00", "", "") + PayRow(1, 1, "35.00") + PayRow(2, 1, "80.00", "", "ПІСЛЯПЛАТА"); })), 7,
             "Підсумки реалізації по формам оплати. Рядок 3. Розрахована сума 17.00 не дорівнює сумі в документі 16.00",
             "Z: «Рядок N» — значення ROWNUM, а не позиція (виміряно)");
    rejected(ZRepXml(7, with([](ZFields& f) {
                 f.payForms = PayRow(1, 1, "34.00") + PayRow(2, 1, "81.00", "", "ПІСЛЯПЛАТА") + PayRow(3, 0, "17.00", "", ""); })), 7,
             "Підсумки реалізації по формам оплати. Рядок 1. Розрахована сума 35.00 не дорівнює сумі в документі 34.00",
             "Z: два хибні рядки -> названо лише перший (виміряно)");
    rejected(ZRepXml(7, with([](ZFields& f) { f.retSum = "41.00"; })), 7,
             "Підсумки повернення. Розрахована загальна сума 40.00 не дорівнює сумі в документі 41.00",
             "Z: сума повернення");
    rejected(ZRepXml(7, with([](ZFields& f) { f.retCnt = "2"; })), 7,
             "Підсумки повернення. Розрахована кількість чеків 1 не дорівнює кількості в документі 2",
             "Z: кількість чеків повернення");
    rejected(ZRepXml(7, with([](ZFields& f) { f.withRet = false; })), 7,
             "Підсумки повернення. Розрахована загальна сума 40.00 не дорівнює сумі в документі 0.00",
             "Z: без ZREPRETURN при поверненнях у зміні (виміряно)");
    rejected(ZRepXml(7, with([](ZFields& f) { f.retPayForms = PayRow(1, 0, "39.00", "", "ГОТІВКА"); })), 7,
             "Підсумки повернення по формам оплати. Рядок 1. Розрахована сума 40.00 не дорівнює сумі в документі 39.00",
             "Z: форма оплати повернення (виміряно)");
    rejected(ZRepXml(7, with([](ZFields& f) { f.in = "501.00"; })), 7,
             "Підсумки. Розрахована сума службового внесення 500.00 не дорівнює сумі в документі 501.00",
             "Z: службове внесення");
    rejected(ZRepXml(7, with([](ZFields& f) { f.out = "201.00"; })), 7,
             "Підсумки. Розрахована сума службової видачі 200.00 не дорівнює сумі в документі 201.00",
             "Z: службова видача");
    CHECK(submit(ZRepXml(7, ok)).errorCode == prrofs::kOk,
          "правильний Z із тим самим ORDERNUM прийнято: відмови номер не займали; код 1 двома назвами — два рядки");

    prrofs::FiscalServerState empty;
    empty.Reset({ { kReg1, 1 } });
    SubmitFx(empty, "open_shift_1251.xml", 1);
    const std::string z = "<ZREP><ZREPHEAD><ORDERNUM>2</ORDERNUM><CASHREGISTERNUM>" + std::string(kReg1)
                        + "</CASHREGISTERNUM></ZREPHEAD></ZREP>";
    prrofs::ParsedDoc zd;
    std::string err;
    CHECK(prrofs::ParseDocument(z, zd, err) && empty.Submit(zd, z, "2026-12-18T12:00:00+02:00", 1797588000LL).errorCode
          == prrofs::kOk, "Z порожньої зміни без блоків підсумків прийнято");
}

// #86 §1: документи, які продукт SMP_SimplyConnect (main daeb0cd22) будує тим самим кодом, що дав прийняті
// бойовим ДПС 2026-12-18 (дані синтетичні). Емулятор мусить їх приймати так само.
struct ProductDoc {
    const char* what;
    int         subType;
    const char* retNum;    // ORDERRETNUM; nullptr — немає
    const char* body;      // CHECKTOTAL, CHECKPAY, CHECKBODY
};

static const ProductDoc kProductDocs[] = {
    { "аванс 100 % готівкою", 0, nullptr, R"(<CHECKTOTAL><SUM>115.00</SUM><PARTPAYTYPE>1</PARTPAYTYPE><PARTPAYPERCENT>100.00</PARTPAYPERCENT><PARTPAYSUM>115.00</PARTPAYSUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>0</PAYFORMCD><PAYFORMNM>Готівка</PAYFORMNM><SUM>115.00</SUM><PROVIDED>115.00</PROVIDED></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST><PARTPAYSUM>115.00</PARTPAYSUM></ROW></CHECKBODY>)" },
    { "відвантаження на 0 без CHECKPAY", 0, nullptr, R"(<CHECKTOTAL><SUM>115.00</SUM><PARTPAYTYPE>2</PARTPAYTYPE><PARTPAYPERCENT>0.00</PARTPAYPERCENT><PARTPAYSUM>0.00</PARTPAYSUM><PARTPAYORDPREPAYNUM>100000005</PARTPAYORDPREPAYNUM></CHECKTOTAL>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST><PARTPAYSUM>0.00</PARTPAYSUM></ROW></CHECKBODY>)" },
    { "відвантаження ланцюга 85", 0, nullptr, R"(<CHECKTOTAL><SUM>115.00</SUM><PARTPAYTYPE>2</PARTPAYTYPE><PARTPAYPERCENT>73.91</PARTPAYPERCENT><PARTPAYSUM>85.00</PARTPAYSUM><PARTPAYORDPREPAYNUM>100000007</PARTPAYORDPREPAYNUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>0</PAYFORMCD><PAYFORMNM>Готівка</PAYFORMNM><SUM>85.00</SUM><PROVIDED>85.00</PROVIDED></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST><PARTPAYSUM>85.00</PARTPAYSUM></ROW></CHECKBODY>)" },
    { "повернення ланцюга карткою й готівкою, більше за відвантаження", 1, "100000009", R"(<CHECKTOTAL><SUM>115.00</SUM><PARTPAYTYPE>2</PARTPAYTYPE><PARTPAYSUM>115.00</PARTPAYSUM><PARTPAYORDPREPAYNUM>100000007</PARTPAYORDPREPAYNUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>1</PAYFORMCD><PAYFORMNM>Картка</PAYFORMNM><SUM>15.00</SUM><PROVIDED>15.00</PROVIDED><PAYSYS><ROW ROWNUM="1"><NAME>VISA</NAME><ACQUIRENM>ТЕСТ</ACQUIRENM><ACQUIRETRANSID>000000000031</ACQUIRETRANSID><POSTRANSNUM>ET1</POSTRANSNUM><DEVICEID/><EPZDETAILS>411111******1111</EPZDETAILS><SUM>15.00</SUM></ROW></PAYSYS></ROW>
<ROW ROWNUM="2"><PAYFORMCD>0</PAYFORMCD><PAYFORMNM>Готівка</PAYFORMNM><SUM>100.00</SUM><PROVIDED>100.00</PROVIDED></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST><PARTPAYSUM>115.00</PARTPAYSUM></ROW></CHECKBODY>)" },
    { "повернення відвантаження на 0", 1, "100000006", R"(<CHECKTOTAL><SUM>115.00</SUM><PARTPAYTYPE>2</PARTPAYTYPE><PARTPAYSUM>115.00</PARTPAYSUM><PARTPAYORDPREPAYNUM>100000005</PARTPAYORDPREPAYNUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>0</PAYFORMCD><PAYFORMNM>Готівка</PAYFORMNM><SUM>115.00</SUM><PROVIDED>115.00</PROVIDED></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST><PARTPAYSUM>115.00</PARTPAYSUM></ROW></CHECKBODY>)" },
    { "часткове повернення 1 із 2", 1, "100000013", R"(<CHECKTOTAL><SUM>57.50</SUM><PARTPAYTYPE>2</PARTPAYTYPE><PARTPAYSUM>57.50</PARTPAYSUM><PARTPAYORDPREPAYNUM>100000012</PARTPAYORDPREPAYNUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>0</PAYFORMCD><PAYFORMNM>Готівка</PAYFORMNM><SUM>57.50</SUM><PROVIDED>57.50</PROVIDED></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>57.50</PRICE><COST>57.50</COST><PARTPAYSUM>57.50</PARTPAYSUM></ROW></CHECKBODY>)" },
    { "аванс послугою", 0, nullptr, R"(<CHECKTOTAL><SUM>115.00</SUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>0</PAYFORMCD><PAYFORMNM>Готівка</PAYFORMNM><SUM>115.00</SUM><PROVIDED>115.00</PROVIDED></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СТd2ee60013</CODE><NAME>Подарунковий сертифікат по замовленню №989e5474437</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST></ROW></CHECKBODY>)" },
    { "повернення в режимі послуги, ORDERRETNUM = чек аванса", 1, "100000018", R"(<CHECKTOTAL><SUM>115.00</SUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>0</PAYFORMCD><PAYFORMNM>Готівка</PAYFORMNM><SUM>115.00</SUM><PROVIDED>115.00</PROVIDED></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST></ROW></CHECKBODY>)" },
    { "одна «Картка» з двома PAYSYS/ROW", 0, nullptr, R"(<CHECKTOTAL><SUM>115.00</SUM></CHECKTOTAL>
<CHECKPAY><ROW ROWNUM="1"><PAYFORMCD>1</PAYFORMCD><PAYFORMNM>Картка</PAYFORMNM><SUM>115.00</SUM><PROVIDED>115.00</PROVIDED><PAYSYS><ROW ROWNUM="1"><NAME>VISA</NAME><ACQUIRENM>ТЕСТ</ACQUIRENM><ACQUIRETRANSID>000000000081</ACQUIRETRANSID><POSTRANSNUM>ET1</POSTRANSNUM><DEVICEID/><EPZDETAILS>411111******1111</EPZDETAILS><SUM>35.00</SUM></ROW><ROW ROWNUM="2"><NAME>VISA</NAME><ACQUIRENM>ТЕСТ</ACQUIRENM><ACQUIRETRANSID>000000000082</ACQUIRETRANSID><POSTRANSNUM>ET1</POSTRANSNUM><DEVICEID/><EPZDETAILS>411111******1111</EPZDETAILS><SUM>80.00</SUM></ROW></PAYSYS></ROW></CHECKPAY>
<CHECKBODY><ROW ROWNUM="1"><CODE>СМПСТЕНД1</CODE><NAME>Товар тестовий</NAME><AMOUNT>1.000</AMOUNT><PRICE>115.00</PRICE><COST>115.00</COST></ROW></CHECKBODY>)" },
};

static void TestProductDocs() {
    std::printf("== #86: документи продукту, прийняті бойовим ДПС ==\n");
    prrofs::FiscalServerState st;
    st.Reset({ { kReg1, 1 } });
    SubmitFx(st, "open_shift_1251.xml", 1);
    long long n = 2;
    for (const ProductDoc& p : kProductDocs) {
        const std::string xml = "<CHECK><CHECKHEAD><DOCTYPE>0</DOCTYPE><DOCSUBTYPE>" + std::to_string(p.subType)
            + "</DOCSUBTYPE><ORDERNUM>" + std::to_string(n++) + "</ORDERNUM><CASHREGISTERNUM>" + kReg1
            + "</CASHREGISTERNUM>" + (p.retNum ? std::string("<ORDERRETNUM>") + p.retNum + "</ORDERRETNUM>" : std::string())
            + "</CHECKHEAD>" + p.body + "</CHECK>";
        prrofs::ParsedDoc d;
        prrofs::SubmitResult r;
        r.errorCode = -1;
        if (prrofs::ParseDocument(xml, d, r.errorText)) r = st.Submit(d, xml, "2026-12-18T12:00:00+02:00", 1797588000LL);
        if (r.errorCode != prrofs::kOk) std::printf("  отримано: %d %s\n", r.errorCode, r.errorText.c_str());
        CHECK(r.errorCode == prrofs::kOk, (std::string("прийнято: ") + p.what).c_str());
    }
    // Відвантаження на 0 рахується чеком, але суми не змінює (виміряно споживачем); у Sum — PARTPAYSUM (#84).
    const prrofs::ShiftTotals& t = st.Find(kReg1)->totals;
    CHECK(t.real.ordersCount == 5 && t.real.sum == 43000 && t.ret.ordersCount == 4 && t.ret.sum == 40250,
          "підсумки ланцюга: реалізація 5 чеків / 430.00, повернення 4 / 402.50");
}

static void TestFaultPlan() {
    std::printf("== FaultPlan ==\n");
    using prrofs::Fault;
    using prrofs::FaultMode;
    using prrofs::FaultPlan;
    int calls = 0;
    auto name = [&calls](const char* n) {
        return std::function<std::string()>([&calls, n]() { ++calls; return std::string(n); });
    };

    FaultPlan fp;
    Fault drop;
    drop.mode = FaultMode::DropAfterRegister;
    CHECK(fp.Arm("doc", drop) == FaultPlan::ArmResult::Ok, "Arm doc -> Ok");
    CHECK(fp.Arm("doc", drop) == FaultPlan::ArmResult::Conflict, "повторне взведення тієї самої цілі -> Conflict (черги немає)");
    CHECK(fp.Arm("foo", drop) == FaultPlan::ArmResult::BadTarget && fp.Arm("cmd:", drop) == FaultPlan::ArmResult::BadTarget,
          "некоректна ціль -> BadTarget");
    Fault got;
    CHECK(!fp.Take("cmd", name("ServerState"), got), "збій doc не спрацьовує на cmd");
    CHECK(fp.Take("doc", nullptr, got) && got.mode == FaultMode::DropAfterRegister, "збій doc спрацював на doc");
    CHECK(!fp.Take("doc", nullptr, got), "вдруге не спрацьовує (витрачено)");

    Fault s503;
    s503.mode = FaultMode::Status;
    s503.code = 503;
    CHECK(fp.Arm("cmd", s503) == FaultPlan::ArmResult::Ok, "Arm cmd -> Ok");
    calls = 0;
    CHECK(fp.Take("cmd", name("ServerState"), got) && got.code == 503, "загальний cmd спрацював");
    CHECK(calls == 0, "лише загальний cmd: ім'я команди не розбиралось");

    Fault s500 = s503;
    s500.code = 500;
    fp.Arm("cmd", s500);
    fp.Arm("cmd:CheckExt", s503);
    calls = 0;
    CHECK(fp.Take("cmd", name("CheckExt"), got) && got.code == 503, "cmd:CheckExt має перевагу над cmd");
    CHECK(calls == 1 && fp.Armed().size() == 1 && fp.Armed()[0].first == "cmd",
          "витрачено рівно один збій — загальний cmd лишився");
    fp.Arm("cmd:CheckExt", s503);
    CHECK(fp.Take("cmd", name("ServerState"), got) && got.code == 500, "інша команда бере загальний cmd");
    CHECK(fp.Armed().size() == 1 && fp.Armed()[0].first == "cmd:CheckExt", "cmd:CheckExt лишився для CheckExt");

    fp.dateSkewSeconds = 40;
    fp.rejectFormat = prrofs::RejectFormat::Ticket;
    fp.resultCodeFormat = prrofs::ResultCodeFormat::Number;
    fp.Clear();
    CHECK(fp.Armed().empty() && fp.dateSkewSeconds == 0 && fp.rejectFormat == prrofs::RejectFormat::Text
          && fp.resultCodeFormat == prrofs::ResultCodeFormat::Name,
          "Clear (reset) скидає збої й постійні налаштування (+ resultCodeFormat)");
    FaultMode m = FaultMode::Delay;
    CHECK(prrofs::ParseFaultMode("dropBeforeRegister", m) && m == FaultMode::DropBeforeRegister
          && !prrofs::ParseFaultMode("drop", m), "ParseFaultMode: відома назва — так, невідома — ні");
}

// Сервер на першому вільному порту 18100..18199.
static std::unique_ptr<minihttp::Server> StartServer(minihttp::Handler h,
                                                     minihttp::CommonHeadersFn common, int& port) {
    for (int p = 18100; p < 18200; ++p) {
        std::unique_ptr<minihttp::Server> s(new minihttp::Server(p, "127.0.0.1"));
        s->SetHandler(h);
        if (common) s->SetCommonHeaders(common);
        if (s->Listen().first) { s->Start(); port = p; return s; }
    }
    port = 0;
    return nullptr;
}

static void TestTransport() {
    std::printf("== Транспорт MiniHttpServer: заголовки й диспозиції ==\n");
    static const char* kDate = "Thu, 24 Sep 2026 09:00:00 GMT";
    auto common  = []() { return minihttp::HeaderList{ { "Date", kDate } }; };
    auto handler = [](const minihttp::Request& rq) -> minihttp::Response {
        minihttp::Response r;
        if (rq.uri == "/send")   { r.body = "ok"; r.headers.push_back({ "X-Extra", "1" }); return r; }
        if (rq.uri == "/abort")  { r.disposition = minihttp::Disposition::Abort; return r; }
        if (rq.uri == "/hold")   { r.disposition = minihttp::Disposition::HoldThenAbort; r.holdSeconds = 2;  return r; }
        if (rq.uri == "/hold30") { r.disposition = minihttp::Disposition::HoldThenAbort; r.holdSeconds = 30; return r; }
        r.code = 404;
        return r;
    };
    int port = 0;
    std::unique_ptr<minihttp::Server> srv = StartServer(handler, common, port);
    CHECK(srv != nullptr, "сервер піднявся на вільному порту 18100..18199");
    if (!srv) return;

    minihttp::ClientResult a = minihttp::Fetch(port, "GET", "/send", "", "", 3000);
    CHECK(a.responded && a.code == 200 && a.body == "ok", "Send: відповідь 200 з тілом");
    CHECK(a.headers.count("date") == 1 && a.headers["date"] == kDate, "Send: спільний заголовок Date присутній");
    CHECK(a.headers.count("x-extra") == 1, "Send: власний заголовок відповіді (Response::headers) присутній");

    minihttp::ClientResult t = minihttp::FetchRaw(port,
        "POST /x HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n", 3000);
    CHECK(t.responded && t.code == 411, "транспортна відмова 411 віддана самим сервером");
    CHECK(t.headers.count("date") == 1, "транспортна відмова теж має Date (спільні заголовки на кожній відповіді)");

    // F4d: та сама перевірка Date для решти транспортних відмов сервера (413, 431,
    // 400 з непарсованим request-line) — усі йдуть напряму з MiniHttpServer::Serve(),
    // повз handler_, тож CommonHeaders() там треба брати явно на кожному SendRaw.
    minihttp::ClientResult big413 = minihttp::FetchRaw(port,
        "POST /x HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 99999999999\r\n\r\n", 3000);
    CHECK(big413.responded && big413.code == 413, "413 (тіло за MAX_BODY_BYTES) віддано самим сервером");
    CHECK(big413.headers.count("date") == 1, "413 теж має Date");

    const std::string hugeHeader(70000, 'A');   // > MAX_HEADER_BYTES (64 KiB), без "\r\n\r\n"
    minihttp::ClientResult big431 = minihttp::FetchRaw(port, hugeHeader, 3000);
    CHECK(big431.responded && big431.code == 431, "431 (заголовки за MAX_HEADER_BYTES) віддано самим сервером");
    CHECK(big431.headers.count("date") == 1, "431 теж має Date");

    minihttp::ClientResult bad400 = minihttp::FetchRaw(port, "BADREQUESTLINE\r\n\r\n", 3000);
    CHECK(bad400.responded && bad400.code == 400, "400 (непарсований request-line) віддано самим сервером");
    CHECK(bad400.headers.count("date") == 1, "400 bad request line теж має Date");

    minihttp::ClientResult b = minihttp::Fetch(port, "GET", "/abort", "", "", 3000);
    CHECK(b.connected && !b.responded, "Abort: з'єднання було, відповіді немає");
    CHECK(b.rst && !b.timedOut, "Abort: клієнт бачить розрив (RST), а не таймаут");

    // Правило 3: утримання 2 с, клієнтський таймаут 1 с. Числа — з виміру.
    minihttp::ClientResult c = minihttp::Fetch(port, "GET", "/hold", "", "", 1000);
    CHECK(!c.responded && c.timedOut, "HoldThenAbort: клієнт із таймаутом 1 с не отримав нічого");
    minihttp::ClientResult d = minihttp::Fetch(port, "GET", "/hold", "", "", 5000);
    CHECK(!d.responded && d.rst && d.elapsedMs >= 1800,
          "HoldThenAbort: після ~2 с тиші — розрив (RST, elapsedMs >= 1800)");

    // Stop() має перервати утримання, а не чекати holdSeconds.
    std::thread cli([port]() { minihttp::Fetch(port, "GET", "/hold30", "", "", 40000); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto t0 = std::chrono::steady_clock::now();
    srv->Stop();
    const long long stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0).count();
    cli.join();
    std::printf("  виміряно: Stop() під час утримання 30 с зайняв %lld мс\n", stopMs);
    // Правило 3: поріг двома вимірами. Виміряно 2026-09-24: з перериванням (notify_all
    // у Stop()) — 0 мс; без переривання (holdCv_.notify_all() тимчасово прибрано,
    // негативна верифікація) — 5000 мс (стеля activeCv_.wait_for(5s), MiniHttpServer.cpp:323).
    // Поріг 2000 мс лежить строго між обома вимірами.
    CHECK(stopMs < 2000, "Stop() перериває утримання (< 2000 мс; виміряно 2026-09-24: 0 мс / 5000 мс)");
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    if (!minihttp::InitNetwork()) { std::printf("[FAIL] WSAStartup\n"); return 1; }

    TestTransport();
    TestMoney();
    TestParsing();
    TestInsertOrderTaxNum();
    TestStateFlow();
    TestTotals();
    TestPartPay();
    TestPayFormsAndZRep();
    TestProductDocs();
    TestFaultPlan();

    minihttp::ShutdownNetwork();
    std::printf(g_failures ? "\n=== FAILED: %d ===\n" : "\n=== ALL PASS ===\n", g_failures);
    return g_failures ? 1 : 0;
}
