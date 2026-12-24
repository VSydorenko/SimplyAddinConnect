#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

// Емулятор термінала SSI JSON на 127.0.0.1 (лише тести; спека SSI §5.5).
// Кадрування - власне, НЕ SsiFramer драйвера: спільна помилка інакше була б невидима.
// Форми відповідей - за еталоном живого прогону tests/data/ssi/live-*: звіряють їх ssi_emulator_selftest і tools/check-kits.py.
// Приймає кілька з'єднань; фінансова операція триває і після обриву з'єднання.
class SsiTerminalEmulator {
public:
    /// Чим закінчиться НАСТУПНА фінансова команда, якщо її прийнято. Echo це не стосується.
    enum class Outcome { Approve, CardTimeout, CancelOnTerminal, NoBank, Decline, Partial,
                         ErrorButApproved, ApprovedNonZeroCode, WrongRrn, StayInBank };

    SsiTerminalEmulator();
    ~SsiTerminalEmulator();
    SsiTerminalEmulator(const SsiTerminalEmulator&) = delete;
    SsiTerminalEmulator& operator=(const SsiTerminalEmulator&) = delete;

    bool Start(int port = 0);
    int Port() const;
    void Stop();

    void SetOutcome(Outcome o);                       // діє до наступної зміни
    void SetStepMs(int cardMs, int bankMs);           // тривалість S02 і S04; дефолт для тестів - десятки мс
    void SetCard(int number);                         // якою карткою платять: 1 чи 2
    void SetMerchants(std::vector<std::string> ids);
    void SetTerminalNamed(bool on);                   // (spec) false: перелік мерчантів без terminalId
    void SetRrnNamed(bool on);                        // (spec) false: запис результату без RRN
    /// Ототожнення термінала, щоб два емулятори розрізнялись; ставити до першої операції. id - латинські літери
    /// й цифри: стає terminalId першого мерчанта (далі id-2, id-3...), серійним номером і S/N чека.
    void SetTerminalId(std::string id);
    void SetFirstInvoice(int number);                 // номер чека першої операції, далі +1; Reset вертає до нього
    void SetFirstRrn(long long number);               // RRN першої операції, далі +1; Reset лік не скидає
    void RejectNext(const std::string& method, const std::string& errorCode);   // відмова при прийнятті
    void DropAfter(const std::string& method, bool beforeReply);  // раз: закрити з'єднання, отримавши method; команду ВИКОНАТИ
    void LoseNext(const std::string& method);         // раз: закрити з'єднання, команду НЕ виконати
    void SilenceNext(const std::string& method);      // раз: не відповісти (команду виконано, з'єднання живе)
    void DropWhenStatus(const std::string& status);   // раз: закрити всі з'єднання, щойно стан став таким
    void SetOnline(bool on);                          // false: не приймати й розірвати з'єднання; операція триває
    void SetIdleCloseMs(int ms);                      // 0 - не закривати
    void ForeignOperation();                          // чужа операція: стає останньою, наш номер у журналі успішних лишається
    void EchoLastResult();                            // GetLastResult - успішний Echo без номера
    void Reset();                                     // порожній термінал (E20)
    std::string Status() const;
    int Count(const std::string& method) const;       // скільки разів команда прийшла на дріт
    std::vector<nlohmann::ordered_json> Received() const;
    int Connections() const;                          // скільки з'єднань прийнято від старту

    /// (spec) Фінансову команду прийнято зі звичайним підтвердженням, але ms мс GetStatus ще S00, а пошук
    /// результату нової операції не бачить; далі звичайний хід. Друга фінансова команда - E06. 0 - вимкнути.
    void SetStartDelayMs(int ms);
    void SetSilent(const std::string& method, bool on);   // не відповідати на method, доки не скасовано (команду виконано)
    /// Щоразу відповідати на method цим errorCode, команду не виконувати; порожній - скасувати.
    void SetError(const std::string& method, const std::string& errorCode);
    /// (spec) transAmount у записах оплати й повернення - цей рядок замість запитаної суми; nullopt - скасувати.
    void SetRecordAmount(std::optional<std::string> transAmount);
    // Reset скидає ці чотири.

    /// Журнал обміну й станів (консольний емулятор). Викликається під замком емулятора:
    /// з логера методи емулятора не кликати. Ставити до Start.
    void SetLog(std::function<void(const std::string&)> log);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
