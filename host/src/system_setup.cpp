#include "system_setup.hpp"

#include "app_paths.hpp"
#include "logic.hpp"
#include "process_util.hpp"
#include "secure.hpp"

#include <windows.h>
#include <shellapi.h>
#include <setupapi.h>
#include <devguid.h>
#include <initguid.h>
#include <devpkey.h>
#include <newdev.h>
#include <dwmapi.h>
#include <netlistmgr.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <thread>

namespace twinscreen {

namespace {

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

// Por identificador, no por nombre: Parsec y otros también se llaman "Virtual Display".
bool is_vdd_adapter(const DISPLAY_DEVICEW& adapter) {
    if (is_vdd_device_id(adapter.DeviceID)) return true;
    DISPLAY_DEVICEW mon{};
    mon.cb = sizeof(mon);
    for (DWORD m = 0; EnumDisplayDevicesW(adapter.DeviceName, m, &mon, 0); ++m) {
        if (is_vdd_device_id(mon.DeviceID)) return true;
        mon.cb = sizeof(mon);
    }
    return false;
}

bool has_vdd_hardware_id(HDEVINFO set, SP_DEVINFO_DATA& dev) {
    wchar_t ids[512]{};
    return SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, nullptr, reinterpret_cast<PBYTE>(ids),
                                             sizeof(ids) - 2 * sizeof(wchar_t), nullptr) &&
           is_vdd_device_id(ids);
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
        if (!has_vdd_hardware_id(set, dev)) continue;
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

// Driver firmado oficial (MIT) de github.com/VirtualDrivers/Virtual-Display-Driver, versión fija con
// hash: el paquete de winget con el mismo nombre solo trae la app VDD Control, no el driver.
constexpr wchar_t kVddUrl[] = L"https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/"
                              L"26.12.3/VirtualDisplayDriver-x64.Driver.Only.zip";
constexpr char kVddSha256[] = "9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066";
constexpr wchar_t kVddHardwareId[] = L"Root\\MttVDD";
constexpr wchar_t kVddSettings[] = L"C:\\VirtualDisplayDriver\\vdd_settings.xml";
// Lo que agregó SideGlass, para poder sacarlo. HKLM: solo lo escribe un administrador.
constexpr wchar_t kMarkerKey[] = L"SOFTWARE\\SideGlass";

struct Rule {
    const wchar_t* name;
    const wchar_t* proto;
    int port;
};
constexpr Rule kRules[] = {{L"SideGlass Stream (TCP 55101)", L"TCP", 55101},
                           {L"SideGlass Discovery (UDP 55100)", L"UDP", 55100}};
constexpr const wchar_t* kOldRules[] = {L"TwinScreen Stream (TCP 55101)", L"TwinScreen Discovery (UDP 55100)"};

// Ruta completa: el proceso elevado no puede buscar ejecutables en la carpeta del exe ni en el PATH.
std::wstring system32(const wchar_t* name) {
    wchar_t dir[MAX_PATH]{};
    GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\" + name;
}

void set_marker_dword(const wchar_t* name, DWORD value) {
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, kMarkerKey, name, REG_DWORD, &value, sizeof(value));
}

DWORD marker_dword(const wchar_t* name) {
    DWORD value = 0, size = sizeof(value);
    RegGetValueW(HKEY_LOCAL_MACHINE, kMarkerKey, name, RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value;
}

void set_marker_text(const wchar_t* name, const std::wstring& value) {
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, kMarkerKey, name, REG_SZ, value.c_str(),
                    static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
}

std::wstring marker_text(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kMarkerKey, name, RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS) {
        return {};
    }
    return value;
}

std::optional<std::string> read_file(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// Copia fechada antes de tocar un archivo que puede tener cambios del usuario. Vacío si no se pudo.
std::filesystem::path back_up(const std::filesystem::path& path) {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    auto backup = path;
    backup += std::format(L".sideglass-{:04}{:02}{:02}-{:02}{:02}{:02}-{:03}.bak", t.wYear, t.wMonth, t.wDay,
                          t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    std::error_code ec;
    std::filesystem::copy_file(path, backup, ec);
    if (ec) return {};
    slog("  Respaldo: " + narrow(backup.wstring()));
    return backup;
}

bool write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    f.close();
    return !f.fail();
}

// Escribe las resoluciones sin pisar una configuración ajena: respaldo y solo se agrega lo que falta.
// Devuelve true si cambió el archivo.
bool write_vdd_settings(int& failures) {
    const auto ours = load_resource(kResVddSettings);
    if (!ours) {
        slog("  ERROR: el exe no trae vdd_settings.xml embebido.");
        ++failures;
        return false;
    }
    const std::string ours_text(ours->begin(), ours->end());
    const std::filesystem::path path(kVddSettings);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    std::string content = ours_text;
    const auto existing = read_file(path);
    if (existing) {
        const auto merged = merge_vdd_settings(*existing, ours_text);
        if (!merged) {
            slog("  Ya hay un vdd_settings.xml con las resoluciones (o con otro formato): no se toca.");
            return false;
        }
        const auto backup = back_up(path);
        if (backup.empty()) {
            slog("  ERROR: no se pudo respaldar el vdd_settings.xml existente: no se modifica.");
            ++failures;
            return false;
        }
        if (marker_dword(L"SettingsCreated") == 0 && marker_text(L"SettingsBackup").empty()) {
            set_marker_text(L"SettingsBackup", backup.wstring());
        }
        content = *merged;
    }
    if (!write_file(path, content)) {
        slog("  ERROR: no se pudo escribir el archivo.");
        ++failures;
        return false;
    }
    if (!existing) set_marker_dword(L"SettingsCreated", 1);
    return true;
}

// Instala el dispositivo raíz y su driver (lo mismo que hace "devcon install").
bool install_root_driver(const std::filesystem::path& inf) {
    HDEVINFO set = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_DISPLAY, nullptr);
    if (set == INVALID_HANDLE_VALUE) return false;
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    wchar_t ids[64]{}; // lista doblemente terminada en cero
    wcscpy_s(ids, kVddHardwareId);
    const DWORD ids_size = static_cast<DWORD>((wcslen(ids) + 2) * sizeof(wchar_t));
    bool ok = SetupDiCreateDeviceInfoW(set, L"Display", &GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DICD_GENERATE_ID, &dev) &&
              SetupDiSetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, reinterpret_cast<const BYTE*>(ids), ids_size) &&
              SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dev);
    if (!ok) {
        slog(std::format("  ERROR: no se pudo crear el dispositivo virtual ({}).", GetLastError()));
    } else {
        BOOL reboot = FALSE;
        ok = UpdateDriverForPlugAndPlayDevicesW(nullptr, kVddHardwareId, inf.c_str(), INSTALLFLAG_FORCE, &reboot) != FALSE;
        if (!ok) {
            slog(std::format("  ERROR: Windows no instaló el driver (0x{:08x}).", GetLastError()));
            SetupDiCallClassInstaller(DIF_REMOVE, set, &dev); // no dejar un dispositivo sin driver
        } else if (reboot) {
            slog("  Windows pide reiniciar la PC para terminar.");
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return ok;
}

bool download_and_install_driver() {
    wchar_t windir[MAX_PATH]{};
    GetWindowsDirectoryW(windir, MAX_PATH);
    std::array<uint8_t, 8> tag{};
    if (!random_bytes(tag)) return false;
    // Carpeta nueva creada por el proceso elevado: otro proceso del usuario no puede cambiar los archivos.
    const auto dir = std::filesystem::path(windir) / L"Temp" / (L"SideGlass-" + widen(hex(tag)));
    std::error_code ec;
    if (!std::filesystem::create_directory(dir, ec)) {
        slog("  ERROR: no se pudo crear la carpeta temporal.");
        return false;
    }
    struct Cleanup {
        const std::filesystem::path& dir;
        ~Cleanup() {
            std::error_code e;
            std::filesystem::remove_all(dir, e);
        }
    } cleanup{dir};

    const auto zip = dir / L"vdd.zip";
    const auto dl = run_process(system32(L"curl.exe"),
                                std::format(L"-q -fsSL --proto =https --max-time 300 -o \"{}\" {}", zip.wstring(), kVddUrl),
                                310'000);
    const auto data = dl.ok() ? read_file(zip) : std::nullopt;
    if (!data) {
        slog("  ERROR: no se pudo descargar el driver (¿hay internet?). " + dl.output);
        return false;
    }
    if (hex(sha256({reinterpret_cast<const uint8_t*>(data->data()), data->size()})) != kVddSha256) {
        slog("  ERROR: el SHA-256 del archivo descargado no coincide: no se instala.");
        return false;
    }
    const auto tar = run_process(system32(L"tar.exe"),
                                 std::format(L"-xf \"{}\" -C \"{}\"", zip.wstring(), dir.wstring()), 60'000);
    if (!tar.ok()) {
        slog("  ERROR: no se pudo descomprimir el driver. " + tar.output);
        return false;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (lower(entry.path().filename().wstring()) == L"mttvdd.inf") {
            slog("  Instalando (si Windows pregunta si confiás en el editor, tocá Instalar)...");
            return install_root_driver(entry.path());
        }
    }
    slog("  ERROR: el archivo descargado no trae MttVDD.inf.");
    return false;
}

// Deshace write_vdd_settings() sin perder lo que el usuario haya cambiado después: nunca restaura el
// respaldo viejo encima; borra el archivo creado solo si sigue igual, y de uno ajeno saca solo lo agregado.
void undo_vdd_settings(int& failures) {
    const bool created = marker_dword(L"SettingsCreated") != 0;
    const auto original_path = marker_text(L"SettingsBackup");
    if (!created && original_path.empty()) {
        slog("  SideGlass no lo modificó: se deja.");
        return;
    }
    const std::filesystem::path path(kVddSettings);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && !ec) return;
    const auto current = read_file(path);
    const auto resource = load_resource(kResVddSettings);
    if (!current || !resource) {
        slog("  ERROR: no se pudo leer la configuración: no se toca.");
        ++failures;
        return;
    }
    const std::string ours(resource->begin(), resource->end());
    if (created) {
        if (*current != ours) {
            slog("  El archivo cambió desde que lo creó SideGlass: se deja como está.");
        } else if (!std::filesystem::remove(path, ec)) {
            slog("  ERROR: no se pudo borrar el archivo.");
            ++failures;
        }
        return;
    }
    const auto original = read_file(original_path);
    if (!original) {
        slog("  No está el respaldo original (" + narrow(original_path) + "): el archivo se deja como está.");
        return;
    }
    const auto stripped = remove_added_resolutions(*current, ours, *original);
    if (!stripped) {
        slog("  No queda ninguna resolución agregada por SideGlass.");
        return;
    }
    if (back_up(path).empty() || !write_file(path, *stripped)) {
        slog("  ERROR: no se pudo respaldar o escribir el archivo.");
        ++failures;
        return;
    }
    slog("  Se quitaron las resoluciones que agregó SideGlass; el resto queda igual.");
}

// Un dispositivo ya creado (p. ej. deshabilitado) no aparece como pantalla: no hay que crear otro.
bool vdd_device_exists() {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return false;
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    bool found = false;
    for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
        found = has_vdd_hardware_id(set, dev);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// Saca los dispositivos de Virtual Display Driver y devuelve sus paquetes (oemNN.inf).
std::vector<std::wstring> remove_vdd_devices(int& failures) {
    std::vector<std::wstring> infs;
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, 0);
    if (set == INVALID_HANDLE_VALUE) {
        slog(std::format("  ERROR: no se pudo listar los adaptadores de pantalla ({}).", GetLastError()));
        ++failures;
        return infs;
    }
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    DWORD i = 0;
    for (; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
        if (!has_vdd_hardware_id(set, dev)) continue;
        wchar_t inf[MAX_PATH]{};
        DEVPROPTYPE type = 0;
        if (SetupDiGetDevicePropertyW(set, &dev, &DEVPKEY_Device_DriverInfPath, &type, reinterpret_cast<PBYTE>(inf),
                                      sizeof(inf) - sizeof(wchar_t), nullptr, 0) &&
            lower(inf).starts_with(L"oem")) {
            infs.emplace_back(inf);
        }
        if (!SetupDiCallClassInstaller(DIF_REMOVE, set, &dev)) {
            slog(std::format("  ERROR: no se pudo quitar el dispositivo ({}).", GetLastError()));
            ++failures;
        }
    }
    if (const DWORD err = GetLastError(); err != ERROR_NO_MORE_ITEMS) {
        slog(std::format("  ERROR: no se terminó de listar los adaptadores de pantalla ({}).", err));
        ++failures;
    }
    SetupDiDestroyDeviceInfoList(set);
    return infs;
}

// Windows reutiliza los números oemNN.inf: antes de borrar uno anotado en un intento anterior se
// comprueba que siga siendo el de Virtual Display Driver.
bool inf_is_vdd(const std::wstring& inf) {
    wchar_t windir[MAX_PATH]{};
    GetWindowsDirectoryW(windir, MAX_PATH);
    auto text = read_file(std::filesystem::path(windir) / L"INF" / inf);
    if (!text) return false;
    std::erase(*text, '\0'); // puede venir en UTF-16
    for (auto& c : *text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text->find("mttvdd") != std::string::npos;
}

// Quita el driver que instaló SideGlass. Lo que falle queda anotado para reintentar.
void uninstall_vdd_driver(int& failures) {
    std::vector<std::wstring> infs;
    std::wistringstream saved(marker_text(L"DriverPackages"));
    for (std::wstring inf; saved >> inf;) {
        if (inf_is_vdd(inf)) infs.push_back(inf);
    }
    const int before = failures;
    for (const auto& inf : remove_vdd_devices(failures)) {
        if (std::find(infs.begin(), infs.end(), inf) == infs.end()) infs.push_back(inf);
    }
    std::wstring pending;
    for (const auto& inf : infs) {
        const auto r = run_process(system32(L"pnputil.exe"), L"/delete-driver " + inf + L" /uninstall", 60'000);
        const bool reboot = r.started && !r.timed_out && r.exit_code == ERROR_SUCCESS_REBOOT_REQUIRED;
        if (r.ok() || reboot) continue;
        slog("  ERROR: el paquete " + narrow(inf) + " quedó en el almacén de drivers.");
        ++failures;
        pending += inf + L" ";
    }
    set_marker_text(L"DriverPackages", pending);
    if (failures == before) set_marker_dword(L"DriverInstalled", 0);
}

} // namespace

std::filesystem::path setup_log_path() {
    return app_data_dir() / "setup.log";
}

namespace {

// Resolución y lado del monitor virtual la última vez que se apagó.
struct LastMonitor {
    DisplayMode mode;
    DisplayPosition position = DisplayPosition::Right;
};

std::filesystem::path last_monitor_path() {
    return app_data_dir() / "monitor.txt";
}

void save_last_monitor(const LastMonitor& m) {
    std::ofstream(last_monitor_path(), std::ios::trunc)
        << m.mode.width << ' ' << m.mode.height << ' ' << m.mode.hz << ' ' << static_cast<int>(m.position) << '\n';
}

std::optional<LastMonitor> load_last_monitor() {
    std::ifstream f(last_monitor_path());
    LastMonitor m;
    int side = 0;
    if (!(f >> m.mode.width >> m.mode.height >> m.mode.hz >> side) || !m.mode.width || !m.mode.height) return std::nullopt;
    m.position = static_cast<DisplayPosition>(std::clamp(side, 0, 3));
    return m;
}

// Monitores del escritorio, sin contar ese.
std::vector<ScreenRect> other_monitors(const std::wstring& device) {
    std::vector<ScreenRect> out;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i, dd.cb = sizeof(dd)) {
        if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0 || device == dd.DeviceName) continue;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) continue;
        out.push_back({dm.dmPosition.x, dm.dmPosition.y, static_cast<LONG>(dm.dmPelsWidth), static_cast<LONG>(dm.dmPelsHeight)});
    }
    return out;
}

// No se saca el virtual si es el principal o el único: el usuario se quedaría sin escritorio.
bool can_leave_desktop(const std::wstring& device, std::string& err) {
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i, dd.cb = sizeof(dd)) {
        if ((dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) && device != dd.DeviceName) return true;
    }
    err = "El monitor virtual es el principal o el único: queda prendido.";
    return false;
}

