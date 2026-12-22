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

} // namespace

DiscoveryBeacon::DiscoveryBeacon(DiscoveryInfo info)
    : info_(std::move(info)),
      thread_([this](std::stop_token st) { run(std::move(st)); }) {}

DiscoveryBeacon::~DiscoveryBeacon() = default;

void DiscoveryBeacon::run(std::stop_token st) {
    struct BoundSender {
        UniqueSocket sock;
        InterfaceBroadcast info;
    };

    auto build_senders = [&]() {
        const auto targets = collect_interface_broadcasts(info_.discovery_port);
        std::vector<BoundSender> out;
        out.reserve(targets.size());
        for (const auto& t : targets) {
            UniqueSocket s(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
            if (!s) continue;
            const BOOL broadcast = TRUE;
            if (setsockopt(s.get(), SOL_SOCKET, SO_BROADCAST,
                           reinterpret_cast<const char*>(&broadcast), sizeof(broadcast)) != 0) {
                continue;
            }
            if (bind(s.get(), reinterpret_cast<const sockaddr*>(&t.local_addr), sizeof(t.local_addr)) != 0) {
                continue;
            }
            out.push_back(BoundSender{std::move(s), t});
        }
        return out;
    };

    std::vector<BoundSender> senders = build_senders();

    // Listener socket on UDP :55100 to answer unicast "SIDEGLASS_PING" probes
    UniqueSocket responder(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (responder) {
        const BOOL reuse = TRUE;
        setsockopt(responder.get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        sockaddr_in listen_addr{};
        listen_addr.sin_family = AF_INET;
        listen_addr.sin_port = htons(info_.discovery_port);
        listen_addr.sin_addr.s_addr = INADDR_ANY;
        if (bind(responder.get(), reinterpret_cast<const sockaddr*>(&listen_addr), sizeof(listen_addr)) != 0) {
            std::cerr << std::format("[discovery] Warning: could not bind responder on UDP :{}\n",
                                     info_.discovery_port);
            responder.reset();
        }
    }

    const std::string payload = std::format(
        "SIDEGLASS|{}|{}|{}|{}|{}|{}|{}",
        kProtocolVersion,
        info_.hostname,
        info_.stream_port,
        info_.width,
        info_.height,
        info_.fps,
        info_.key_id
    );

    std::cout << std::format(
        "[discovery] Active on UDP :{} ({} broadcast interface(s) + unicast responder) -> \"{}\"\n",
        info_.discovery_port, senders.size(), payload
    );
    for (const auto& s : senders) {
        std::cout << std::format("  -> {} => {}\n", s.info.local_ip, s.info.broadcast_ip);
    }

    auto last_broadcast = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    auto last_rescan = std::chrono::steady_clock::now();
    std::array<char, 256> recv_buf{};

    while (!st.stop_requested()) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_rescan >= std::chrono::seconds(15) ||
            (senders.empty() && now - last_rescan >= std::chrono::seconds(3))) {
            senders = build_senders();
            last_rescan = now;
        }
        if (now - last_broadcast >= std::chrono::milliseconds(1500)) {
            for (const auto& s : senders) {
                sendto(
                    s.sock.get(),
                    payload.data(),
                    static_cast<int>(payload.size()),
                    0,
                    reinterpret_cast<const sockaddr*>(&s.info.broadcast_addr),
                    sizeof(s.info.broadcast_addr)
                );
            }
            last_broadcast = now;
        }

        if (responder) {
            fd_set read_fds;
            FD_ZERO(&read_fds);
            FD_SET(responder.get(), &read_fds);

            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 150000; // 150ms

            if (select(0, &read_fds, nullptr, nullptr, &tv) > 0) {
                sockaddr_in peer{};
                int peer_len = sizeof(peer);
                const int n = recvfrom(
                    responder.get(),
                    recv_buf.data(),
                    static_cast<int>(recv_buf.size()),
                    0,
                    reinterpret_cast<sockaddr*>(&peer),
                    &peer_len
                );
                if (n > 0) {
                    const std::string_view msg(recv_buf.data(), static_cast<size_t>(n));
                    if (msg.starts_with("SIDEGLASS_PING")) {
                        sendto(
                            responder.get(),
                            payload.data(),
                            static_cast<int>(payload.size()),
                            0,
                            reinterpret_cast<const sockaddr*>(&peer),
                            peer_len
                        );
                    }
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
    }
}

} // namespace twinscreen
