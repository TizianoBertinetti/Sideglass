#pragma once

#include "process_util.hpp"
#include "tour.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace twinscreen {

struct AdbDevice {
    std::string serial;
    std::string state;  // device | unauthorized | offline | ...
    std::string model;
    bool usb = false;   // false for adb over Wi-Fi (ip:port or mDNS _adb-tls entries)
};

// Minimal adb client (Android SDK platform-tools) for USB mode: tunnel, launch and install the app.
class Adb {
public:
    // Looks next to the exe (adb\adb.exe or adb.exe), where the app downloads it, in the Android SDK and on PATH.
    static std::optional<std::filesystem::path> find();

    explicit Adb(std::filesystem::path exe);
    [[nodiscard]] const std::filesystem::path& path() const { return exe_; }

    std::vector<AdbDevice> devices();
    // If a tablet already read the QR of `code`, pairs with it (Android 11+). It then connects by itself
    // and shows up in devices().
    bool pair_wireless(const WirelessPair& code);
    // Tablet 127.0.0.1:port -> PC 127.0.0.1:port over the USB cable.
    bool reverse(const std::string& serial, uint16_t port, std::string& err);
    void remove_reverse(const std::string& serial, uint16_t port);
    // Opens the TwinScreen app already pointed at the USB tunnel.
    bool launch_app(const std::string& serial, uint16_t port, std::string& err);
    std::optional<bool> app_installed(const std::string& serial); // sin valor si adb no contestó
    // versionName of the installed app ("" = unknown).
    std::string app_version(const std::string& serial);
    // Hands the pairing link to the app through its provider (only adb's shell can write there).
    // The key travels on stdin: never in arguments, logs or shared storage.
    bool pair(const std::string& serial, const std::string& pairing_uri);
    // Installs/updates an APK (the tablet may ask the user to confirm on screen).
    bool install(const std::string& serial, const std::filesystem::path& apk, std::string& out);

private:
    ProcessResult run(const std::string& serial, const std::wstring& args, DWORD timeout_ms = 15000,
                      std::string_view input = {});
    std::filesystem::path exe_;
    bool server_started_ = false;
};

inline constexpr const char* kAndroidPackage = "com.twinscreen.app";

} // namespace twinscreen
