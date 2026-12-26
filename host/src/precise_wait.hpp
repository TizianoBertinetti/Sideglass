#pragma once

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <thread>

namespace twinscreen {

// Sleeps for fractions of a millisecond without spinning: a plain sleep_for() takes at least 1-2 ms on Windows.
class PreciseWait {
public:
    PreciseWait() {
        timer_ = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    ~PreciseWait() {
        if (timer_) CloseHandle(timer_);
    }
    PreciseWait(const PreciseWait&) = delete;
    PreciseWait& operator=(const PreciseWait&) = delete;

    void sleep(std::chrono::nanoseconds time) {
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<int64_t>(1, time.count() / 100);
        if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer_, 1000);
        } else {
            std::this_thread::sleep_for(time);
        }
    }

private:
    HANDLE timer_ = nullptr;
};

} // namespace twinscreen
