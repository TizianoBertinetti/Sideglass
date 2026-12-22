#pragma once

#include "protocol.hpp"

#include <cstdint>
#include <stop_token>
#include <string>
#include <thread>

namespace twinscreen {

struct DiscoveryInfo {
    std::string hostname;
    uint16_t stream_port = kDefaultStreamPort;
    uint16_t discovery_port = kDefaultDiscoveryPort;
    uint16_t width = 1664;
    uint16_t height = 1040;
    uint16_t fps = 60;
    std::string key_id; // public id of the pairing key, so the app marks the PCs it knows
};

class DiscoveryBeacon {
public:
    explicit DiscoveryBeacon(DiscoveryInfo info);
    ~DiscoveryBeacon();

    DiscoveryBeacon(const DiscoveryBeacon&) = delete;
    DiscoveryBeacon& operator=(const DiscoveryBeacon&) = delete;

private:
    void run(std::stop_token st);

    DiscoveryInfo info_;
    std::jthread thread_;
};

} // namespace twinscreen
