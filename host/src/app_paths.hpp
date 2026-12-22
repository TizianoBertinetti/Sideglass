#pragma once

#include "logic.hpp"

#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace twinscreen {

inline std::filesystem::path local_app_data() {
    std::filesystem::path dir;
    wchar_t* local = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&local, &len, L"LOCALAPPDATA") == 0 && local) {
        dir = local;
        free(local);
    } else {
        dir = std::filesystem::temp_directory_path();
    }
    return dir;
}

// Call once at start: brings the data of the old name (TwinScreen) along.
inline void migrate_app_data() {
    migrate_data_dir(local_app_data() / L"TwinScreen", local_app_data() / L"SideGlass");
}

// %LOCALAPPDATA%\SideGlass: settings, pairing key, logs and temporary files (the exe may live in a
// read-only folder).
inline std::filesystem::path app_data_dir() {
    const auto dir = local_app_data() / L"SideGlass";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

inline std::filesystem::path exe_path() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return std::filesystem::path(buf);
}

} // namespace twinscreen
