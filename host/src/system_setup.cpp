#include "system_setup.hpp"

#include "app_paths.hpp"
#include "process_util.hpp"

#include <windows.h>
#include <shellapi.h>
#include <setupapi.h>
#include <devguid.h>

#include <algorithm>
#include <cwctype>
#include <format>
#include <fstream>
#include <thread>

namespace twinscreen {

namespace {

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

bool is_vdd_adapter(const DISPLAY_DEVICEW& adapter) {
    if (lower(adapter.DeviceString).find(L"virtual display") != std::wstring::npos) return true;
    DISPLAY_DEVICEW mon{};
    mon.cb = sizeof(mon);
    for (DWORD m = 0; EnumDisplayDevicesW(adapter.DeviceName, m, &mon, 0); ++m) {
        const auto id = lower(mon.DeviceID);
        if (id.find(L"mtt1337") != std::wstring::npos || id.find(L"\\vdd") != std::wstring::npos) return true;
        mon.cb = sizeof(mon);
    }
    return false;
}

std::ofstream& setup_log() {
    static std::ofstream f(setup_log_path(), std::ios::app);
    return f;
}

void slog(const std::string& line) {
    auto& f = setup_log();
    f << line << '\n';
    f.flush();
}

// Restarts the Virtual Display Driver device so it re-reads vdd_settings.xml (admin).
bool restart_vdd_device() {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return false;
    bool done = false;
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
        wchar_t desc[256]{};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_DEVICEDESC, nullptr,
                                               reinterpret_cast<PBYTE>(desc), sizeof(desc), nullptr)) {
            continue;
        }
        if (lower(desc).find(L"virtual display") == std::wstring::npos) continue;
        SP_PROPCHANGE_PARAMS params{};
        params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        params.StateChange = DICS_PROPCHANGE;
        params.Scope = DICS_FLAG_GLOBAL;
        if (SetupDiSetClassInstallParamsW(set, &dev, &params.ClassInstallHeader, sizeof(params)) &&
            SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &dev)) {
            done = true;
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return done;
}

bool query_primary_rect(LONG& x, LONG& y, LONG& w, LONG& h) {
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i, dd.cb = sizeof(dd)) {
        if ((dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) == 0) continue;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
            x = dm.dmPosition.x;
            y = dm.dmPosition.y;
            w = static_cast<LONG>(dm.dmPelsWidth);
            h = static_cast<LONG>(dm.dmPelsHeight);
            return true;
        }
    }
    return false;
}

} // namespace

std::filesystem::path setup_log_path() {
    return app_data_dir() / "setup.log";
}

VirtualDisplayStatus query_virtual_display() {
    VirtualDisplayStatus st;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i, dd.cb = sizeof(dd)) {
        if (!is_vdd_adapter(dd)) continue;
        const bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
        // Several VDD outputs may exist: prefer the one attached to the desktop.
        if (st.driver_present && (st.active || !attached)) continue;
        st.driver_present = true;
        st.active = attached;
        st.device = dd.DeviceName;
        st.modes.clear();

        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
            st.current = {static_cast<uint16_t>(dm.dmPelsWidth), static_cast<uint16_t>(dm.dmPelsHeight),
                          static_cast<uint16_t>(dm.dmDisplayFrequency)};
            LONG px = 0, py = 0, pw = 0, ph = 0;
            if (attached && query_primary_rect(px, py, pw, ph)) {
                const LONG vx = dm.dmPosition.x;
                const LONG vy = dm.dmPosition.y;
                if (vx < px) st.position = DisplayPosition::Left;
                else if (vy < py) st.position = DisplayPosition::Top;
                else if (vy >= py + ph) st.position = DisplayPosition::Bottom;
                else st.position = DisplayPosition::Right;
            }
        }
        for (DWORD m = 0;; ++m) {
            dm = {};
            dm.dmSize = sizeof(dm);
            if (!EnumDisplaySettingsW(dd.DeviceName, m, &dm)) break;
            if (dm.dmBitsPerPel < 32) continue;
            if (dm.dmDisplayFrequency != 60 && dm.dmDisplayFrequency != 90) continue;
            const DisplayMode mode{static_cast<uint16_t>(dm.dmPelsWidth), static_cast<uint16_t>(dm.dmPelsHeight),
                                   static_cast<uint16_t>(dm.dmDisplayFrequency)};
            const bool exists = std::any_of(st.modes.begin(), st.modes.end(), [&](const DisplayMode& x) {
                return x.width == mode.width && x.height == mode.height && x.hz == mode.hz;
            });
            if (!exists) {
                st.modes.push_back(mode);
            }
        }
        std::sort(st.modes.begin(), st.modes.end(), [](const DisplayMode& a, const DisplayMode& b) {
            const uint32_t area_a = static_cast<uint32_t>(a.width) * a.height;
            const uint32_t area_b = static_cast<uint32_t>(b.width) * b.height;
            if (area_a != area_b) return area_a > area_b;
            return a.hz > b.hz;
        });
    }
    return st;
}

