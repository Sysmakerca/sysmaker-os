// TimerService (internal.h): timers on a task of their own, one at a time.
// The OS has one for its own work ("sysmaker": Wi-Fi retries, the setup idle
// check, restarts after a setup answer); products get the app task ("app"),
// for timer::every / timer::after and the buttons, so slow product code never
// holds up the OS.
#include <algorithm>

#include "core/internal.h"

namespace sysmaker::core {

TimerService::TimerService(const char *name, uint32_t stack, int priority)
    : name_(name), stack_(stack), priority_(priority)
{
}

bool TimerService::ensure_started()
{
    // Called with mutex_ held.
    if (started_) {
        return true;
    }
    wake_ = P().system->make_signal();
    if (wake_ == nullptr || !P().system->start_task(name_, stack_, priority_, &TimerService::task, this)) {
        SM_LOGE("timers", "couldn't start the %s task", name_);
        wake_.reset();
        return false;
    }
    started_ = true;
    return true;
}

uint32_t TimerService::add(uint32_t delay_ms, uint32_t period_ms, std::function<void()> run)
{
    if (!run) {
        return 0;
    }
    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ensure_started()) {
            return 0;
        }
        id = next_id_++;
        if (next_id_ == 0) {
            next_id_ = 1;
        }
        entries_.push_back({id, uptime_us() + static_cast<int64_t>(delay_ms) * 1000, period_ms, std::move(run)});
    }
    wake_->notify();
    return id;
}

void TimerService::cancel(uint32_t id)
{
    if (id == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_id_ == id) {
        cancel_running_ = true;
    }
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const Entry &entry) { return entry.id == id; }),
                   entries_.end());
}

bool TimerService::on_task() const
{
    const port::TaskId self = task_id_.load();
    return self != 0 && P().system->current_task() == self;
}

void TimerService::task(void *self)
{
    static_cast<TimerService *>(self)->loop();
}

void TimerService::loop()
{
    task_id_ = P().system->current_task();
    while (true) {
        Entry due{};
        uint32_t wait_ms = UINT32_MAX;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int64_t now = uptime_us();
            auto next = std::min_element(entries_.begin(), entries_.end(),
                                         [](const Entry &a, const Entry &b) { return a.due_us < b.due_us; });
            if (next != entries_.end()) {
                if (next->due_us <= now) {
                    due = std::move(*next);
                    entries_.erase(next);
                    running_id_ = due.id;
                    cancel_running_ = false;
                } else {
                    wait_ms = static_cast<uint32_t>(std::min<int64_t>((next->due_us - now + 999) / 1000, UINT32_MAX - 1));
                }
            }
        }
        if (!due.run) {
            wake_->wait(wait_ms);
            continue;
        }
        due.run();
        std::lock_guard<std::mutex> lock(mutex_);
        running_id_ = 0;
        if (due.period_ms > 0 && !cancel_running_) {
            const int64_t now = uptime_us();
            due.due_us += static_cast<int64_t>(due.period_ms) * 1000;
            if (due.due_us <= now) {
                due.due_us = now + static_cast<int64_t>(due.period_ms) * 1000;  // fell behind: no catching up
            }
            entries_.push_back(std::move(due));
        }
    }
}

TimerService &os_timers()
{
    static TimerService service("sysmaker", 4096, 5);
    return service;
}

TimerService &app_timers()
{
    static TimerService service("app", 6144, 3);
    return service;
}

}  // namespace sysmaker::core
