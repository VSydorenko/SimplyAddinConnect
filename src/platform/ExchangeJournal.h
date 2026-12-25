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
/// build() повертає вже приховані поля; журнал нижче Info - не кличеться. Виняток із build() чи брак пам'яті - подія лише
/// в лічильнику lost.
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

    /// Подія обміну; at - коли вона сталась. Кінчає серію опитувань.
    template <typename Build>
    void Put(const char* ev, const Journal::Moment& at, Build&& build) noexcept {
        if (!Journal::Enabled(Journal::Level::Info)) return ForgetSeries();
        if (Journal::Predates(at)) return Lose();
        try { Accept(ev, at, build()); } catch (...) { Lose(); }
    }
    template <typename Build>
    void Put(const char* ev, Build&& build) noexcept { Put(ev, Journal::Now(), std::forward<Build>(build)); }

    /// Кінець спроби з'єднання: ms і error (null - успіх), решта полів - адреса. Однакові поспіль невдачі, крім першої,
    /// нижче Trace не пишуться. Останню з них, із same = скільки не записано перед нею, віддає кінець серії: інша
    /// невдача, успіх, Flush, деструктор. Серія належить одному відкриттю журналу: у новому файлі перша невдача пишеться,
    /// а не записане у старий іде в lost.
    template <typename Build>
    void PutConnect(const Journal::Moment& at, Build&& build) noexcept {
        if (!Journal::Enabled(Journal::Level::Info)) return ForgetSeries();
        const uint64_t opening = Journal::Opening();   // до перевірки моменту: подія не буде старша за своє відкриття
        if (Journal::Predates(at)) return Lose();
        try { AcceptConnect(opening, at, build()); } catch (...) { Lose(); }
    }
    template <typename Build>
    void PutConnect(Build&& build) noexcept { PutConnect(Journal::Now(), std::forward<Build>(build)); }

    /// Чиє опитування: номери запитів різних сесій збігаються.
    struct Poll {
        uint64_t session = 0;
        uint64_t request = 0;
        bool operator==(const Poll& other) const { return session == other.session && request == other.request; }
    };
    struct PollAnswer {
        Json fields;
        uint64_t frameHash = 0;   // геш сирого кадру; самого кадру журнал не бачить
    };
    /// Опитування стану: tx і rx з відповіддю. Нижче Trace tx чекає своєї відповіді, і пара, що дорівнює попередній, не
    /// пишеться. Рівні - коли збігаються обидва записані вигляди й геш сирого кадру: два стани, яких таблиця не знає,
    /// виглядають однаково. Інша відповідь несе same - скільки пар пропущено перед нею.
    /// Серію кінчає будь-яка інша подія, зокрема опитування без відповіді, Flush і деструктор: тоді останню пропущену пару
    /// записано із same без неї самої, tx, що чекав, - теж, а наступне опитування пишеться завжди: перша відповідь після
    /// обриву доводить, що пристрій живий. Відкриттю журналу серія належить так само, як у PutConnect.
    template <typename Build>
    void PutPoll(const Poll& poll, const Journal::Moment& at, Build&& build) noexcept {
        if (!Journal::Enabled(Journal::Level::Info)) return ForgetSeries();
        const uint64_t opening = Journal::Opening();
        if (Journal::Predates(at)) return Lose();
        try { AcceptPoll(poll, opening, at, build()); } catch (...) { Lose(); }
    }
    template <typename Build>
    void PutPollAnswer(const Poll& poll, const Journal::Moment& at, Build&& build) noexcept {
        if (!Journal::Enabled(Journal::Level::Info)) return ForgetSeries();
        const uint64_t opening = Journal::Opening();
        if (Journal::Predates(at)) return Lose();
        try { AcceptPollAnswer(poll, opening, at, build()); } catch (...) { Lose(); }
    }

    static constexpr std::chrono::milliseconds kFlushLimit{ 2000 };
    /// Кінчає обидві серії й чекає, доки записано все, що прийнято до виклику. Сплив час - чергу відкинуто
    /// в lost, а запису, що триває, не чекає. Об'єкт і далі придатний.
    void Flush(std::chrono::milliseconds limit = kFlushLimit) noexcept;

private:
    /// Подія на етикетку чи кадр. Запис, довший за 2 с, закриває журнал, тож черга стоїть небагато довше: за цей час
    /// друкується близько сотні етикеток. Події мають одиниці кілобайтів, тож уся черга - одиниці мегабайтів.
    static constexpr size_t kQueueLimit = 256;

    struct Item {
        Journal::Event event;
        uint64_t same = 0;      // у поля їх додає потік запису: під замком пам'яті не виділяємо
        uint64_t lost = 0;
        uint64_t skipped = 0;   // скільки подій знає лише same: зникне ця - стільки ж іде в lost
    };
    using Items = std::list<Item>;   // вузол будується поза замком, під замком лише переставляється

    Items One(const char* ev, const Journal::Moment& at, Json&& fields) const;
    void Accept(const char* ev, const Journal::Moment& at, Json&& fields);
    void AcceptConnect(uint64_t opening, const Journal::Moment& at, Json&& fields);
    void AcceptPoll(const Poll& poll, uint64_t opening, const Journal::Moment& at, Json&& fields);
    void AcceptPollAnswer(const Poll& poll, uint64_t opening, const Journal::Moment& at, PollAnswer&& got);
    void Lose() noexcept;
    void ForgetSeries() noexcept;
    // ---- Під mutex_ ----
    bool Enqueue(Items& from) noexcept;  // лише перший вузол
    void PutPending() noexcept;
    void EndSeries() noexcept;
    void EndAnswers() noexcept;
    void EndPolls() noexcept;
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

    Items heldPoll_;                     // tx опитування, що чекає відповіді
    Poll heldPollOf_;
    uint64_t heldPollOpening_ = 0;
    Json heldPollView_;                  // його поля: вузол іде в чергу, а порівнювати ще треба
    struct Answer {                      // остання записана пара: з нею порівнюють наступну
        bool known = false;
        uint64_t opening = 0;
        uint64_t frameHash = 0;
        Json poll, answer;
    } answer_;
    Items skippedPair_;                  // остання пропущена пара tx, rx
    uint64_t skippedPairs_ = 0;          // скільки пар пропущено, разом із нею

    Items writing_;                      // лише потік запису
    std::thread thread_;                 // останнім: стартує, коли решта вже є
};