void move_display(const std::wstring& device, LONG x, LONG y) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    dm.dmPosition.x = x;
    dm.dmPosition.y = y;
    dm.dmFields = DM_POSITION;
    ChangeDisplaySettingsExW(device.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
}

HMONITOR monitor_of(const std::wstring& device) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &dm)) return nullptr;
    return MonitorFromPoint(POINT{dm.dmPosition.x + 1, dm.dmPosition.y + 1}, MONITOR_DEFAULTTONULL);
}

// Prender, estacionar y apagar llegan del hilo de sesión, de las tareas de la ventana y del cierre de Windows.
std::recursive_mutex g_parking;

// Ventanas que se pasaron al principal al estacionar. Se toca con g_parking.
std::vector<HWND> g_moved;

// Rectángulo que abarca los demás monitores mientras el virtual está estacionado. Se toca con g_parking.
std::optional<RECT> g_fence;
POINT g_last_cursor{};

bool inside(const RECT& in, const RECT& out) {
    return in.left >= out.left && in.top >= out.top && in.right <= out.right && in.bottom <= out.bottom;
}

struct MoveCtx {
    HMONITOR from = nullptr;
    HMONITOR to = nullptr;
    std::vector<HWND> windows;
};

BOOL CALLBACK collect_window(HWND h, LPARAM lp) {
    auto& ctx = *reinterpret_cast<MoveCtx*>(lp);
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(h, &wp)) return TRUE;
    const HMONITOR at = IsIconic(h) ? MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONULL)
                                    : MonitorFromWindow(h, MONITOR_DEFAULTTONULL);
    if (at != ctx.from) return TRUE;
    const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
    if ((style & WS_CAPTION) != WS_CAPTION && !(style & WS_THICKFRAME)) return TRUE; // barra de tareas, escritorio, avisos
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    ctx.windows.push_back(h);
    return TRUE;
}

