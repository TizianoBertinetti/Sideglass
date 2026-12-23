#pragma once

// Guided tour: which step comes next, from what the user already did. No windows here (tested apart).

#include <algorithm>
#include <cctype>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace twinscreen {

enum class TourStep {
    Ask,        // is the app already on the tablet?
    Usb,        // install over the cable
    Wireless,   // install over wireless debugging
    Link,       // the user downloads it
    Setup,      // Windows still needs the virtual monitor / firewall rules
    Start,      // INICIAR
    OpenTablet, // open the Tablet section
    ShowQr,
    ScanQr,
    Place,      // connected: where the tablet sits
};

inline constexpr int kTourSteps = 5;

// Installing does not add steps, and pairing is a single one.
constexpr int tour_number(TourStep s) {
    switch (s) {
        case TourStep::Setup: return 2;
        case TourStep::Start: return 3;
        case TourStep::OpenTablet:
        case TourStep::ShowQr:
        case TourStep::ScanQr: return 4;
        case TourStep::Place: return 5;
        default: return 1;
    }
}

struct TourSeen {
    bool needs_setup = false;
    bool running = false;
    bool streaming = false;
    bool tablet_open = false;   // the Tablet section is open
    bool pairing_shown = false; // the QR is on screen
};

// nullopt = stay in the same step.
constexpr std::optional<TourStep> tour_advance(TourStep step, const TourSeen& seen) {
    switch (step) {
        case TourStep::Setup:
            if (!seen.needs_setup) return TourStep::Start;
            break;
        case TourStep::Start:
            if (seen.running) return TourStep::OpenTablet;
            break;
        case TourStep::OpenTablet:
        case TourStep::ShowQr:
        case TourStep::ScanQr: {
            if (seen.streaming) return TourStep::Place;
            if (!seen.running) return TourStep::Start;
            const TourStep want = !seen.tablet_open     ? TourStep::OpenTablet
                                  : !seen.pairing_shown ? TourStep::ShowQr
                                                        : TourStep::ScanQr;
            if (want != step) return want;
            break;
        }
        default: break;
    }
    return std::nullopt;
}

// Skipping a step by hand.
constexpr std::optional<TourStep> tour_skip(TourStep step) {
    switch (step) {
        case TourStep::Setup: return TourStep::Start;
        case TourStep::Start:
        case TourStep::OpenTablet:
        case TourStep::ShowQr:
        case TourStep::ScanQr: return TourStep::Place;
        case TourStep::Place: return std::nullopt;
        default: return TourStep::Setup;
    }
}

// Android's «pair device with QR code»: the tablet reads this name and password, announces itself on the
// network with that name and adb pairs with it. Single use.
struct WirelessPair {
    std::string name;
    std::string password;

    [[nodiscard]] std::string qr() const { return "WIFI:T:ADB;S:" + name + ";P:" + password + ";;"; }

    // Address of the tablet that read the code, from the output of `adb mdns services`.
    [[nodiscard]] std::optional<std::string> address(const std::string& services) const {
        std::istringstream in(services);
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream words(line);
            std::string n, kind, addr;
            if (!(words >> n >> kind >> addr) || n != name || !kind.starts_with("_adb-tls-pairing.")) continue;
            // It ends up in a command line: only what an address can have.
            const bool clean = std::all_of(addr.begin(), addr.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '.' || c == ':' || c == '[' || c == ']' || c == '%';
            });
            if (clean) return addr;
        }
        return std::nullopt;
    }
};

struct TourBox {
    float x = 0, y = 0, w = 0, h = 0;
};

// Where the card goes: below, above or beside what it points at, always whole inside the window.
constexpr TourBox tour_card_place(const std::optional<TourBox>& hole, float card_w, float card_h, float view_w,
                                  float view_h, float gap) {
    TourBox c{0, 0, card_w, card_h};
    const float max_x = std::max(gap, view_w - card_w - gap);
    const float max_y = std::max(gap, view_h - card_h - gap);
    if (!hole) {
        c.x = std::max(gap, (view_w - card_w) / 2);
        c.y = std::max(gap, (view_h - card_h) / 2);
        return c;
    }
    const TourBox& h = *hole;
    c.x = std::clamp(h.x + h.w - card_w, gap, max_x);
    c.y = std::clamp(h.y, gap, max_y);
    if (h.y + h.h + gap + card_h <= view_h - gap) c.y = h.y + h.h + gap;
    else if (h.y - gap - card_h >= gap) c.y = h.y - gap - card_h;
    else if (h.x - gap - card_w >= gap) c.x = h.x - gap - card_w;
    else if (h.x + h.w + gap + card_w <= view_w - gap) c.x = h.x + h.w + gap;
    else c.y = max_y;
    return c;
}

} // namespace twinscreen
