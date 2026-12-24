#pragma once

#include "display_manager.hpp"
#include "protocol.hpp"
#include "secure.hpp"
#include "video_encoder.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace twinscreen {

struct HostConfig {
    uint16_t port = kDefaultStreamPort;
    uint16_t discovery_port = kDefaultDiscoveryPort;
    std::optional<int> requested_display; // nullopt = auto (prefers the virtual display)
    std::string requested_display_id;     // same, by monitor (what the GUI saves); wins over the index
    // The virtual display is only ours to switch if it is the one being streamed.
    [[nodiscard]] bool manages_display() const {
        return auto_display && !requested_display &&
               (requested_display_id.empty() || requested_display_id.find("MTT1337") != std::string::npos);
    }
    [[nodiscard]] bool display_chosen() const { return requested_display.has_value() || !requested_display_id.empty(); }
    int selected_display_index = 0;
    uint16_t width = 0;  // 0 = native resolution of the captured display (fitted to the decoder)
    uint16_t height = 0;
    uint16_t fps = 60;
    uint32_t bitrate_bps = 20'000'000;
    EncoderBackend encoder = EncoderBackend::Auto;
    bool keep_hdr = false; // do not switch the virtual display to SDR
    bool auto_display = false; // virtual display on only while a tablet is connected
    Key key{};             // pairing key; the server does not start without it
};

// Live state of the server, refreshed once per second while streaming. Read by the GUI.
struct LiveStats {
    enum class State { Stopped, Waiting, Streaming };
    State state = State::Stopped;
    std::string client_ip;
    bool udp = false;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t screen_w_mm = 0; // tablet screen size reported in the hello (0 = unknown)
    uint16_t screen_h_mm = 0;
    uint16_t decoder_max_w = 0; // decoder limits reported in the hello (0 = unknown)
    uint16_t decoder_max_h = 0;
    uint32_t decoder_max_blocks = 0;
    std::string alert;      // last rejected connection, in words for the user
    uint64_t alert_id = 0;  // increments with each rejection
    std::string encoder;
    std::string display;
    double fps = 0;
    double mbps = 0;
    double enc_ms = 0;
    double latency_ms = 0; // capture -> handed to the socket
    uint32_t target_bps = 0;
    uint16_t net_queue_ms = 0;
    uint64_t skipped = 0;
    uint64_t sessions = 0;     // completed + current client sessions since start()
    uint64_t sample_id = 0;    // increments every time the per-second numbers are refreshed
};

// Process-wide tuning (no power throttling, 1 ms timer, high priority class). Call once at start.
void apply_process_tuning();

uint32_t parse_bitrate(std::string_view text);

// Why a connection was refused, for the window and the log ("" = not worth reporting).
std::string handshake_alert(HandshakeResult result, std::string_view ip, uint16_t client_version);

// Capture+encode without a client, printing timings (diagnostics).
int run_bench(const HostConfig& cfg, int seconds, bool raw, bool intra, bool hevc, const std::string& dump_path);

// Streaming server: listens on TCP, advertises itself for Wi-Fi discovery and serves one tablet at
// a time on a background thread. The configuration can be changed while running; it is picked up
// by the next client session.
class HostServer {
public:
    HostServer();
    ~HostServer();
    HostServer(const HostServer&) = delete;
    HostServer& operator=(const HostServer&) = delete;

    bool start(const HostConfig& cfg, std::string& err);
    void stop();
    [[nodiscard]] bool running() const;

    void update_config(const HostConfig& cfg);
    [[nodiscard]] LiveStats stats() const;

    // Blocks until the server thread ends (stop() from another thread or a fatal error).
    void wait();

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace twinscreen
