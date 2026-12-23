#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace twinscreen {

struct DisplayInfo {
    int index = 0;                 // Matches FFmpeg ddagrab output_idx
    std::string id;                // monitor device path: survives reordering, unlike index
    std::string device_name;       // e.g. "\\.\DISPLAY1"
    std::string adapter_name;      // e.g. "AMD Radeon(TM) Graphics" or "Virtual Display Driver"
    std::string monitor_name;      // e.g. "Generic PnP Monitor" / "VDD"
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t refresh_hz = 60;
    int32_t left = 0;
    int32_t top = 0;
    bool is_primary = false;
    bool is_virtual = false;
    bool is_hdr = false;           // Windows HDR / advanced colour active on this output
    uint32_t bits_per_color = 8;
    uint16_t width_mm = 0;         // physical size from the monitor's EDID (0 = unknown / virtual)
    uint16_t height_mm = 0;
};

// Enumerates active Windows displays in DXGI order (matching FFmpeg ddagrab output_idx).
std::vector<DisplayInfo> enumerate_displays();

// Selects a display:
// - If requested_id or requested_index is set, returns that exact display if found.
// - Otherwise (auto), prefers Virtual Display > Secondary display > Primary display.
std::optional<DisplayInfo> pick_best_display(
    const std::vector<DisplayInfo>& displays,
    std::optional<int> requested_index,
    const std::string& requested_id = {}
);

void print_displays(const std::vector<DisplayInfo>& displays);

// Turns Windows HDR ("advanced colour") off for one display. Used only for the virtual display:
// the tablet panel is SDR, and Desktop Duplication of an HDR output returns washed-out colours.
// Returns true if the display is SDR afterwards.
bool disable_advanced_color(const DisplayInfo& display);

} // namespace twinscreen
