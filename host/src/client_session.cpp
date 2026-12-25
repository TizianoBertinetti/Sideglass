#include "client_session.hpp"

#include "app_paths.hpp"
#include "frame_scheduler.hpp"
#include "logic.hpp"
#include "pipeline.hpp"
#include "send_queue.hpp"
#include "session_guards.hpp"
#include "touch_input.hpp"
#include "udp_stream.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <format>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace twinscreen {

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr size_t kMaxHelloPacket = 1024;
constexpr size_t kMaxControlPacket = 64 * 1024;
constexpr int kSocketBuffer = 256 * 1024;
constexpr uint32_t kWifiStartBitrate = 6'000'000;
constexpr int kMaxPendingVideo = 2;
constexpr int kMaxUdpErrors = 30; // in a row, with the network down
constexpr milliseconds kHelloTimeout{5000};
constexpr milliseconds kPingEvery{2000}; // the app times out its reads
constexpr milliseconds kSilentClient{10000};
constexpr milliseconds kNoFramePause{2};

double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

template <class T>
void set_option(SOCKET s, int level, int name, T value) {
    setsockopt(s, level, name, reinterpret_cast<const char*>(&value), sizeof(value));
}

// Waits for data in short slices, so stop() is not blocked: 1 = readable, 0 = timed out, -1 = error.
int wait_readable(SOCKET s, milliseconds slice) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_usec = static_cast<long>(std::chrono::microseconds(slice).count());
    const int sel = select(0, &rfds, nullptr, nullptr, &tv);
    return sel > 0 ? 1 : sel;
}

bool network_down(int wsa_error) {
    return wsa_error == WSAENETUNREACH || wsa_error == WSAENETDOWN || wsa_error == WSAEHOSTUNREACH;
}

// Three threads share it: this one captures and encodes, one sends, one reads what the tablet says.
class ClientSession {
public:
    ClientSession(PairedClient client, const HostConfig& cfg, const DisplayInfo& display, std::stop_token st,
                  StatsSink& sink)
        : client_(std::move(client)), cfg_(cfg), display_(display), stop_(std::move(st)), sink_(sink) {}
    ~ClientSession() { join_threads(); }
    ClientSession(const ClientSession&) = delete;
    ClientSession& operator=(const ClientSession&) = delete;

    void run();

private:
    void tune_tcp() const;
    bool read_hello();
    void choose_transport();
    bool start_pipeline();
    void publish_start(uint32_t start_bitrate, const std::string& encoder_name);
    bool send_config();

    void stream();
    [[nodiscard]] bool alive() const { return !stop_.stop_requested() && !queue_.failed(); }
    void end_session();
    void join_threads();

    void control_loop();
    void on_control(const PacketView& packet, TouchInjector& touch);

    void sender_loop();
    bool send_video_udp(const OutgoingPacket& pkt);
    int send_datagram(size_t len);

    void open_stats_log();
    void encode_loop();
    void ping_if_quiet(Clock::time_point now);
    bool adapt_bitrate(Clock::time_point now);
    void wait_for_sender();
    bool encode_frame(Clock::time_point captured_at, bool force_idr);
    void report_stats();

    PairedClient client_;
    const HostConfig& cfg_;
    const DisplayInfo& display_;
    std::stop_token stop_;
    StatsSink& sink_;

    // Set up before the threads start; read-only afterwards.
    SecureChannel channel_;
    ClientHello hello_{};
    bool udp_ = false;
    UniqueSocket udp_sock_;
    sockaddr_in udp_dest_{};
    QosFlowGuard qos_;
    UdpSealer udp_sealer_;
    Pipeline pipeline_;

