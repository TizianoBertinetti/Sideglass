#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace twinscreen {

// Resource ids embedded in the exe (resources/twinscreen.rc).
inline constexpr int kResVddSettings = 201;
inline constexpr int kResApk = 202;

struct DisplayMode {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hz = 0;
};

enum class DisplayPosition { Right, Left, Top, Bottom };

struct VirtualDisplayStatus {
    bool driver_present = false;  // Virtual Display Driver adapter exists
    bool active = false;          // attached to the desktop (extended)
    std::wstring device;          // \\.\DISPLAYn
    DisplayMode current;
    DisplayPosition position = DisplayPosition::Right;
    std::vector<DisplayMode> modes; // unique sizes, largest first
};

VirtualDisplayStatus query_virtual_display();

// Changes the resolution of a display (no admin needed). Persists in the registry.
bool set_display_mode(const std::wstring& device, const DisplayMode& mode, std::string& err);

// Moves a display relative to the primary monitor (no admin needed). Persists in the registry.
bool set_display_position(const std::wstring& device, DisplayPosition pos, std::string& err);

// Windows "Extend these displays" topology (turns the virtual monitor on). No admin needed.
bool extend_displays(std::string& err);

bool firewall_rules_present();

std::optional<std::vector<uint8_t>> load_resource(int id);
bool has_resource(int id);

// Relaunches this exe elevated (UAC) with --setup and waits. Returns the exit code, or -1 if the
// user cancelled the UAC prompt.
int run_elevated_setup();

// Body of `--setup` (runs elevated): installs the Virtual Display Driver if missing, writes its
// settings (tablet-friendly resolutions), reloads it, and opens the firewall ports.
// Progress goes to %LOCALAPPDATA%\TwinScreen\setup.log.
int perform_setup();

std::filesystem::path setup_log_path();

} // namespace twinscreen
