#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <mutex>
#include <thread>
#include <utility>
#include "Journal.h"

/// Обмін одного драйвера з пристроєм у журналі: автор ставить подію в чергу, на диск її пише власний потік.
/// Публічні методи потокобезпечні, крім деструктора, винятків не мають, диска не торкаються.
/// Власник - драйвер чи об'єкт компоненти, ніколи статичний об'єкт: деструктор приєднує потік (ADR-0025 п. 4).
/// Межі лічби: подія, яку журнал відкинув уже під час запису (його закрили чи перемкнули, поки вона стояла в черзі), у
/// lost не йде; втрата, після якої подій більше не було, у файл не потрапляє.
class ExchangeJournal {
public:
    using Json = nlohmann::ordered_json;

    explicit ExchangeJournal(unsigned object) : object_(object) {}
    /// Дописує чергу до kFlushLimit, решту відкидає й приєднує потік: довше чекає лише на запис, що вже триває,
    /// разом із його чеканням на замок журналу.
    ~ExchangeJournal();
    ExchangeJournal(const ExchangeJournal&) = delete;
    ExchangeJournal& operator=(const ExchangeJournal&) = delete;

    /// Подія обміну; момент - цей виклик. build() повертає вже приховані поля; журнал нижче Info - не кличеться.
    /// Виняток із build() чи брак пам'яті - подія лише в лічильнику lost.
    template <typename Build>
    void Put(const char* ev, Build&& build) noexcept {
        if (!Journal::Enabled(Journal::Level::Info)) return;
        const Journal::Moment at = Journal::Now();
        try { Accept(ev, at, build()); } catch (...) { Lose(); }
    }

    /// Кінець спроби з'єднання: ms і error (null - успіх), решта полів - адреса. Однакові поспіль невдачі, крім першої,
    /// нижче Trace не пишуться. Останню з них, із same = скільки не записано перед нею, віддає кінець серії: інша
    /// невдача, успіх, Flush, деструктор. Серія належить одному відкриттю журналу: у новому файлі перша невдача пишеться,
    /// а не записане у старий іде в lost.
    template <typename Build>
    void PutConnect(Build&& build) noexcept {
        if (!Journal::Enabled(Journal::Level::Info)) return ForgetSeries();
        const uint64_t opening = Journal::Opening();   // до моменту: подія не буде старша за своє відкриття
        const Journal::Moment at = Journal::Now();
        try { AcceptConnect(opening, at, build()); } catch (...) { Lose(); }
    }

    static constexpr std::chrono::milliseconds kFlushLimit{ 2000 };
    /// Кінчає серію невдалих connect і чекає, доки записано все, що прийнято до виклику. Сплив час - чергу відкинуто
    /// в lost, а запису, що триває, не чекає. Об'єкт і далі придатний.
    void Flush(std::chrono::milliseconds limit = kFlushLimit) noexcept;

private:
    /// Подія на етикетку чи кадр. Запис, довший за 2 с, закриває журнал, тож черга стоїть небагато довше: за цей час
    /// друкується близько сотні етикеток. Події мають одиниці кілобайтів, тож уся черга - одиниці мегабайтів.
    static constexpr size_t kQueueLimit = 256;

    struct Item {
        Journal::Event event;
        uint64_t same = 0;   // у поля їх додає потік запису: під замком пам'яті не виділяємо
        uint64_t lost = 0;
    };
    using Items = std::list<Item>;   // вузол будується поза замком, під замком лише переставляється

    Items One(const char* ev, const Journal::Moment& at, Json&& fields) const;
    void Accept(const char* ev, const Journal::Moment& at, Json&& fields);
    void AcceptConnect(uint64_t opening, const Journal::Moment& at, Json&& fields);
    void Lose() noexcept;
    void ForgetSeries() noexcept;
    // ---- Під mutex_ ----
    bool Enqueue(Items& one) noexcept;
    void PutPending() noexcept;
    void EndSeries() noexcept;
    bool StartWriter() noexcept;

    void Run() noexcept;                 // потік запису

    const unsigned object_;

    std::mutex mutex_;                   // усе нижче, крім writing_ і приєднання потоку
    std::condition_variable wake_;       // є що писати або час спинитись
    std::condition_variable written_;
    Items queue_;
    uint64_t accepted_ = 0;              // скільки подій стало в чергу за весь час
    uint64_t finished_ = 0;              // скільки з них записано чи відкинуто
    uint64_t lost_ = 0;
    bool stop_ = false;

    Json series_;                        // адреса й причина останньої невдачі; null - серії немає
    uint64_t opening_ = 0;               // відкриття журналу, до якого серія належить
    Items pending_;                      // остання непоставлена подія серії
    uint64_t skipped_ = 0;               // скільки подій серії не писали, разом із pending_

    Items writing_;                      // лише потік запису
    std::thread thread_;                 // останнім: стартує, коли решта вже є
};
