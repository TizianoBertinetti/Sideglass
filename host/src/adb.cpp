#include "adb.hpp"

#include "app_paths.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <sstream>

namespace twinscreen {

namespace {

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

bool recv_exact(SOCKET s, char* out, int len) {
    while (len > 0) {
        const int n = recv(s, out, len, 0);
        if (n <= 0) return false;
        out += n;
        len -= n;
    }
    return true;
}

// Asks the running adb server directly (what `adb devices -l` does), without starting a process every
// time. nullopt if there is no server or it answered something else.
std::optional<std::string> query_server_devices() {
    static const bool ready = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    if (!ready) return std::nullopt;
    struct Socket {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        ~Socket() {
            if (s != INVALID_SOCKET) closesocket(s);
        }
    } sock;
    if (sock.s == INVALID_SOCKET) return std::nullopt;
    const DWORD timeout = 3000;
    setsockopt(sock.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(5037);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(sock.s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) return std::nullopt;

    constexpr std::string_view kRequest = "000ehost:devices-l"; // 4 hex digits of length + request
    if (send(sock.s, kRequest.data(), static_cast<int>(kRequest.size()), 0) != static_cast<int>(kRequest.size())) {
        return std::nullopt;
    }
    char head[8];
    if (!recv_exact(sock.s, head, sizeof(head)) || std::string_view(head, 4) != "OKAY") return std::nullopt;
    int len = 0;
    const auto parsed = std::from_chars(head + 4, head + 8, len, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != head + 8) return std::nullopt;
    std::string text(static_cast<size_t>(len), '\0');
    if (!recv_exact(sock.s, text.data(), len)) return std::nullopt;
    return text;
}

} // namespace

std::optional<std::filesystem::path> Adb::find() {
    std::error_code ec;
    const auto dir = exe_path().parent_path();
    for (const auto& p : {dir / L"adb" / L"adb.exe", dir / L"platform-tools" / L"adb.exe",
                          app_data_dir() / L"platform-tools" / L"adb.exe"}) {
        if (std::filesystem::exists(p, ec)) return p;
    }
    wchar_t* local = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&local, &len, L"LOCALAPPDATA") == 0 && local) {
        const auto p = std::filesystem::path(local) / L"Android" / L"Sdk" / L"platform-tools" / L"adb.exe";
        free(local);
        if (std::filesystem::exists(p, ec)) return p;
    }
    for (const wchar_t* var : {L"ANDROID_HOME", L"ANDROID_SDK_ROOT"}) {
        wchar_t* v = nullptr;
        if (_wdupenv_s(&v, &len, var) == 0 && v) {
            const auto p = std::filesystem::path(v) / L"platform-tools" / L"adb.exe";
            free(v);
            if (std::filesystem::exists(p, ec)) return p;
        }
    }
    // Only absolute PATH entries: SearchPathW would also look next to the exe and in the current folder.
    wchar_t* path_var = nullptr;
    if (_wdupenv_s(&path_var, &len, L"PATH") == 0 && path_var) {
        std::wstring all = path_var;
        free(path_var);
        size_t start = 0;
        while (start <= all.size()) {
            const auto end = std::min(all.find(L';', start), all.size());
            const std::filesystem::path entry = all.substr(start, end - start);
            if (entry.is_absolute() && std::filesystem::exists(entry / L"adb.exe", ec)) return entry / L"adb.exe";
            start = end + 1;
        }
    }
    return std::nullopt;
}

Adb::Adb(std::filesystem::path exe) : exe_(std::move(exe)) {}

ProcessResult Adb::run(const std::string& serial, const std::wstring& args, DWORD timeout_ms,
                       std::string_view input) {
    if (!server_started_) {
        // The adb server daemon outlives this call (run_process waits for the client to exit, not
        // for the pipe to close, so the daemon holding it does not block us).
        run_process(exe_.wstring(), L"start-server", 10000);
        server_started_ = true;
    }
    std::wstring full = serial.empty() ? args : L"-s " + widen(serial) + L" " + args;
    return run_process(exe_.wstring(), full, timeout_ms, input);
}

std::vector<AdbDevice> Adb::devices() {
    std::vector<AdbDevice> out;
    auto text = query_server_devices();
    if (!text) { // no server yet: the exe starts it
        const auto r = run({}, L"devices -l", 8000);
        if (!r.ok()) return out;
        text = r.output;
    }
    std::istringstream in(*text);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line.starts_with("List of devices") || line.starts_with("*")) continue;
        std::istringstream ls(line);
        AdbDevice d;
        ls >> d.serial >> d.state;
        if (d.serial.empty() || d.state.empty()) continue;
        std::string tok;
        while (ls >> tok) {
            if (tok.starts_with("model:")) {
                d.model = tok.substr(6);
                for (auto& c : d.model) {
                    if (c == '_') c = ' ';
                }
            }
        }
        d.usb = d.serial.find(':') == std::string::npos && d.serial.find("_adb-tls") == std::string::npos;
        out.push_back(std::move(d));
    }
    return out;
}

bool Adb::pair_wireless(const WirelessPair& code) {
    const auto services = run({}, L"mdns services", 8000);
    const auto addr = services.ok() ? code.address(services.output) : std::nullopt;
    return addr && run({}, L"pair " + widen(*addr) + L" " + widen(code.password), 20000).ok();
}

bool Adb::reverse(const std::string& serial, uint16_t port, std::string& err) {
    const auto r = run(serial, std::format(L"reverse tcp:{} tcp:{}", port, port));
    if (!r.ok()) err = trim(r.output);
    return r.ok();
}

void Adb::remove_reverse(const std::string& serial, uint16_t port) {
    run(serial, std::format(L"reverse --remove tcp:{}", port), 5000);
}

bool Adb::launch_app(const std::string& serial, uint16_t port, std::string& err) {
    const auto r = run(serial, std::format(
        L"shell am start -n com.twinscreen.app/.MainActivity --es host 127.0.0.1 --es port {}", port));
    // `am start` returns 0 even when the activity does not exist; it prints "Error:" instead.
    if (!r.ok() || r.output.find("Error") != std::string::npos) {
        err = trim(r.output);
        return false;
    }
    return true;
}

std::optional<bool> Adb::app_installed(const std::string& serial) {
    const auto r = run(serial, L"shell pm list packages com.twinscreen.app");
    if (!r.ok()) return std::nullopt;
    return r.output.find("package:com.twinscreen.app") != std::string::npos;
}

std::string Adb::app_version(const std::string& serial) {
    const auto r = run(serial, L"shell dumpsys package com.twinscreen.app");
    const auto at = r.output.find("versionName=");
    if (!r.ok() || at == std::string::npos) return {};
    const auto start = at + 12;
    return trim(r.output.substr(start, r.output.find('\n', start) - start));
}

bool Adb::pair(const std::string& serial, const std::string& pairing_uri) {
    const auto r = run(serial, L"shell -T content write --uri content://com.twinscreen.app.pairing/key", 15000,
                       pairing_uri);
    // `content` can exit with 0 after printing an exception.
    return r.ok() && r.output.find("Error") == std::string::npos && r.output.find("Exception") == std::string::npos;
}

bool Adb::install(const std::string& serial, const std::filesystem::path& apk, std::string& out) {
    // Generous timeout: HyperOS/MIUI shows a confirmation dialog on the tablet first.
    const auto r = run(serial, L"install -r \"" + apk.wstring() + L"\"", 180000);
    out = trim(r.output);
    return r.ok() && r.output.find("Success") != std::string::npos;
}

} // namespace twinscreen
