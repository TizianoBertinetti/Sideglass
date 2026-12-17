#pragma once

#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace twinscreen {

// %LOCALAPPDATA%\TwinScreen: settings, logs and temporary files (the exe may live in a read-only folder).
inline std::filesystem::path app_data_dir() {
    std::filesystem::path dir;
    wchar_t* local = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&local, &len, L"LOCALAPPDATA") == 0 && local) {
        dir = std::filesystem::path(local) / L"TwinScreen";
        free(local);
    } else {
        dir = std::filesystem::temp_directory_path() / L"TwinScreen";
    }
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
