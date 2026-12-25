#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace twinscreen {

// Resource ids embedded in the exe (resources/twinscreen.rc).
inline constexpr int kResVddSettings = 201;

struct DisplayMode {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hz = 0;
    bool operator==(const DisplayMode&) const = default;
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
    bool active = false;          // attached to the desktop and reachable
    bool parked = false;          // attached but out of reach (see park_virtual_display)
    std::wstring device;          // \\.\DISPLAYn
    DisplayMode current;
    DisplayPosition position = DisplayPosition::Right;
    std::vector<DisplayMode> modes; // unique sizes, largest first
};

// Apagado o estacionado, current y position son los que tenía la última vez (a los que vuelve al prenderlo).
VirtualDisplayStatus query_virtual_display();

// Dónde va el monitor virtual (vw x vh) a un lado del principal: pegado y centrado.
constexpr std::pair<long, long> origin_at(DisplayPosition pos, long px, long py, long pw, long ph, long vw, long vh) {
    switch (pos) {
        case DisplayPosition::Left: return {px - vw, py + (ph - vh) / 2};
        case DisplayPosition::Top: return {px + (pw - vw) / 2, py - vh};
        case DisplayPosition::Bottom: return {px + (pw - vw) / 2, py + ph};
        default: return {px + pw, py + (ph - vh) / 2};
    }
}

struct ScreenRect {
    long x = 0, y = 0, w = 0, h = 0;
};

// Comparten un tramo de borde: el mouse puede pasar de una a la otra. Tocarse en la esquina no alcanza.
constexpr bool share_edge(const ScreenRect& a, const ScreenRect& b) {
    const long over_x = std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x);
    const long over_y = std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y);
    return (over_x >= 0 && over_y > 0) || (over_y >= 0 && over_x > 0);
}

// Lugar en diagonal a un monitor donde una pantalla de vw x vh no comparte borde con ninguno.
inline std::optional<std::pair<long, long>> parking_spot(const std::vector<ScreenRect>& monitors, long vw, long vh) {
    for (const auto& m : monitors) {
        for (const auto& [x, y] : {std::pair{m.x + m.w, m.y + m.h}, std::pair{m.x - vw, m.y + m.h},
                                   std::pair{m.x + m.w, m.y - vh}, std::pair{m.x - vw, m.y - vh}}) {
            const ScreenRect spot{x, y, vw, vh};
            if (std::none_of(monitors.begin(), monitors.end(), [&](const ScreenRect& o) { return share_edge(spot, o); })) {
                return std::pair{x, y};
            }
        }
    }
    return std::nullopt;
}

// Apagar o prender un monitor deja en negro un segundo a los demás; moverlo, no. Mientras el programa está
// abierto y no hay tablet, el virtual espera en diagonal al principal, donde el mouse no llega.
// turn_on_virtual_display() lo devuelve a su lado. Falla si no hay un lugar así: ahí queda apagarlo.
bool park_virtual_display(std::string& err);

// Pasa al monitor principal las ventanas que estén en el virtual estacionado (también las que se abran
// ahí después). turn_on_virtual_display() devuelve las que sigan abiertas.
void sweep_parked_windows();

// Con «Facilitar el movimiento del cursor entre pantallas» (activado de fábrica) el mouse salta a un monitor
// aunque no comparta borde. Mientras el virtual está estacionado, lo limita a los demás. Windows quita el
// límite al cambiar de ventana, así que hay que llamarla seguido.
void hold_cursor();
void release_cursor();

// Saca el monitor virtual del escritorio y recuerda su resolución y su lado; prenderlo los repone.
// Sin permisos de administrador. No lo apaga si es el principal o el único.
bool turn_off_virtual_display(std::string& err);
bool turn_on_virtual_display(std::string& err);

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