bool set_display_mode(const std::wstring& device, const DisplayMode& mode, std::string& err) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &dm);
    dm.dmSize = sizeof(dm);
    dm.dmPelsWidth = mode.width;
    dm.dmPelsHeight = mode.height;
    dm.dmDisplayFrequency = mode.hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | (mode.hz ? DM_DISPLAYFREQUENCY : 0);
    const LONG r = ChangeDisplaySettingsExW(device.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) {
        err = std::format("Windows rechazo el cambio de resolucion (codigo {}).", r);
        return false;
    }
    return true;
}

bool set_display_position(const std::wstring& device, DisplayPosition pos, std::string& err) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
        err = "No se pudo leer la posicion actual del monitor virtual.";
        return false;
    }
    LONG px = 0, py = 0, pw = 0, ph = 0;
    if (!query_primary_rect(px, py, pw, ph)) {
        err = "No se encontro el monitor principal.";
        return false;
    }
    const LONG vw = static_cast<LONG>(dm.dmPelsWidth);
    const LONG vh = static_cast<LONG>(dm.dmPelsHeight);
    switch (pos) {
        case DisplayPosition::Right:
            dm.dmPosition.x = px + pw;
            dm.dmPosition.y = py + (ph - vh) / 2;
            break;
        case DisplayPosition::Left:
            dm.dmPosition.x = px - vw;
            dm.dmPosition.y = py + (ph - vh) / 2;
            break;
        case DisplayPosition::Top:
            dm.dmPosition.x = px + (pw - vw) / 2;
            dm.dmPosition.y = py - vh;
            break;
        case DisplayPosition::Bottom:
            dm.dmPosition.x = px + (pw - vw) / 2;
            dm.dmPosition.y = py + ph;
            break;
    }
    dm.dmFields = DM_POSITION;
    const LONG r1 = ChangeDisplaySettingsExW(device.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (r1 != DISP_CHANGE_SUCCESSFUL) {
        err = std::format("Windows rechazo la nueva posicion (codigo {}).", r1);
        return false;
    }
    const LONG r2 = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    if (r2 != DISP_CHANGE_SUCCESSFUL) {
        err = std::format("No se pudo aplicar la distribucion (codigo {}).", r2);
        return false;
    }
    return true;
}

bool extend_displays(std::string& err) {
    const LONG r = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
    if (r != ERROR_SUCCESS) {
        err = std::format("No se pudo extender el escritorio (codigo {}).", r);
        return false;
    }
    return true;
}

bool firewall_rules_present() {
    const auto tcp = run_process(L"C:\\Windows\\System32\\netsh.exe",
                                 L"advfirewall firewall show rule name=\"TwinScreen Stream (TCP 55101)\"", 8000);
    if (!tcp.ok()) return false;
    const auto udp = run_process(L"C:\\Windows\\System32\\netsh.exe",
                                 L"advfirewall firewall show rule name=\"TwinScreen Discovery (UDP 55100)\"", 8000);
    return udp.ok();
}

std::optional<std::vector<uint8_t>> load_resource(int id) {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    if (!res) return std::nullopt;
    HGLOBAL h = LoadResource(nullptr, res);
    const DWORD size = SizeofResource(nullptr, res);
    const auto* data = static_cast<const uint8_t*>(LockResource(h));
    if (!data || size == 0) return std::nullopt;
    return std::vector<uint8_t>(data, data + size);
}

bool has_resource(int id) {
    return FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)) != nullptr;
}