    // Shared between the threads.
    std::optional<RateController> rate_;
    SendQueue queue_;
    SendStats sent_;
    BufferPool buffers_;
    std::atomic<bool> keyframe_requested_{true};
    std::atomic<uint32_t> control_packets_{0};
    std::atomic<bool> frames_lost_{false};      // Wi-Fi: lost frames since the last check
    std::atomic<bool> client_rendering_{false}; // Wi-Fi: the client reported decoded frames
    std::atomic<Clock::duration> last_control_{Clock::duration::zero()}; // since started_
    Clock::time_point started_ = Clock::now();
    std::mutex drained_mtx_; // wakes the encode loop when the sender drains the queue
    std::condition_variable drained_cv_;

    // Sender thread.
    UdpPacer pacer_;
    uint32_t next_frame_id_ = 1;
    int udp_errors_ = 0;
    std::vector<uint8_t> datagram_;
    std::vector<uint8_t> wire_;

    // Encode loop.
    FrameScheduler sched_{cfg_.fps};
    uint32_t applied_bitrate_ = 0;
    Clock::time_point last_idr_{};
    Clock::time_point last_tcp_send_{};
    Clock::time_point window_start_{};
    StageStats stages_;
    std::ofstream stats_log_;

    std::thread control_thread_;
    std::thread sender_thread_;
};

void ClientSession::run() {
    tune_tcp();
    DisplayAwakeGuard display_awake;
    if (!channel_.init(client_.keys.tcp_h2c, client_.keys.tcp_c2h)) {
        std::cerr << "[host] No se pudo iniciar el cifrado (BCrypt)\n";
        return;
    }
    if (!read_hello()) return;
    choose_transport();
    if (!start_pipeline()) return;
    if (!send_config()) {
        std::cerr << "[host] Failed to send config packet\n";
        return;
    }
    stream();
}

// ------------------------------------------------------------------------------------- set-up

void ClientSession::tune_tcp() const {
    const SOCKET s = client_.socket.get();
    set_option<DWORD>(s, IPPROTO_TCP, TCP_NODELAY, 1);
    // Small kernel buffer: congestion must surface in *our* queue (where we can react by encoding
    // less often) instead of silently piling up seconds of video inside the socket.
    set_option<int>(s, SOL_SOCKET, SO_SNDBUF, kSocketBuffer);
    set_option<DWORD>(s, SOL_SOCKET, SO_SNDTIMEO, 3000);
    set_option<DWORD>(s, SOL_SOCKET, SO_RCVTIMEO, 5000);
    set_option<BOOL>(s, SOL_SOCKET, SO_KEEPALIVE, TRUE);
}

// The first encrypted record: UDP port for Wi-Fi and what the tablet's decoder can take.
bool ClientSession::read_hello() {
    constexpr milliseconds kSlice{200};
    int readable = 0;
    for (auto waited = milliseconds::zero(); readable == 0 && waited < kHelloTimeout; waited += kSlice) {
        if (stop_.stop_requested()) return false;
        readable = wait_readable(client_.socket.get(), kSlice);
    }
    if (readable <= 0 || stop_.stop_requested()) return false;

    std::vector<uint8_t> packet;
    PacketView view;
    if (!channel_.recv(client_.socket.get(), packet, kMaxHelloPacket) || !parse_packet(packet, view) ||
        view.type != PacketType::ClientHello) {
        return false;
    }
    hello_ = decode_client_hello(view.payload);
    std::cout << std::format("[host] ClientHello: udp_port={} decoder max {}x{} ({} MB/frame) screen {}x{} mm\n",
                             hello_.udp_port, hello_.max_width, hello_.max_height, hello_.max_blocks_per_frame,
                             hello_.screen_w_mm, hello_.screen_h_mm);
    return true;
}

