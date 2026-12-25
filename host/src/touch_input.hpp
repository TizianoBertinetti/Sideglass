// Lo que se toca en la tablet, convertido en movimientos y clics del mouse de Windows.
#pragma once

#include "display_manager.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace twinscreen {

enum class TouchAction : uint8_t { Down = 0, Move = 1, Up = 2, RightClick = 3, Wheel = 4 };

// All the monitors together, as GetSystemMetrics(SM_*VIRTUALSCREEN) reports them.
struct VirtualDesktop {
    int left = 0, top = 0, width = 0, height = 0;
};

// Touch position (0..65535 inside the display) -> SendInput position (0..65535 over all the monitors).
inline std::pair<long, long> to_virtual_desktop(const DisplayInfo& disp, const TouchEvent& ev, const VirtualDesktop& desk) {
    const auto axis = [](double norm, int origin, int size, int desk_origin, int desk_size) {
        const double pixel = origin + (norm / 65535.0) * std::max(1, size - 1);
        return std::clamp(std::lround((pixel - desk_origin) * 65535.0 / (desk_size - 1)), 0L, 65535L);
    };
    return {axis(ev.x_norm, disp.left, disp.width, desk.left, desk.width),
            axis(ev.y_norm, disp.top, disp.height, desk.top, desk.height)};
}

// Injects the touches of one session. Releases the button if the tablet leaves in the middle of a drag.
class TouchInjector {
public:
    explicit TouchInjector(DisplayInfo display) : display_(std::move(display)) {}
    ~TouchInjector();
    TouchInjector(const TouchInjector&) = delete;
    TouchInjector& operator=(const TouchInjector&) = delete;

    void handle(const TouchEvent& ev);

private:
    DisplayInfo display_;
    bool button_down_ = false;
};

} // namespace twinscreen