int run_elevated_setup() {
    const std::wstring exe = exe_path().wstring();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = L"--setup";
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        return GetLastError() == ERROR_CANCELLED ? -1 : -2;
    }
    if (!sei.hProcess) {
        return -2;
    }
    // Longer than winget's own 15 min limit inside perform_setup(), so we never report a failure
    // while the elevated setup is still running.
    const DWORD wait_rc = WaitForSingleObject(sei.hProcess, 20 * 60 * 1000);
    DWORD code = static_cast<DWORD>(-2);
    if (wait_rc == WAIT_OBJECT_0) {
        GetExitCodeProcess(sei.hProcess, &code);
    }
    CloseHandle(sei.hProcess);
    return static_cast<int>(code);
}

int perform_setup() {
    slog("=== TwinScreen setup (administrador) ===");
    int failures = 0;

    // 1. Virtual Display Driver (MIT, github.com/VirtualDrivers/Virtual-Display-Driver).
    if (!query_virtual_display().driver_present) {
        slog("[1/4] Instalando Virtual Display Driver con winget...");
        wchar_t winget[MAX_PATH]{};
        if (SearchPathW(nullptr, L"winget.exe", nullptr, MAX_PATH, winget, nullptr) == 0) {
            slog("  ERROR: winget no esta disponible. Instala 'Virtual Display Driver' manualmente.");
            ++failures;
        } else {
            const auto r = run_process(winget,
                L"install --id VirtualDrivers.Virtual-Display-Driver -e --silent "
                L"--accept-package-agreements --accept-source-agreements --disable-interactivity",
                15 * 60 * 1000);
            slog(r.output);
            if (!r.ok()) {
                slog(std::format("  ERROR: winget termino con codigo {}.", r.exit_code));
                ++failures;
            }
        }
    } else {
        slog("[1/4] Virtual Display Driver ya instalado.");
    }

    // 2. Driver settings: tablet-friendly resolutions (1728x1080 fits the Snapdragon 680 decoder).
    slog("[2/4] Escribiendo C:\\VirtualDisplayDriver\\vdd_settings.xml...");
    if (const auto xml = load_resource(kResVddSettings)) {
        std::error_code ec;
        std::filesystem::create_directories(L"C:\\VirtualDisplayDriver", ec);
        std::ofstream f(L"C:\\VirtualDisplayDriver\\vdd_settings.xml", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(xml->data()), static_cast<std::streamsize>(xml->size()));
        if (!f) {
            slog("  ERROR: no se pudo escribir el archivo.");
            ++failures;
        }
    } else {
        slog("  ERROR: el exe no trae vdd_settings.xml embebido.");
        ++failures;
    }

    // 3. Reload the driver so the new modes appear.
    slog("[3/4] Reiniciando el monitor virtual para aplicar las resoluciones...");
    if (!restart_vdd_device()) {
        slog("  Aviso: no se pudo reiniciar el driver; las resoluciones nuevas aparecen al reiniciar Windows.");
    } else {
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }

    // 4. Firewall (private networks): stream TCP 55101 + discovery UDP 55100.
    slog("[4/4] Abriendo puertos en el Firewall de Windows (red privada)...");
    const std::wstring netsh = L"C:\\Windows\\System32\\netsh.exe";
    struct Rule { const wchar_t* name; const wchar_t* proto; int port; };
    for (const Rule& rule : {Rule{L"TwinScreen Stream (TCP 55101)", L"TCP", 55101},
                             Rule{L"TwinScreen Discovery (UDP 55100)", L"UDP", 55100}}) {
        if (run_process(netsh, std::format(L"advfirewall firewall show rule name=\"{}\"", rule.name)).ok()) {
            slog("  Regla existente: " + narrow(rule.name));
            continue;
        }
        const auto r = run_process(netsh, std::format(
            L"advfirewall firewall add rule name=\"{}\" dir=in action=allow protocol={} localport={} profile=private",
            rule.name, rule.proto, rule.port));
        slog((r.ok() ? "  Regla creada: " : "  ERROR creando regla: ") + narrow(rule.name));
        if (!r.ok()) ++failures;
    }

    slog(failures == 0 ? "=== Listo ===" : std::format("=== Terminado con {} error(es) ===", failures));
    return failures == 0 ? 0 : 1;
}

} // namespace twinscreen
