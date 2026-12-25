#include "touch_input.hpp"

#include <windows.h>

namespace twinscreen {

namespace {

// Windows reubica los monitores sin avisar a la sesión: se relee dónde está la pantalla.
void refresh_position(DisplayInfo& disp) {
    DEVMODEA dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsExA(disp.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) && dm.dmPelsWidth && dm.dmPelsHeight) {
        disp.left = dm.dmPosition.x;
        disp.top = dm.dmPosition.y;
        disp.width = static_cast<uint16_t>(dm.dmPelsWidth);
        disp.height = static_cast<uint16_t>(dm.dmPelsHeight);
    }
}

void send_wheel(const TouchEvent& ev) {
    INPUT wheel{};
    wheel.type = INPUT_MOUSE;
    wheel.mi.dwFlags = MOUSEEVENTF_WHEEL;
    wheel.mi.mouseData = static_cast<DWORD>(static_cast<int>(ev.y_norm) - 32768);
    SendInput(1, &wheel, sizeof(INPUT));
}

void send_pointer(const DisplayInfo& disp, const TouchEvent& ev) {
    const VirtualDesktop desk{GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                              GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    if (desk.width <= 1 || desk.height <= 1 || disp.width == 0 || disp.height == 0) return;

    const auto [x, y] = to_virtual_desktop(disp, ev, desk);
    constexpr DWORD kMove = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    INPUT inputs[2]{};
    for (INPUT& in : inputs) {
        in.type = INPUT_MOUSE;
        in.mi.dx = x;
        in.mi.dy = y;
        in.mi.dwFlags = kMove;
    }
    UINT count = 1;
    switch (static_cast<TouchAction>(ev.action)) {
        case TouchAction::Move: break;
        case TouchAction::Down: inputs[0].mi.dwFlags |= MOUSEEVENTF_LEFTDOWN; break;
        case TouchAction::Up: inputs[0].mi.dwFlags |= MOUSEEVENTF_LEFTUP; break;
        case TouchAction::RightClick:
            inputs[0].mi.dwFlags |= MOUSEEVENTF_RIGHTDOWN;
            inputs[1].mi.dwFlags |= MOUSEEVENTF_RIGHTUP;
            count = 2;
            break;
        default: return;
    }
    SendInput(count, inputs, sizeof(INPUT));
}

} // namespace

TouchInjector::~TouchInjector() {
    if (!button_down_) return;
    INPUT up{};
    up.type = INPUT_MOUSE;
    up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(1, &up, sizeof(INPUT));
}

void TouchInjector::handle(const TouchEvent& ev) {
    const auto action = static_cast<TouchAction>(ev.action);
    if (action == TouchAction::Wheel) {
        send_wheel(ev);
        return;
    }
    if (action == TouchAction::Down || action == TouchAction::RightClick) refresh_position(display_);
    send_pointer(display_, ev);
    if (action == TouchAction::Down) button_down_ = true;
    else if (action == TouchAction::Up) button_down_ = false;
}

} // namespace twinscreen