// UDP for Wi-Fi clients that asked for it, TCP for USB (adb reverse).
void ClientSession::choose_transport() {
    const bool loopback = client_.addr.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    if (hello_.udp_port > 0 && !loopback) {
        UniqueSocket s(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        if (s) {
            set_option<int>(s.get(), SOL_SOCKET, SO_SNDBUF, kSocketBuffer);
            set_option<int>(s.get(), IPPROTO_IP, IP_TOS, 0x88); // DSCP AF41 fallback
            udp_dest_ = client_.addr;
            udp_dest_.sin_port = htons(hello_.udp_port);
            qos_.attach(s.get(), udp_dest_);
            udp_sock_ = std::move(s);
            udp_ = udp_sealer_.init(client_.keys.udp_h2c);
        }
    }
    std::cout << std::format("[host] Video transport: {}\n", udp_ ? "UDP (Wi-Fi)" : "TCP (USB/LAN)");
}

// Wi-Fi starts at a conservative bitrate that the rate controller raises while the link keeps up.
bool ClientSession::start_pipeline() {
    const uint32_t start_bitrate = udp_ ? std::min(cfg_.bitrate_bps, kWifiStartBitrate) : cfg_.bitrate_bps;
    const auto codec = (hello_.flags & kClientFlagHevc) != 0 ? VideoCodec::Hevc : VideoCodec::H264;
    std::string err;
    if (!pipeline_.init(cfg_, hello_, udp_, start_bitrate, codec, err)) {
        if (err.find(kRotatedMonitor) != std::string::npos) raise_alert(sink_, kRotatedMonitor);
        else std::cerr << "[host] " << err << "\n";
        return false;
    }
    rate_.emplace(start_bitrate, cfg_.bitrate_bps);
    applied_bitrate_ = start_bitrate;
    publish_start(start_bitrate, pipeline_.encoder->name());
    return true;
}

void ClientSession::publish_start(uint32_t start_bitrate, const std::string& encoder_name) {
    char ip[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &client_.addr.sin_addr, ip, sizeof(ip));
    sink_.update([&](LiveStats& ls) {
        ls.state = LiveStats::State::Streaming;
        ls.client_ip = ip;
        ls.udp = udp_;
        ls.width = pipeline_.width;
        ls.height = pipeline_.height;
        ls.screen_w_mm = hello_.screen_w_mm;
        ls.screen_h_mm = hello_.screen_h_mm;
        ls.decoder_max_w = hello_.max_width;
        ls.decoder_max_h = hello_.max_height;
        ls.decoder_max_blocks = hello_.max_blocks_per_frame;
        ls.encoder = encoder_name;
        ls.display = std::format("{} {}x{}", display_.device_name, display_.width, display_.height);
        ls.target_bps = start_bitrate;
        ++ls.sessions;
    });
}

bool ClientSession::send_config() {
    const auto payload = encode_config({
        .width = pipeline_.width,
        .height = pipeline_.height,
        .fps = cfg_.fps,
        .flags = config_flags(udp_, pipeline_.encoder->codec() == VideoCodec::Hevc),
    });
    const auto header = encode_header(PacketType::Config, static_cast<uint32_t>(payload.size()));
    return channel_.send(client_.socket.get(), header, payload);
}

// ----------------------------------------------------------------------------------- lifetime

void ClientSession::stream() {
    started_ = Clock::now();
    {
        std::stop_callback on_stop(stop_, [this] { end_session(); });
        control_thread_ = std::thread([this] { control_loop(); });
        sender_thread_ = std::thread([this] { sender_loop(); });
        encode_loop();
    }
    join_threads();

    sink_.update([](LiveStats& ls) {
        ls.state = LiveStats::State::Waiting;
        ls.fps = ls.mbps = ls.enc_ms = ls.latency_ms = 0;
        ls.net_queue_ms = 0;
        ++ls.sample_id;
    });
    const auto total = sent_.total();
    std::cout << std::format("[host] Client disconnected (sent {} frames, {:.2f} MB)\n", total.frames,
                             static_cast<double>(total.bytes) / (1024.0 * 1024.0));
}

// From any thread: every loop leaves at its next turn.
void ClientSession::end_session() {
    queue_.fail();
    drained_cv_.notify_all();
    if (client_.socket) shutdown(client_.socket.get(), SD_BOTH);
}

void ClientSession::join_threads() {
    end_session();
    if (sender_thread_.joinable()) sender_thread_.join();
    if (control_thread_.joinable()) control_thread_.join();
}

// ------------------------------------------------------------------------- tablet -> PC thread

void ClientSession::control_loop() {
    std::vector<uint8_t> record;
    TouchInjector touch(display_);
    while (alive()) {
        const int readable = wait_readable(client_.socket.get(), milliseconds(250));
        if (readable == 0) continue;
        PacketView packet;
        // A forged, repeated or altered record ends the session.
        if (readable < 0 || !channel_.recv(client_.socket.get(), record, kMaxControlPacket) ||
            !parse_packet(record, packet)) {
            break;
        }
        on_control(packet, touch);
    }
    queue_.fail();
    drained_cv_.notify_all();
}

void ClientSession::on_control(const PacketView& packet, TouchInjector& touch) {
    control_packets_.fetch_add(1, std::memory_order_relaxed);
    last_control_.store(Clock::now() - started_, std::memory_order_relaxed);
    switch (packet.type) {
        case PacketType::RequestKeyFrame:
            keyframe_requested_.store(true, std::memory_order_release);
            break;
        case PacketType::Touch:
            if (packet.payload.size() >= 8) touch.handle(decode_touch(packet.payload));
            break;
        case PacketType::Feedback:
            if (udp_ && packet.payload.size() >= 10) {
                const auto fb = decode_feedback(packet.payload);
                if (fb.rendered_frames > 0) client_rendering_.store(true, std::memory_order_release);
                if (fb.lost_frames > 0) frames_lost_.store(true, std::memory_order_relaxed);
                rate_->on_feedback(fb, Clock::now());
            }
            break;
        default:
            break;
    }
}

// ------------------------------------------------------------------------------- sender thread

void ClientSession::sender_loop() {
    MmcssGuard mmcss(L"Pro Audio");
    datagram_.resize(kUdpHeaderSize + kUdpMaxPayload);
    wire_.resize(datagram_.size() + kUdpOverhead);

    OutgoingPacket pkt;
    while (queue_.pop(pkt)) {
        const bool ok = udp_ && pkt.is_video ? send_video_udp(pkt)
                                             : channel_.send(client_.socket.get(), pkt.header, pkt.payload);
        if (pkt.is_video) {
            if (queue_.video_done() >= kMaxPendingVideo) {
                std::lock_guard lock(drained_mtx_);
                drained_cv_.notify_one();
            }
            if (ok) sent_.on_sent(pkt.payload.size(), ms(Clock::now() - pkt.captured_at));
            buffers_.release(std::move(pkt.payload));
        }
        if (!ok) {
            queue_.fail();
            drained_cv_.notify_all();
        }
    }
}

bool ClientSession::send_video_udp(const OutgoingPacket& pkt) {
    // Send at 2.2x the current video bitrate (clamped down to 2.5 Mbps so ABR cuts work):
    // pace every 2 datagrams to halve high-priority spin-wait overhead.
    pacer_.set_rate_bps(std::clamp(rate_->bitrate() * 2.2, 2.5e6, 60e6));
    size_t unpaced_bytes = 0;
    const auto pace = [&](size_t len, bool flush) {
        unpaced_bytes += len + kUdpOverhead + 28;
        if (flush) pacer_.wait_and_account(std::exchange(unpaced_bytes, 0));
    };
    const auto host_us = [&] {
        return static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started_).count());
    };
    const auto send = [&](size_t len) {
        if (send_datagram(len) != SOCKET_ERROR) {
            udp_errors_ = 0;
            return true;
        }
        return !(network_down(WSAGetLastError()) && ++udp_errors_ > kMaxUdpErrors);
    };
    return split_frame(pkt.payload, pkt.flags, next_frame_id_++, datagram_, pace, host_us, send);
}

