// Una tablet conectada: desde que pasó el emparejamiento hasta que se va.
#pragma once

#include "display_manager.hpp"
#include "host_server.hpp"
#include "net_raii.hpp"
#include "secure.hpp"

#include <iostream>
#include <mutex>
#include <stop_token>
#include <string>

namespace twinscreen {

struct StatsSink {
    std::mutex& mtx;
    LiveStats& stats;
    template <class F>
    void update(F&& f) {
        std::lock_guard lock(mtx);
        f(stats);
    }
};

// Shows the alert in the window; the log only gets it once if it repeats.
inline void raise_alert(StatsSink& sink, const std::string& alert) {
    bool repeated = false;
    sink.update([&](LiveStats& ls) {
        repeated = ls.alert == alert;
        ls.alert = alert;
        ++ls.alert_id;
    });
    if (!repeated) std::cerr << "[host] " << alert << "\n";
}

// A client that passed the handshake: only these reach serve_client().
struct PairedClient {
    UniqueSocket socket;
    sockaddr_in addr{};
    SessionKeys keys;
};

// Streams `display` to the client until it leaves, the link dies or `st` is stopped. Blocks.
void serve_client(PairedClient client, const HostConfig& cfg, const DisplayInfo& display, std::stop_token st,
                  StatsSink& sink);

} // namespace twinscreen
