#include "../core/pch.h"
#include "JobEngine.h"

JobEngine::~JobEngine() { Join(); }

bool JobEngine::Start(std::function<void()> op) {
    std::lock_guard<std::mutex> startLk(startMutex_);
    {
        std::lock_guard<std::mutex> lk(m_);
        if (state_ == JobState::Running) return false;
    }
    if (worker_.joinable()) worker_.join();   // прибрати попередній завершений потік
    { std::lock_guard<std::mutex> lk(m_); state_ = JobState::Running; }

    try {
        worker_ = std::thread([this, op = std::move(op)]() {
            JobState s = JobState::Done;
            try { op(); }
            catch (...) { s = JobState::Error; }
            std::lock_guard<std::mutex> lk(m_);
            state_ = s;
        });
    } catch (...) {   // потоку не створено: у Running наступний Start відмовляв би назавжди
        std::lock_guard<std::mutex> lk(m_);
        state_ = JobState::Error;
        throw;
    }
    return true;
}

JobState JobEngine::State() const { std::lock_guard<std::mutex> lk(m_); return state_; }

void JobEngine::Join() {
    // Лок ОБОВ'ЯЗКОВИЙ, не зайвий. Start() під тим самим
    // startMutex_ теж join-ить worker_ (прибирання попереднього завершеного потоку), тож
    // Start і Join, що зійшлися на різних потоках, дали б подвійний join одного std::thread -
    // а це std::terminate, тобто крах процесу платіжного драйвера. Сьогодні така зустріч
    // недосяжна лише конфігурацією викликів (Disconnect зупиняє сесію перед Join, 1С кличе
    // з одного потоку) - це не інваріант коду, і тримати ціну помилки на ньому не можна.
    // Дедлоку немає: Start() тримає лок лише на створення потоку, самого Join() не кличе.
    std::lock_guard<std::mutex> lk(startMutex_);
    if (worker_.joinable()) worker_.join();
}
