#include "display_manager.hpp"

#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <setupapi.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <iostream>
#include <string_view>
#include <vector>

namespace twinscreen {

namespace {

std::string wide_to_utf8(std::wstring_view wstr) {
    if (wstr.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool looks_virtual(std::string_view adapter, std::string_view monitor) {
    const auto a = to_lower_ascii(adapter);
    const auto m = to_lower_ascii(monitor);
    auto has = [](const std::string& hay, std::string_view needle) {
        return hay.find(needle) != std::string::npos;
    };
    return has(a, "virtual") || has(a, "vdd") || has(a, "idd") || has(a, "mtt") ||
           has(m, "virtual") || has(m, "vdd") || has(m, "idd") || has(m, "mtt");
}

} // namespace

namespace {

// Physical image size (mm) from the EDID that Windows keeps for a monitor device interface
// (\\?\DISPLAY#...#{e6f07b5f-...}). Returns false if it is not available.
bool read_edid_size_mm(const std::wstring& interface_path, uint16_t& w_mm, uint16_t& h_mm) {
    static const GUID kMonitorInterface = {0xE6F07B5F, 0xEE97, 0x4A90, {0xB0, 0x76, 0x33, 0xF5, 0x7B, 0xF4, 0xEA, 0xA7}};
    HDEVINFO set = SetupDiGetClassDevsW(&kMonitorInterface, nullptr, nullptr, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    SP_DEVICE_INTERFACE_DATA ifd{};
    ifd.cbSize = sizeof(ifd);
    if (SetupDiOpenDeviceInterfaceW(set, interface_path.c_str(), 0, &ifd)) {
        SP_DEVINFO_DATA dev{};
        dev.cbSize = sizeof(dev);
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &needed, &dev); // fills dev only
        if (dev.DevInst != 0) {
            HKEY key = SetupDiOpenDevRegKey(set, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (key != INVALID_HANDLE_VALUE) {
                BYTE edid[256]{};
                DWORD size = sizeof(edid);
                if (RegQueryValueExW(key, L"EDID", nullptr, nullptr, edid, &size) == ERROR_SUCCESS && size >= 128) {
                    // Detailed timing descriptor 1: image size in mm (12 bits each).
                    uint16_t w = static_cast<uint16_t>(edid[66] | ((edid[68] & 0xF0) << 4));
                    uint16_t h = static_cast<uint16_t>(edid[67] | ((edid[68] & 0x0F) << 8));
                    if (w < 100 || h < 60) { // no timing size: fall back to the basic size in cm
                        w = static_cast<uint16_t>(edid[21] * 10);
                        h = static_cast<uint16_t>(edid[22] * 10);
                    }
                    if (w >= 100 && h >= 60 && w <= 3000 && h <= 2000) {
                        w_mm = w;
                        h_mm = h;
                        ok = true;
                    }
                }
                RegCloseKey(key);
            }
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return ok;
}

} // namespace

std::vector<DisplayInfo> enumerate_displays() {
    std::vector<DisplayInfo> result;

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return result;
    }

    int output_idx = 0;
    for (UINT adapter_idx = 0;; ++adapter_idx) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(adapter_idx, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }

        DXGI_ADAPTER_DESC1 adapter_desc{};
        adapter->GetDesc1(&adapter_desc);
        const std::string adapter_name = wide_to_utf8(adapter_desc.Description);

        for (UINT out_i = 0;; ++out_i) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(out_i, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }

            DXGI_OUTPUT_DESC out_desc{};
            if (FAILED(output->GetDesc(&out_desc)) || !out_desc.AttachedToDesktop) {
                continue;
            }

            DisplayInfo info{};
            info.index = output_idx++;
            info.device_name = wide_to_utf8(out_desc.DeviceName);
            info.adapter_name = adapter_name;
            info.left = out_desc.DesktopCoordinates.left;
            info.top = out_desc.DesktopCoordinates.top;
            info.width = static_cast<uint16_t>(
                out_desc.DesktopCoordinates.right - out_desc.DesktopCoordinates.left);
            info.height = static_cast<uint16_t>(
                out_desc.DesktopCoordinates.bottom - out_desc.DesktopCoordinates.top);
            info.is_primary = (info.left == 0 && info.top == 0);

            Microsoft::WRL::ComPtr<IDXGIOutput6> out6;
            if (SUCCEEDED(output.As(&out6))) {
                DXGI_OUTPUT_DESC1 d1{};
                if (SUCCEEDED(out6->GetDesc1(&d1))) {
                    info.is_hdr = d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                                  d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
                    info.bits_per_color = d1.BitsPerColor;
                }
            }

            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(out_desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
                if (dm.dmDisplayFrequency > 0) {
                    info.refresh_hz = static_cast<uint16_t>(dm.dmDisplayFrequency);
                }
            }

            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            std::string monitor_id;
            if (EnumDisplayDevicesW(out_desc.DeviceName, 0, &dd, 0)) {
                info.monitor_name = wide_to_utf8(dd.DeviceString);
                monitor_id = wide_to_utf8(dd.DeviceID); // e.g. MONITOR\MTT1337\{...}
            }

            // Virtual Display Driver (MTT) shows up as "Generic PnP Monitor" on the real GPU, so the
            // friendly names are useless; its PnP hardware id (MTT1337) is the reliable marker.
            const auto id_lower = to_lower_ascii(monitor_id);
            info.is_virtual = looks_virtual(info.adapter_name, info.monitor_name) ||
                              id_lower.find("mtt1337") != std::string::npos ||
                              id_lower.find("vdd") != std::string::npos;
            if (!info.is_virtual) {
                DISPLAY_DEVICEW di{};
                di.cb = sizeof(di);
                if (EnumDisplayDevicesW(out_desc.DeviceName, 0, &di, EDD_GET_DEVICE_INTERFACE_NAME)) {
                    read_edid_size_mm(di.DeviceID, info.width_mm, info.height_mm);
                }
            }
            result.push_back(std::move(info));
        }
    }

    return result;
}

std::optional<DisplayInfo> pick_best_display(
    const std::vector<DisplayInfo>& displays,
    std::optional<int> requested_index
) {
    if (displays.empty()) {
        return std::nullopt;
    }

    if (requested_index.has_value()) {
        for (const auto& d : displays) {
            if (d.index == *requested_index) {
                return d;
            }
        }
        return std::nullopt;
    }

    // Auto mode: 1) Virtual display, 2) Any secondary display, 3) Primary display
    for (const auto& d : displays) {
        if (d.is_virtual) return d;
    }
    for (const auto& d : displays) {
        if (!d.is_primary) return d;
    }
    return displays.front();
}

void print_displays(const std::vector<DisplayInfo>& displays) {
    if (displays.empty()) {
        std::cout << "[displays] No active DXGI displays detected.\n";
        return;
    }

    std::cout << "[displays] Detected displays (DXGI / ddagrab order):\n";
    for (const auto& d : displays) {
        std::string tags;
        if (d.is_primary) tags += " [PRIMARY]";
        if (d.is_virtual) tags += " [VIRTUAL]";
        if (d.is_hdr) tags += std::format(" [HDR {}-bit]", d.bits_per_color);
        std::cout << std::format(
            "  [{}] {} — {}x{} @ {}Hz at ({},{}) | GPU: {} | Monitor: {}{}\n",
            d.index,
            d.device_name,
            d.width,
            d.height,
            d.refresh_hz,
            d.left,
            d.top,
            d.adapter_name,
            d.monitor_name.empty() ? "Unknown" : d.monitor_name,
            tags
        );
    }
}

bool disable_advanced_color(const DisplayInfo& display) {
    UINT32 path_count = 0, mode_count = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG qrc = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && qrc == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
            return false;
        }
        paths.resize(path_count);
        modes.resize(mode_count);
        qrc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
    }
    if (qrc != ERROR_SUCCESS) {
        return false;
    }
    for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) continue;
        if (wide_to_utf8(src.viewGdiDeviceName) != display.device_name) continue;

        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info{};
        info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        info.header.size = sizeof(info);
        info.header.adapterId = paths[i].targetInfo.adapterId;
        info.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&info.header) == ERROR_SUCCESS && !info.advancedColorEnabled) {
            return true;
        }

        DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE state{};
        state.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
        state.header.size = sizeof(state);
        state.header.adapterId = paths[i].targetInfo.adapterId;
        state.header.id = paths[i].targetInfo.id;
        state.enableAdvancedColor = 0;
        const LONG rc = DisplayConfigSetDeviceInfo(&state.header);
        std::cout << std::format("[displays] HDR on {} -> off ({})\n", display.device_name,
                                 rc == ERROR_SUCCESS ? "ok" : std::format("error {}", rc));
        return rc == ERROR_SUCCESS;
    }
    return false;
}

} // namespace twinscreen
