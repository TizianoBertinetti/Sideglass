#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace twinscreen {

// Resource ids embedded in the exe (resources/twinscreen.rc).
inline constexpr int kResVddSettings = 201;

struct DisplayMode {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hz = 0;
};

enum class DisplayPosition { Right, Left, Top, Bottom };

// Lado del monitor principal (p*) en el que está el virtual (v*). Mira el borde y no solo la esquina: una
// tablet más alta que el monitor, centrada a la derecha, empieza más arriba que él y no por eso está arriba.
constexpr DisplayPosition side_of(long px, long py, long pw, long ph, long vx, long vy, long vw, long vh) {
    if (vx >= px + pw) return DisplayPosition::Right;
    if (vx + vw <= px) return DisplayPosition::Left;
    if (vy + vh <= py) return DisplayPosition::Top;
    if (vy >= py + ph) return DisplayPosition::Bottom;
    return DisplayPosition::Right;
}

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

// True if the network in use is marked as public: the firewall rules only cover private ones.
// Needs COM initialized on the calling thread.
bool public_network_warning();

std::optional<std::vector<uint8_t>> load_resource(int id);

// Relaunches this exe elevated (UAC) with --setup or --uninstall and waits. Returns the exit code,
// or -1 if the user cancelled the UAC prompt.
int run_elevated(const wchar_t* argument);

// Body of `--setup` (runs elevated): writes the tablet-friendly resolutions (merging, with backup),
// installs the signed Virtual Display Driver if missing (pinned release, SHA-256 checked), opens the
// firewall ports and checks the driver is there. Progress goes to %LOCALAPPDATA%\SideGlass\setup.log.
int perform_setup();

// Body of `--uninstall` (runs elevated): removes only what perform_setup() added.
int perform_uninstall();

std::filesystem::path setup_log_path();

} // namespace twinscreen