// Misma posición relativa en el otro monitor, sin salirse, y maximizada o minimizada como estaba.
bool move_window(HWND h, HMONITOR from, HMONITOR to) {
    MONITORINFO a{}, b{};
    a.cbSize = b.cbSize = sizeof(MONITORINFO);
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetMonitorInfoW(from, &a) || !GetMonitorInfoW(to, &b) || !GetWindowPlacement(h, &wp)) return false;
    RECT& r = wp.rcNormalPosition;
    const LONG w = std::min(r.right - r.left, b.rcWork.right - b.rcWork.left);
    const LONG t = std::min(r.bottom - r.top, b.rcWork.bottom - b.rcWork.top);
    const LONG x = std::clamp(b.rcWork.left + (r.left - a.rcWork.left), b.rcWork.left, b.rcWork.right - w);
    const LONG y = std::clamp(b.rcWork.top + (r.top - a.rcWork.top), b.rcWork.top, b.rcWork.bottom - t);
    r = {x, y, x + w, y + t};
    const UINT show = wp.showCmd;
    wp.flags |= WPF_ASYNCWINDOWPLACEMENT; // una ventana colgada no frena a SideGlass
    if (show == SW_SHOWMAXIMIZED) {
        wp.showCmd = SW_SHOWNOACTIVATE; // maximizada hay que soltarla para cambiarla de monitor
        if (!SetWindowPlacement(h, &wp)) return false;
        return ShowWindowAsync(h, SW_SHOWMAXIMIZED) != FALSE;
    }
    wp.showCmd = show == SW_SHOWMINIMIZED ? SW_SHOWMINNOACTIVE : SW_SHOWNOACTIVATE;
    return SetWindowPlacement(h, &wp) != FALSE;
}

} // namespace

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
                st.position = side_of(px, py, pw, ph, dm.dmPosition.x, dm.dmPosition.y,
                                      static_cast<LONG>(dm.dmPelsWidth), static_cast<LONG>(dm.dmPelsHeight));
            }
        }
        if (attached) {
            const auto others = other_monitors(st.device);
            const ScreenRect me{dm.dmPosition.x, dm.dmPosition.y, static_cast<LONG>(dm.dmPelsWidth),
                                static_cast<LONG>(dm.dmPelsHeight)};
            st.parked = !others.empty() && std::none_of(others.begin(), others.end(), [&](const ScreenRect& o) {
                return share_edge(me, o);
            });
            if (st.parked) st.active = false;
        }
        if (!st.active) {
            if (const auto last = load_last_monitor()) {
                st.current = last->mode;
                st.position = last->position;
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
    const auto [x, y] = origin_at(pos, px, py, pw, ph, vw, vh);
    dm.dmPosition.x = x;
    dm.dmPosition.y = y;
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

bool turn_off_virtual_display(std::string& err) {
    std::lock_guard lock(g_parking);
    release_cursor();
    const auto st = query_virtual_display();
    if (!st.active && !st.parked) return true;
    if (!can_leave_desktop(st.device, err)) return false;
    if (st.active) save_last_monitor({st.current, st.position});
    g_moved.clear(); // al apagarlo, Windows acomoda las ventanas solo
    DEVMODEW dm{}; // 0x0 = fuera del escritorio
    dm.dmSize = sizeof(dm);
    dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
    LONG r = ChangeDisplaySettingsExW(st.device.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (r == DISP_CHANGE_SUCCESSFUL) r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    const auto now = query_virtual_display();
    if (r != DISP_CHANGE_SUCCESSFUL || now.active || now.parked) {
        err = std::format("Windows no apagó el monitor virtual (código {}).", r);
        return false;
    }
    return true;
}

bool park_virtual_display(std::string& err) {
    std::lock_guard lock(g_parking);
    const auto st = query_virtual_display();
    if (st.parked || !st.active) return true;
    if (!can_leave_desktop(st.device, err)) return false;
    const auto spot = parking_spot(other_monitors(st.device), st.current.width, st.current.height);
    if (!spot) {
        err = "No hay una esquina libre para el monitor virtual.";
        return false;
    }
    save_last_monitor({st.current, st.position});
    move_display(st.device, spot->first, spot->second);
    if (!query_virtual_display().parked) {
        err = "Windows acomodó el monitor virtual en otro lugar.";
        return false;
    }
    sweep_parked_windows();
    return true;
}

void hold_cursor() {
    std::lock_guard lock(g_parking);
    if (!g_fence) return;
    RECT now{};
    // Un juego puede tener su propio límite, más chico: ese se respeta.
    if (GetClipCursor(&now) && !inside(now, *g_fence)) ClipCursor(&*g_fence);
    POINT p{};
    if (!GetCursorPos(&p)) return;
    if (PtInRect(&*g_fence, p)) g_last_cursor = p;
    else SetCursorPos(g_last_cursor.x, g_last_cursor.y);
}

void release_cursor() {
    std::lock_guard lock(g_parking);
    if (!g_fence) return;
    RECT now{};
    if (GetClipCursor(&now) && EqualRect(&now, &*g_fence)) ClipCursor(nullptr);
    g_fence.reset();
}

void sweep_parked_windows() {
    std::lock_guard lock(g_parking);
    const auto st = query_virtual_display();
    if (!st.parked) {
        release_cursor();
        return;
    }
    RECT all{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
    for (const auto& m : other_monitors(st.device)) {
        all = {std::min(all.left, m.x), std::min(all.top, m.y), std::max(all.right, m.x + m.w), std::max(all.bottom, m.y + m.h)};
    }
    if (all.left < all.right) g_fence = all;
    hold_cursor();
    MoveCtx ctx;
    ctx.from = monitor_of(st.device);
    ctx.to = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!ctx.from || ctx.from == ctx.to) return;
    POINT cursor{};
    if (GetCursorPos(&cursor) && MonitorFromPoint(cursor, MONITOR_DEFAULTTONULL) == ctx.from) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(ctx.to, &mi)) {
            SetCursorPos((mi.rcMonitor.left + mi.rcMonitor.right) / 2, (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2);
        }
    }
    EnumWindows(collect_window, reinterpret_cast<LPARAM>(&ctx));
    for (const HWND h : ctx.windows) {
        if (!move_window(h, ctx.from, ctx.to)) continue;
        if (std::find(g_moved.begin(), g_moved.end(), h) == g_moved.end()) g_moved.push_back(h);
    }
}

bool turn_on_virtual_display(std::string& err) {
    std::lock_guard lock(g_parking);
    release_cursor();
    auto st = query_virtual_display();
    if (st.active) return true;
    LONG ax = 0, ay = 0, aw = 0, ah = 0;
    if (st.parked && query_primary_rect(ax, ay, aw, ah)) {
        const auto [x, y] = origin_at(st.position, ax, ay, aw, ah, st.current.width, st.current.height);
        move_display(st.device, x, y);
        if (query_virtual_display().active) {
            const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            const HMONITOR tablet = monitor_of(st.device);
            for (const HWND h : g_moved) {
                if (!IsWindow(h)) continue;
                // Una ventana minimizada figura en -32000: vale el lugar al que volvería
                WINDOWPLACEMENT wp{};
                wp.length = sizeof(wp);
                const HMONITOR where = IsIconic(h) && GetWindowPlacement(h, &wp)
                                           ? MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONEAREST)
                                           : MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
                if (where == primary) move_window(h, primary, tablet);
            }
            g_moved.clear();
            return true;
        }
    }
    if (!st.driver_present) {
        err = "No hay monitor virtual instalado.";
        return false;
    }
    LONG px = 0, py = 0, pw = 0, ph = 0;
    if (st.current.width && st.current.height && query_primary_rect(px, py, pw, ph)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = st.current.width;
        dm.dmPelsHeight = st.current.height;
        dm.dmDisplayFrequency = st.current.hz;
        dm.dmBitsPerPel = 32;
        const auto [x, y] = origin_at(st.position, px, py, pw, ph, st.current.width, st.current.height);
        dm.dmPosition.x = x;
        dm.dmPosition.y = y;
        dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                      (st.current.hz ? DM_DISPLAYFREQUENCY : 0);
        if (ChangeDisplaySettingsExW(st.device.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr) ==
            DISP_CHANGE_SUCCESSFUL) {
            ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
        }
    }
    // Primera vez, o Windows no aceptó lo recordado: que extienda el escritorio como él quiera.
    if (!query_virtual_display().active && !extend_displays(err)) return false;
    for (int i = 0; i < 30; ++i) { // tarda un instante en aparecer
        if (query_virtual_display().active) return true;
        Sleep(100);
    }
    err = "Windows no prendió el monitor virtual.";
    return false;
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
    return std::all_of(std::begin(kRules), std::end(kRules), [](const Rule& rule) {
        return run_process(system32(L"netsh.exe"),
                           std::format(L"advfirewall firewall show rule name=\"{}\"", rule.name), 8000)
            .ok();
    });
}

bool public_network_warning() {
    Microsoft::WRL::ComPtr<INetworkListManager> manager;
    if (FAILED(CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&manager)))) return false;
    Microsoft::WRL::ComPtr<IEnumNetworks> list;
    if (FAILED(manager->GetNetworks(NLM_ENUM_NETWORK_CONNECTED, &list))) return false;
    std::vector<NetworkInfo> nets;
    for (;;) {
        Microsoft::WRL::ComPtr<INetwork> net;
        ULONG got = 0;
        if (list->Next(1, &net, &got) != S_OK || got == 0) break;
        NLM_NETWORK_CATEGORY category = NLM_NETWORK_CATEGORY_PRIVATE;
        VARIANT_BOOL internet = VARIANT_FALSE;
        if (FAILED(net->GetCategory(&category))) continue;
        net->get_IsConnectedToInternet(&internet);
        nets.push_back({category == NLM_NETWORK_CATEGORY_PUBLIC, internet == VARIANT_TRUE});
    }
    return should_warn_public_network(nets);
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

