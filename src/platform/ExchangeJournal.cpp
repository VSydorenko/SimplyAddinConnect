#include "../core/pch.h"
#include "ExchangeJournal.h"

ExchangeJournal::~ExchangeJournal() {
    Flush();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
}

ExchangeJournal::Items ExchangeJournal::One(const char* ev, const Journal::Moment& at, Json&& fields) const {
    Items one;
    one.push_back({ { Journal::Level::Info, ev, object_, std::move(fields), at } });
    return one;
}

void ExchangeJournal::Accept(const char* ev, const Journal::Moment& at, Json&& fields) {
    Items one = One(ev, at, std::move(fields));
    std::lock_guard<std::mutex> lock(mutex_);
    Enqueue(one);
}

void ExchangeJournal::AcceptConnect(uint64_t opening, const Journal::Moment& at, Json&& fields) {
    const bool failed = !fields.at("error").is_null();
    Json series = fields;
    series.erase("ms");
    Items one = One("connect", at, std::move(fields));
    const bool everyAttempt = Journal::Enabled(Journal::Level::Trace);

    std::lock_guard<std::mutex> lock(mutex_);
    if (opening < opening_) {   // інший потік уже почав серію в новішому журналі, а цю подію він не прийме
        ++lost_;
        return;
    }
    if (failed && !everyAttempt && opening == opening_ && series == series_) {
        pending_.swap(one);   // попередня зникає вже поза замком
        ++skipped_;
        return;
    }
    EndSeries();
    opening_ = opening;
    if (Enqueue(one) && failed) series_.swap(series);
}

void ExchangeJournal::Flush(std::chrono::milliseconds limit) noexcept {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    std::unique_lock<std::mutex> lock(mutex_);
    EndSeries();
    const uint64_t target = accepted_;
    if (written_.wait_until(lock, deadline, [&] { return finished_ >= target; })) return;
    for (const Item& item : queue_) lost_ += 1 + item.same + item.lost;   // її лічильники до файла вже не дійдуть
    finished_ += queue_.size();
    queue_.clear();
}

void ExchangeJournal::Lose() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    ++lost_;
}

void ExchangeJournal::ForgetSeries() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    EndSeries();
}

bool ExchangeJournal::Enqueue(Items& one) noexcept {
    if (queue_.size() >= kQueueLimit || !StartWriter()) {
        lost_ += 1 + one.front().same;
        return false;
    }
    one.front().lost = std::exchange(lost_, 0);
    queue_.splice(queue_.end(), one);
    ++accepted_;
    wake_.notify_one();
    return true;
}

void ExchangeJournal::PutPending() noexcept {
    if (pending_.empty()) return;
    const uint64_t skipped = std::exchange(skipped_, 0);
    if (Journal::Opening() == opening_ && Journal::Enabled(Journal::Level::Info)) {
        pending_.front().same = skipped - 1;   // себе не рахує: спроб = рядків + сума same
        Enqueue(pending_);
    } else {
        lost_ += skipped;   // журнал, до якого серія належить, події вже не прийме
    }
    pending_.clear();
}

void ExchangeJournal::EndSeries() noexcept {
    PutPending();
    series_ = nullptr;
}

bool ExchangeJournal::StartWriter() noexcept {
    if (thread_.joinable()) return true;
    try {
        thread_ = std::thread(&ExchangeJournal::Run, this);
        return true;
    } catch (...) {   // наступна подія спробує знову
        return false;
    }
}

void ExchangeJournal::Run() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        wake_.wait(lock, [this] { return stop_ || !queue_.empty(); });
        if (stop_) return;   // чергу деструктор уже дописав або відкинув
        writing_.splice(writing_.end(), queue_, queue_.begin());
        lock.unlock();

        Item& item = writing_.front();
        try {
            if (item.same) item.event.fields["same"] = item.same;
            if (item.lost) item.event.fields["lost"] = item.lost;
        } catch (...) {   // пам'ять скінчилась: подія важливіша за лічильник
        }
        Journal::Write(item.event);
        writing_.clear();

        lock.lock();
        ++finished_;
        written_.notify_all();
    }
}
