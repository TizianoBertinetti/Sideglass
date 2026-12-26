#include "discovery.hpp"
#include "net_raii.hpp"
#include "secure.hpp"

#include <iphlpapi.h>

#include <array>
#include <chrono>
#include <format>
#include <iostream>
#include <string_view>
#include <vector>

namespace twinscreen {

namespace {

struct InterfaceBroadcast {
    sockaddr_in local_addr{};
    sockaddr_in broadcast_addr{};
    std::string local_ip;
    std::string broadcast_ip;
};

std::vector<InterfaceBroadcast> collect_interface_broadcasts(uint16_t port) {
    std::vector<InterfaceBroadcast> targets;

    ULONG buf_len = 16 * 1024;
    std::vector<uint8_t> buf(buf_len);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());

    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &buf_len);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buf_len);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &buf_len);
    }

    if (ret == NO_ERROR) {
        for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp) continue;
            if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

            for (auto* ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) {
                    continue;
                }
                const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
                const uint32_t ip_host = ntohl(sin->sin_addr.s_addr);
                const uint8_t prefix = ua->OnLinkPrefixLength;
                if (prefix == 0 || prefix > 32) {
                    continue;
                }
                const uint32_t mask_host = (prefix == 32) ? ~0u : (~0u << (32u - prefix));
                const uint32_t bcast_host = ip_host | ~mask_host;

                InterfaceBroadcast entry{};
                entry.local_addr.sin_family = AF_INET;
                entry.local_addr.sin_port = 0;
                entry.local_addr.sin_addr = sin->sin_addr;

                entry.broadcast_addr.sin_family = AF_INET;
                entry.broadcast_addr.sin_port = htons(port);
                entry.broadcast_addr.sin_addr.s_addr = htonl(bcast_host);

                char local_buf[INET_ADDRSTRLEN]{};
                char bcast_buf[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &entry.local_addr.sin_addr, local_buf, sizeof(local_buf));
                inet_ntop(AF_INET, &entry.broadcast_addr.sin_addr, bcast_buf, sizeof(bcast_buf));
                entry.local_ip = local_buf;
                entry.broadcast_ip = bcast_buf;

                targets.push_back(std::move(entry));
            }
        }
    }

    return targets;
}

struct BoundSender {
    UniqueSocket sock;
    InterfaceBroadcast info;
};

// One socket per network, tied to its address: otherwise Windows announces only through the main one.
std::vector<BoundSender> open_senders(uint16_t port) {
    std::vector<BoundSender> out;
    for (const auto& target : collect_interface_broadcasts(port)) {
        UniqueSocket s(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        if (!s) continue;
        const BOOL broadcast = TRUE;
        if (setsockopt(s.get(), SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&broadcast), sizeof(broadcast)) != 0 ||
            bind(s.get(), reinterpret_cast<const sockaddr*>(&target.local_addr), sizeof(target.local_addr)) != 0) {
            continue;
        }
        out.push_back(BoundSender{std::move(s), target});
    }
    return out;
}

// Answers the tablets that ask a known PC directly, on networks that drop the announcements.
UniqueSocket open_responder(uint16_t port) {
    UniqueSocket s(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (!s) return s;
    const BOOL reuse = TRUE;
    setsockopt(s.get(), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(s.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::cerr << std::format("[discovery] Warning: could not bind responder on UDP :{}\n", port);
        s.reset();
    }
    return s;
}

void send_text(SOCKET s, const std::string& text, const sockaddr_in& to) {
    sendto(s, text.data(), static_cast<int>(text.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

void answer_ping(SOCKET s, const std::string& announcement) {
    std::array<char, 256> buf{};
    sockaddr_in peer{};
    int peer_len = sizeof(peer);
    const int n = recvfrom(s, buf.data(), static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (n > 0 && std::string_view(buf.data(), static_cast<size_t>(n)).starts_with("SIDEGLASS_PING")) {
        send_text(s, announcement, peer);
    }
}

} // namespace

DiscoveryBeacon::DiscoveryBeacon(DiscoveryInfo info)
    : info_(std::move(info)),
      thread_([this](std::stop_token st) { run(std::move(st)); }) {}

DiscoveryBeacon::~DiscoveryBeacon() = default;

void DiscoveryBeacon::run(std::stop_token st) {
    using Clock = std::chrono::steady_clock;
    constexpr auto kTick = std::chrono::milliseconds(150);

    auto senders = open_senders(info_.discovery_port);
    const UniqueSocket responder = open_responder(info_.discovery_port);
    const std::string announcement =
        std::format("SIDEGLASS|{}|{}|{}|{}|{}|{}|{}", kProtocolVersion, info_.hostname, info_.stream_port, info_.width,
                    info_.height, info_.fps, info_.key_id);

    std::cout << std::format("[discovery] Active on UDP :{} ({} broadcast interface(s) + unicast responder) -> \"{}\"\n",
                             info_.discovery_port, senders.size(), announcement);
    for (const auto& s : senders) std::cout << std::format("  -> {} => {}\n", s.info.local_ip, s.info.broadcast_ip);

    auto next_broadcast = Clock::now();
    auto last_rescan = Clock::now();
    while (!st.stop_requested()) {
        const auto now = Clock::now();
        if (now - last_rescan >= (senders.empty() ? std::chrono::seconds(3) : std::chrono::seconds(15))) {
            senders = open_senders(info_.discovery_port);
            last_rescan = now;
        }
        if (now >= next_broadcast) {
            for (const auto& s : senders) send_text(s.sock.get(), announcement, s.info.broadcast_addr);
            next_broadcast = now + std::chrono::milliseconds(1500);
        }
        if (!responder) {
            std::this_thread::sleep_for(kTick);
        } else if (wait_readable(responder.get(), kTick) > 0) {
            answer_ping(responder.get(), announcement);
        }
    }
}

} // namespace twinscreen