int ClientSession::send_datagram(size_t len) {
    const size_t sealed = udp_sealer_.seal(std::span<const uint8_t>(datagram_.data(), len), wire_.data());
    if (sealed == 0) return SOCKET_ERROR;
    return sendto(udp_sock_.get(), reinterpret_cast<const char*>(wire_.data()), static_cast<int>(sealed), 0,
                  reinterpret_cast<const sockaddr*>(&udp_dest_), sizeof(udp_dest_));
}

// ------------------------------------------------------------------- capture and encode thread

// Capture -> encode on one thread, in order (like run_bench). Desktop Duplication and AMF share the
// D3D11 device: a capture thread blocked in AcquireNextFrame stalls AMF (measured: encode 4 ms in
// order vs ~60 ms with a separate capture thread).
void ClientSession::encode_loop() {
    MmcssGuard mmcss(L"Capture");
    rate_->arm(Clock::now() + std::chrono::seconds(2)); // grace period before the first report
    last_tcp_send_ = window_start_ = Clock::now();
    last_idr_ = Clock::now() - std::chrono::seconds(10);
    open_stats_log();

    while (alive()) {
        const auto asked_at = Clock::now();
        bool is_new = false;
        if (!pipeline_.capture.acquire_frame(sched_.acquire_timeout_ms(asked_at), is_new)) {
            if (pipeline_.capture.needs_reinit()) break;
            ping_if_quiet(Clock::now()); // no frame captured yet: still keep the TCP link alive
            std::this_thread::sleep_for(kNoFramePause);
            continue;
        }
        const auto now = Clock::now();
        if (is_new) sched_.mark_dirty(now);
        if (frames_lost_.exchange(false, std::memory_order_relaxed)) {
            sched_.refine(now);
            // El informe cubre los últimos 250 ms: si ya salió un cuadro completo, habla de una pérdida anterior.
            if (now - last_idr_ > milliseconds(600)) keyframe_requested_.store(true, std::memory_order_release);
        }
        if (udp_ && !adapt_bitrate(now)) break;

        const bool force_idr = key_frame_due(keyframe_requested_.load(std::memory_order_acquire), udp_,
                                             client_rendering_.load(std::memory_order_acquire), now - last_idr_);
        if (sched_.should_encode(now, force_idr)) {
            if (queue_.pending_video() >= kMaxPendingVideo && !force_idr) wait_for_sender();
            else if (!encode_frame(now, force_idr)) std::this_thread::sleep_for(kNoFramePause);
        }
        ping_if_quiet(now);
        if (Clock::now() - window_start_ >= std::chrono::seconds(1)) report_stats();
    }
}

