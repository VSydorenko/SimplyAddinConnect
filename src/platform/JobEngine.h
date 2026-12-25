#pragma once
#include <functional>
#include <mutex>
#include <thread>

enum class JobState { Idle, Running, Done, Error };

/// Машина одного фонового завдання: worker-потік виконує op і ставить Done, а після винятку - Error.
/// Результат і зупинка - справа самого op.
class JobEngine {
public:
    JobEngine() = default;
    ~JobEngine();
    JobEngine(const JobEngine&) = delete;
    JobEngine& operator=(const JobEngine&) = delete;

    bool Start(std::function<void()> op);   ///< false, якщо вже Running; потік не створено - виняток, стан Error
    JobState State() const;
    void Join();                            ///< дочекатися worker (Disconnect/dtor)

private:
    mutable std::mutex m_;
    std::thread worker_;
    JobState state_ = JobState::Idle;

    /// «Машина одного завдання» з двома викликачами - легітимний сценарій (драйвер ECR
    /// стартує відновлення і з потоку 1С, і з dispatcher-хука сесії). Перевірка стану
    /// під m_, а join(worker_) і присвоєння - поза ним, тож без цього м'ютекса два
    /// одночасні Start дають подвійний join і присвоєння joinable-потоку.
    std::mutex startMutex_;
};
