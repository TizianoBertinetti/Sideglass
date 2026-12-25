#pragma once

#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>

// Lo que decide cómo sale el video por Wi-Fi, sin sockets ni placa: así se puede probar.
namespace twinscreen {

// Delay-based adaptive bitrate for Wi-Fi (same idea as WebRTC's GCC, much simplified).
// The client measures how much the one-way delay grows above its minimum ("queue delay"): that is
// the network buffer filling up, and it shows up *before* packets get lost. React to it fast,
// recover slowly. A missing report also counts as congestion (the control path is choking too).
class RateController {
public:
    using Clock = std::chrono::steady_clock;

    RateController(uint32_t start_bps, uint32_t max_bps)
        : bitrate_(start_bps), max_(max_bps), min_(std::min<uint32_t>(1'500'000, max_bps)) {}

    // Returns the new bitrate if it changed.
    std::optional<uint32_t> on_feedback(const Feedback& fb, Clock::time_point now) {
        std::lock_guard lock(mtx_);
        last_feedback_ = now;
        const uint32_t before = bitrate_;
        if (fb.queue_delay_ms > 80 || fb.lost_frames > 1) {
            decrease(0.65, now);
        } else if (fb.queue_delay_ms > 35 || fb.lost_frames == 1) {
            decrease(0.85, now);
        } else if (fb.queue_delay_ms < 15 && now - last_change_ >= std::chrono::milliseconds(750) &&
                   static_cast<uint64_t>(fb.recv_kbps) * 1000ULL >= static_cast<uint64_t>(bitrate_) * 55ULL / 100ULL) {
            bitrate_ = std::min<uint32_t>(max_, bitrate_ + std::max<uint32_t>(300'000, bitrate_ / 12));
            last_change_ = now;
        }
        last_queue_delay_ = fb.queue_delay_ms;
        return bitrate_ != before ? std::optional<uint32_t>(bitrate_) : std::nullopt;
    }

    std::optional<uint32_t> on_tick(Clock::time_point now) {
        std::lock_guard lock(mtx_);
        if (last_feedback_ == Clock::time_point{} || now - last_feedback_ < std::chrono::milliseconds(1200)) {
            return std::nullopt;
        }
        const uint32_t before = bitrate_;
        decrease(0.7, now);
        last_feedback_ = now; // at most one cut per silent interval
        return bitrate_ != before ? std::optional<uint32_t>(bitrate_) : std::nullopt;
    }

    void arm(Clock::time_point now) {
        std::lock_guard lock(mtx_);
        last_feedback_ = now;
    }

    uint32_t bitrate() {
        std::lock_guard lock(mtx_);
        return bitrate_;
    }
    uint16_t queue_delay() {
        std::lock_guard lock(mtx_);
        return last_queue_delay_;
    }

private:
    void decrease(double factor, Clock::time_point now) {
        // One cut per ~300 ms: reports keep showing the old queue for a while after a cut.
        if (now - last_cut_ < std::chrono::milliseconds(300)) return;
        bitrate_ = std::max<uint32_t>(min_, static_cast<uint32_t>(bitrate_ * factor));
        last_cut_ = now;
        last_change_ = now;
    }

    std::mutex mtx_;
    uint32_t bitrate_;
    uint32_t max_;
    uint32_t min_;
    uint16_t last_queue_delay_ = 0;
    Clock::time_point last_feedback_{};
    Clock::time_point last_change_{};
    Clock::time_point last_cut_{};
};

// Parte un cuadro en datagramas y agrega uno de paridad cada kFecGroupSize. Antes de cada uno llama a
// `pace(bytes, flush)` y después toma la hora con `stamp()`; `send(bytes)` lo manda desde `dgram` y corta
// si devuelve false.
template <class Pace, class Stamp, class Send>
bool split_frame(std::span<const uint8_t> frame, uint8_t flags, uint32_t frame_id, std::span<uint8_t> dgram,
                 Pace&& pace, Stamp&& stamp, Send&& send) {
    const auto frame_size = static_cast<uint32_t>(frame.size());
    const auto count = static_cast<uint16_t>((frame.size() + kUdpMaxPayload - 1) / kUdpMaxPayload);
    std::array<uint8_t, kUdpMaxPayload> parity{};
    const auto put = [&](uint8_t kind, uint16_t index, std::span<const uint8_t> data) {
        const auto header = encode_udp_header(kind, frame_id, index, count, frame_size, stamp());
        std::memcpy(dgram.data(), header.data(), kUdpHeaderSize);
        std::memcpy(dgram.data() + kUdpHeaderSize, data.data(), data.size());
        return send(kUdpHeaderSize + data.size());
    };
    for (uint16_t i = 0; i < count; ++i) {
        const auto chunk = frame.subspan(static_cast<size_t>(i) * kUdpMaxPayload)
                               .first(std::min(kUdpMaxPayload, frame.size() - static_cast<size_t>(i) * kUdpMaxPayload));
        for (size_t b = 0; b < chunk.size(); ++b) parity[b] ^= chunk[b];
        const bool last = i + 1 == count;
        pace(kUdpHeaderSize + chunk.size(), (i & 1) == 0 || last);
        if (!put(flags, i, chunk)) return false;
        if (last || (i + 1) % kFecGroupSize == 0) {
            pace(kUdpHeaderSize + kUdpMaxPayload, true);
            if (!put(static_cast<uint8_t>(flags | kFrameFlagFecParity), static_cast<uint16_t>(i / kFecGroupSize), parity)) {
                return false;
            }
            parity.fill(0);
        }
    }
    return true;
}

} // namespace twinscreen