void ClientSession::ping_if_quiet(Clock::time_point now) {
    if (now - last_tcp_send_ < kPingEvery) return;
    queue_.push(OutgoingPacket{.header = encode_header(PacketType::Ping, 0, 0)});
    last_tcp_send_ = now;
}

// Applies what RateController decided. False when the tablet went silent: UDP does not notice it.
bool ClientSession::adapt_bitrate(Clock::time_point now) {
    rate_->on_tick(now);
    const uint32_t target = rate_->bitrate();
    // NVENC lo rechaza con un cuadro pendiente: se reintenta en la próxima vuelta.
    if (target != applied_bitrate_ && pipeline_.encoder->set_bitrate(target)) applied_bitrate_ = target;

    const auto elapsed = now - started_;
    if (elapsed > kSilentClient && elapsed - last_control_.load(std::memory_order_relaxed) > kSilentClient) {
        std::cout << "[host] UDP client silent for >10s; closing session.\n";
        return false;
    }
    return true;
}

// The link is behind: skip this frame and give the sender a moment to catch up.
void ClientSession::wait_for_sender() {
    ++stages_.skipped_backpressure;
    std::unique_lock lock(drained_mtx_);
    drained_cv_.wait_for(lock, milliseconds(4), [&] { return !alive() || queue_.pending_video() < kMaxPendingVideo; });
}

