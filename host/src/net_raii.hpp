#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdint>
#include <span>
#include <stdexcept>
#include <chrono>
#include <string>
#include <utility>

namespace twinscreen {

class WinsockGuard {
public:
    WinsockGuard() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }
    }
    ~WinsockGuard() {
        WSACleanup();
    }

    WinsockGuard(const WinsockGuard&) = delete;
    WinsockGuard& operator=(const WinsockGuard&) = delete;
};

class UniqueSocket {
public:
    UniqueSocket() noexcept = default;
    explicit UniqueSocket(SOCKET s) noexcept : sock_(s) {}
    ~UniqueSocket() { reset(); }

    UniqueSocket(UniqueSocket&& other) noexcept
        : sock_(std::exchange(other.sock_, INVALID_SOCKET)) {}

    UniqueSocket& operator=(UniqueSocket&& other) noexcept {
        if (this != &other) {
            reset();
            sock_ = std::exchange(other.sock_, INVALID_SOCKET);
        }
        return *this;
    }

    UniqueSocket(const UniqueSocket&) = delete;
    UniqueSocket& operator=(const UniqueSocket&) = delete;

    [[nodiscard]] SOCKET get() const noexcept { return sock_; }
    [[nodiscard]] bool valid() const noexcept { return sock_ != INVALID_SOCKET; }
    explicit operator bool() const noexcept { return valid(); }

    void reset(SOCKET s = INVALID_SOCKET) noexcept {
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
        }
        sock_ = s;
    }

private:
    SOCKET sock_ = INVALID_SOCKET;
};

inline bool send_all(SOCKET sock, std::span<const uint8_t> data) noexcept {
    size_t total = 0;
    while (total < data.size()) {
        const auto chunk = static_cast<int>(
            data.size() - total > 65536 ? 65536 : data.size() - total);
        const int sent = send(
            sock,
            reinterpret_cast<const char*>(data.data() + total),
            chunk,
            0);
        if (sent <= 0) {
            return false;
        }
        total += static_cast<size_t>(sent);
    }
    return true;
}

inline bool recv_all(SOCKET sock, std::span<uint8_t> data) noexcept {
    size_t total = 0;
    while (total < data.size()) {
        const auto chunk = static_cast<int>(
            data.size() - total > 65536 ? 65536 : data.size() - total);
        const int recvd = recv(
            sock,
            reinterpret_cast<char*>(data.data() + total),
            chunk,
            0);
        if (recvd <= 0) {
            return false;
        }
        total += static_cast<size_t>(recvd);
    }
    return true;
}

// Waits for data in short slices, so stop() is not blocked: 1 = readable, 0 = timed out, -1 = error.
inline int wait_readable(SOCKET s, std::chrono::milliseconds slice) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_usec = static_cast<long>(std::chrono::microseconds(slice).count());
    const int sel = select(0, &rfds, nullptr, nullptr, &tv);
    return sel > 0 ? 1 : sel;
}

inline std::string get_local_hostname() {
    char name[256]{};
    if (gethostname(name, sizeof(name) - 1) == 0) {
        return std::string(name);
    }
    return "SideGlass-PC";
}

} // namespace twinscreen
