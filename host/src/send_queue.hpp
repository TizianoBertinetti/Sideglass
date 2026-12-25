// Lo que pasa entre codificar un cuadro y mandarlo: la cola, los buffers reutilizados y el ritmo por Wi-Fi.
#pragma once

#include "protocol.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace twinscreen {

struct OutgoingPacket {
    std::array<uint8_t, kHeaderSize> header{};
    std::vector<uint8_t> payload;
    uint8_t flags = 0;
    bool is_video = false;
    std::chrono::steady_clock::time_point captured_at{};
};

// Packets waiting for the sender thread. fail() ends the session from any thread.
class SendQueue {
public:
    void push(OutgoingPacket pkt) {
        {
            std::lock_guard lock(mtx_);
            if (closed_) return;
            if (pkt.is_video) pending_video_.fetch_add(1, std::memory_order_relaxed);
            queue_.push_back(std::move(pkt));
        }
        cv_.notify_one();
    }

    // Blocks until there is a packet; false once the queue is closed.
    bool pop(OutgoingPacket& out) {
        std::unique_lock lock(mtx_);
        cv_.wait(lock, [&] { return closed_ || !queue_.empty(); });
        if (closed_) return false;
        out = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    void close() {
        {
            std::lock_guard lock(mtx_);
            closed_ = true;
            queue_.clear();
        }
        cv_.notify_all();
    }

    void fail() {
        failed_.store(true, std::memory_order_release);
        close();
    }

    [[nodiscard]] bool failed() const { return failed_.load(std::memory_order_acquire); }

    // Video frames queued or being sent right now.
    [[nodiscard]] int pending_video() const { return pending_video_.load(std::memory_order_relaxed); }

    // Returns how many were pending, this one included.
    int video_done() { return pending_video_.fetch_sub(1, std::memory_order_relaxed); }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<OutgoingPacket> queue_;
    bool closed_ = false;
    std::atomic<bool> failed_{false};
    std::atomic<int> pending_video_{0};
};

// What went out since the last take(), plus the totals of the session.
class SendStats {
public:
    struct Window {
        uint64_t frames = 0;
        uint64_t bytes = 0;
        double sum_latency_ms = 0.0;
        double max_latency_ms = 0.0;

        [[nodiscard]] double latency_ms() const { return frames ? sum_latency_ms / static_cast<double>(frames) : 0.0; }
        [[nodiscard]] double fps(double seconds) const { return static_cast<double>(frames) / seconds; }
        [[nodiscard]] double mbps(double seconds) const { return static_cast<double>(bytes) * 8.0 / (seconds * 1e6); }
    };

    void on_sent(size_t bytes, double latency_ms) {
        std::lock_guard lock(mtx_);
        for (Window* w : {&window_, &total_}) {
            ++w->frames;
            w->bytes += bytes;
            w->sum_latency_ms += latency_ms;
            w->max_latency_ms = std::max(w->max_latency_ms, latency_ms);
        }
    }

    Window take() {
        std::lock_guard lock(mtx_);
        return std::exchange(window_, Window{});
    }

    Window total() {
        std::lock_guard lock(mtx_);
        return total_;
    }

private:
    std::mutex mtx_;
    Window window_;
    Window total_;
};

// Reuses the big frame buffers instead of allocating one per frame.
class BufferPool {
public:
    static constexpr size_t kKept = 4;

    std::vector<uint8_t> acquire() {
        std::lock_guard lock(mtx_);
        if (!free_.empty()) {
            auto buf = std::move(free_.back());
            free_.pop_back();
            return buf;
        }
        std::vector<uint8_t> buf;
        buf.reserve(512 * 1024);
        return buf;
    }

    void release(std::vector<uint8_t> buf) {
        std::lock_guard lock(mtx_);
        if (free_.size() < kKept) {
            buf.clear();
            free_.push_back(std::move(buf));
        }
    }

private:
    std::mutex mtx_;
    std::vector<std::vector<uint8_t>> free_;
};

// Paces UDP datagrams at a fixed rate so a frame leaves as a smooth stream instead of a burst that
// overflows the Wi-Fi access point queue (bufferbloat -> seconds of latency).
class UdpPacer {
public:
    using Clock = std::chrono::steady_clock;

    UdpPacer() {
        timer_ = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    ~UdpPacer() {
        if (timer_) CloseHandle(timer_);
    }
    UdpPacer(const UdpPacer&) = delete;
    UdpPacer& operator=(const UdpPacer&) = delete;

    void set_rate_bps(double bps) { bytes_per_us_ = bps / 8.0 / 1e6; }

    void wait_and_account(size_t bytes) {
        const auto now = Clock::now();
        if (next_ < now - std::chrono::milliseconds(2)) {
            next_ = now; // idle gap: do not "save up" credit for a later burst
        }
        while (Clock::now() < next_) {
            const auto left = next_ - Clock::now();
            if (timer_ && left > std::chrono::microseconds(300)) {
                const int64_t wait_100ns =
                    -std::chrono::duration_cast<std::chrono::nanoseconds>(left - std::chrono::microseconds(150)).count() / 100;
                if (wait_100ns < 0) {
                    LARGE_INTEGER due{};
                    due.QuadPart = wait_100ns;
                    SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(timer_, 5);
                    continue;
                }
            }
            if (left > std::chrono::microseconds(1500)) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            } else {
                std::this_thread::yield();
            }
        }
        next_ += std::chrono::nanoseconds(static_cast<int64_t>(bytes / bytes_per_us_ * 1000.0));
    }

private:
    HANDLE timer_ = nullptr;
    double bytes_per_us_ = 40e6 / 8.0 / 1e6;
    Clock::time_point next_{};
};

} // namespace twinscreen