// False when nothing came out of the encoder.
bool ClientSession::encode_frame(Clock::time_point captured_at, bool force_idr) {
    ID3D11Texture2D* input = pipeline_.encoder_input(pipeline_.capture.frame_texture());
    if (!input) return false;
    const auto encode_start = Clock::now();
    const int64_t pts_100ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(captured_at - started_).count() / 100;
    // Consume the request before encoding: a request that arrives during encode() stays set
    // instead of being wiped by the store(false) afterwards.
    if (force_idr) keyframe_requested_.store(false, std::memory_order_release);
    bool is_idr = false;
    auto access_unit = buffers_.acquire();
    const bool got = pipeline_.encoder->encode(input, pts_100ns, force_idr, access_unit, is_idr) && !access_unit.empty();
    const auto encoded_at = Clock::now();
    if (force_idr && !(got && is_idr)) keyframe_requested_.store(true, std::memory_order_release); // retry
    if (!got) {
        buffers_.release(std::move(access_unit));
        return false;
    }
    if (force_idr) last_idr_ = encoded_at;
    stages_.on_encoded(ms(encode_start - captured_at), ms(encoded_at - encode_start), is_idr);
    sched_.on_encoded(captured_at);

    const uint8_t flags = is_idr ? kFrameFlagKeyFrame : 0;
    const auto header = encode_header(PacketType::VideoFrame, static_cast<uint32_t>(access_unit.size()), flags);
    queue_.push(OutgoingPacket{
        .header = header,
        .payload = std::move(access_unit),
        .flags = flags,
        .is_video = true,
        .captured_at = captured_at,
    });
    if (!udp_) last_tcp_send_ = encoded_at;
    return true;
}

// ------------------------------------------------------------------------------------- numbers

void ClientSession::open_stats_log() {
    const auto path = app_data_dir() / "stats.log";
    keep_previous_log(path);
    stats_log_.open(path, std::ios::trunc);
    stats_log_ << std::format("encoder={} {}x{} @ {}fps {:.1f}Mbps transport={}\n", pipeline_.encoder->name(),
                              pipeline_.width, pipeline_.height, cfg_.fps, cfg_.bitrate_bps / 1e6, udp_ ? "UDP" : "TCP");
    stats_log_.flush();
}

// One line per second in stats.log and the same numbers for the window.
void ClientSession::report_stats() {
    const auto now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - window_start_).count();
    const auto sent = sent_.take();
    auto line = std::format(
        "[stats] {:.1f} fps | {:.2f} Mbps | conv={:.1f}ms enc={:.1f}ms (max {:.1f}) | "
        "capture->sent={:.1f}ms (max {:.1f}) | idr={} skip={} | {}",
        sent.fps(seconds), sent.mbps(seconds), stages_.conv_ms(), stages_.enc_ms(), stages_.max_enc,
        sent.latency_ms(), sent.max_latency_ms, stages_.idr, stages_.skipped_backpressure, udp_ ? "UDP" : "TCP");
    if (udp_) {
        line += std::format(" | target={:.1f}Mbps net_queue={}ms ctl_rx={}", rate_->bitrate() / 1e6,
                            rate_->queue_delay(), control_packets_.exchange(0));
    }
    std::cout << line << "\n";
    stats_log_ << line << "\n";
    stats_log_.flush();
    sink_.update([&](LiveStats& ls) {
        ls.fps = sent.fps(seconds);
        ls.mbps = sent.mbps(seconds);
        ls.enc_ms = stages_.enc_ms();
        ls.latency_ms = sent.latency_ms();
        ls.target_bps = udp_ ? rate_->bitrate() : cfg_.bitrate_bps;
        ls.net_queue_ms = udp_ ? rate_->queue_delay() : 0;
        ls.skipped = stages_.skipped_backpressure;
        ++ls.sample_id;
    });
    window_start_ = now;
    stages_.reset();
}

} // namespace

void serve_client(PairedClient client, const HostConfig& cfg, const DisplayInfo& display, std::stop_token st,
                  StatsSink& sink) {
    ClientSession(std::move(client), cfg, display, std::move(st), sink).run();
}

} // namespace twinscreen