int run_elevated(const wchar_t* argument) {
    const std::wstring exe = exe_path().wstring();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = argument;
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        return GetLastError() == ERROR_CANCELLED ? -1 : -2;
    }
    if (!sei.hProcess) {
        return -2;
    }
    // Longer than the download + install limits inside perform_setup(), so we never report a failure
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
    slog("=== SideGlass: configurar Windows (administrador) ===");
    int failures = 0;

    // 1. Resoluciones, antes de instalar el driver para que las lea al arrancar.
    slog("[1/4] Resoluciones del monitor virtual (C:\\VirtualDisplayDriver\\vdd_settings.xml)...");
    const bool had_driver = query_virtual_display().driver_present;
    const bool changed = write_vdd_settings(failures);

    // 2. Virtual Display Driver.
    if (had_driver) {
        slog("[2/4] Virtual Display Driver ya instalado.");
        if (changed && !restart_vdd_device()) {
            slog("  Aviso: no se pudo reiniciar el driver; las resoluciones nuevas aparecen al reiniciar Windows.");
        }
    } else if (vdd_device_exists()) {
        slog("[2/4] Virtual Display Driver ya está en la PC pero no funciona: habilitalo en el Administrador "
             "de dispositivos (Adaptadores de pantalla) o reiniciá la PC.");
    } else {
        slog("[2/4] Descargando e instalando Virtual Display Driver 26.12.3...");
        if (download_and_install_driver()) set_marker_dword(L"DriverInstalled", 1);
        else ++failures;
    }

    // 3. Firewall (redes privadas): stream TCP 55101 + descubrimiento UDP 55100.
    slog("[3/4] Abriendo puertos en el Firewall de Windows (red privada)...");
    const std::wstring netsh = system32(L"netsh.exe");
    for (const wchar_t* old : kOldRules) {
        run_process(netsh, std::format(L"advfirewall firewall delete rule name=\"{}\"", old));
    }
    for (const Rule& rule : kRules) {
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

    // 4. No decir "listo" si el monitor virtual no quedó instalado.
    slog("[4/4] Comprobando el monitor virtual...");
    bool present = false;
    for (int i = 0; i < 30 && !(present = query_virtual_display().driver_present); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (present) {
        slog("  Monitor virtual instalado.");
    } else {
        slog("  ERROR: el monitor virtual no aparece. Probá reiniciar la PC o instalalo a mano desde "
             "github.com/VirtualDrivers/Virtual-Display-Driver");
        ++failures;
    }

    slog(failures == 0 ? "=== Listo ===" : std::format("=== Terminado con {} error(es) ===", failures));
    return failures == 0 ? 0 : 1;
}

int perform_uninstall() {
    slog("=== SideGlass: quitar lo agregado a Windows (administrador) ===");
    int failures = 0;

    if (marker_dword(L"DriverInstalled") != 0) {
        slog("[1/3] Quitando el Virtual Display Driver que instaló SideGlass...");
        uninstall_vdd_driver(failures);
    } else {
        slog("[1/3] No hay un driver instalado por SideGlass para quitar.");
    }

    slog("[2/3] Configuración del monitor virtual...");
    undo_vdd_settings(failures);

    slog("[3/3] Quitando las reglas del firewall...");
    const std::wstring netsh = system32(L"netsh.exe");
    for (const Rule& rule : kRules) {
        run_process(netsh, std::format(L"advfirewall firewall delete rule name=\"{}\"", rule.name));
    }
    for (const wchar_t* old : kOldRules) {
        run_process(netsh, std::format(L"advfirewall firewall delete rule name=\"{}\"", old));
    }

    if (failures == 0) RegDeleteKeyW(HKEY_LOCAL_MACHINE, kMarkerKey);
    slog(failures == 0 ? "=== Listo ===" : std::format("=== Terminado con {} error(es) ===", failures));
    return failures == 0 ? 0 : 1;
}

} // namespace twinscreen
