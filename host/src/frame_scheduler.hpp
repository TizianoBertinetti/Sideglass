// Decide cuándo codificar un cuadro. Sin efectos secundarios: se prueba en host/tests.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace twinscreen {

// Las capturas llegan al ritmo de la pantalla y solo cuando algo cambió.
// - Un cambio se codifica apenas llega (esperar suma demora), salvo que se pase del límite de fps. El
//   límite es sobre una grilla: un cuadro puede adelantarse un 30 % del período por el jitter de la
//   captura, pero el promedio no lo supera.
// - Con la pantalla quieta se reenvía el último cuadro a fps/1.8, para que el control de bitrate afine
//   una imagen borrosa. Recién después de kSettle sin cambios: un video de 60 en una pantalla de 90 Hz
//   deja huecos de 22 ms, y un repetido ahí retrasa el cuadro real que viene atrás.
// - Pasado kRefine la imagen ya está nítida: alcanza con un refresco cada kIdleGap, que casi no usa la
//   placa ni la batería de la tablet. Si se perdió un cuadro por Wi-Fi, refine() vuelve al ritmo alto
//   (el cuadro completo que la repara sale más borroso y se afina en los siguientes).
class FrameScheduler {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds kSettle{50}; // más que un cuadro de 24 fps
    static constexpr std::chrono::milliseconds kRefine{1000};
    static constexpr std::chrono::milliseconds kIdleGap{100};

    explicit FrameScheduler(uint16_t fps)
        : period_(std::chrono::microseconds(1'000'000 / fps)),
          // 2 % de aire: una pantalla apenas más rápida que el límite nominal no tiene que perder cuadros
          grid_(std::chrono::microseconds(980'000 / fps)),
          early_(std::chrono::microseconds(300'000 / fps)),
          idle_refresh_(std::chrono::microseconds(1'800'000 / fps)) {}

    [[nodiscard]] uint32_t acquire_timeout_ms(Clock::time_point now) const {
        // Nunca más de un período: los cambios que son solo del cursor se detectan al vencer la espera
        const auto wait = std::clamp<Clock::duration>(target() - now, Clock::duration::zero(), period_);
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(wait).count());
    }

    void mark_dirty(Clock::time_point now) {
        dirty_ = true;
        last_change_ = now;
        refine_from_ = now;
    }

    void refine(Clock::time_point now) { refine_from_ = now; }

    [[nodiscard]] bool should_encode(Clock::time_point now, bool force) const { return force || now >= target(); }

    void on_encoded(Clock::time_point now) {
        next_due_ = std::max(next_due_, now) + grid_;
        last_encode_ = now;
        dirty_ = false;
    }

private:
    [[nodiscard]] Clock::time_point target() const {
        if (dirty_) return next_due_ - early_;
        const bool refining = last_encode_ - refine_from_ < kRefine;
        const Clock::duration gap = refining ? Clock::duration(idle_refresh_) : std::max<Clock::duration>(kIdleGap, idle_refresh_);
        return std::max(last_encode_ + gap, last_change_ + kSettle);
    }

    std::chrono::microseconds period_;
    std::chrono::microseconds grid_;
    std::chrono::microseconds early_;
    std::chrono::microseconds idle_refresh_;
    Clock::time_point next_due_{};
    Clock::time_point last_encode_{};
    Clock::time_point last_change_{};
    Clock::time_point refine_from_{};
    bool dirty_ = true;
};

// Cuándo mandar un cuadro completo (IDR). Pesa mucho más que uno común: por Wi-Fi se piden más
// espaciados, y se repiten cada segundo hasta que la tablet avisa que ya está mostrando imagen.
inline bool key_frame_due(bool requested, bool udp, bool client_rendering, std::chrono::steady_clock::duration since_last) {
    using std::chrono::milliseconds;
    if (requested && since_last >= milliseconds(udp ? 400 : 200)) return true;
    return udp && !client_rendering && since_last >= milliseconds(1000);
}

} // namespace twinscreen
