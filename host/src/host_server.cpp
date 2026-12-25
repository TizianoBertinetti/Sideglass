#include "host_server.hpp"

#include "client_session.hpp"
#include "discovery.hpp"
#include "logic.hpp"
#include "net_raii.hpp"
#include "pipeline.hpp"
#include "session_guards.hpp"
#include "system_setup.hpp"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace twinscreen {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kHandshakeTimeout = std::chrono::seconds(4);
constexpr int kMaxHandshakes = 8;
constexpr int kMaxHandshakesPerIp = 4;
// Margen para que la tablet se conecte al abrir, o vuelva tras un corte, sin apagar y prender el monitor.
constexpr auto kDisplayOffAfter = std::chrono::seconds(10);
constexpr char kNoDisplayAlert[] =
    "No hay monitor virtual, así que no se transmite ninguna pantalla: configurá Windows y extendé el "
    "escritorio, o elegí en «Pantalla a capturar» cuál querés transmitir.";

// Windows 11 silently ignores timeBeginPeriod() for processes without a visible window and may put
// them on EcoQoS. Then every Sleep(1)/wait inside the GPU driver, AMF runtime or MF lasts a full
// 15.6 ms tick, capping the encoder at ~60 fps no matter the resolution. Opt out of both.
void disable_power_throttling() {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0; // 0 = throttling OFF for the masked features
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
}

UniqueSocket listen_on(uint16_t port, std::string& err) {
    UniqueSocket server(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!server) {
        err = "No se pudo crear el socket TCP.";
        return {};
    }
    const BOOL exclusive = TRUE;
    setsockopt(server.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
               reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(port);
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(server.get(), reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        err = std::format("El puerto TCP {} está ocupado (¿otro SideGlass o TwinScreen abierto?).", port);
        return {};
    }
    if (listen(server.get(), 4) != 0) {
        err = "listen() fallo.";
        return {};
    }
    return server;
}

} // namespace

uint32_t parse_bitrate(std::string_view text) {
    double scale = 1.0;
    std::string number(text);
    if (!number.empty()) {
        const char suffix = number.back();
        if (suffix == 'M' || suffix == 'm') scale = 1'000'000.0;
        else if (suffix == 'K' || suffix == 'k') scale = 1'000.0;
        if (scale > 1.0) number.pop_back();
    }
    double value = 0;
    const char* end = number.data() + number.size();
    const auto [read, error] = std::from_chars(number.data(), end, value);
    const double bps = value * scale;
    if (error != std::errc{} || read != end || !(bps >= 500'000.0 && bps <= 500'000'000.0)) {
        throw std::runtime_error(std::format("Bitrate inválido: {} (por ejemplo 20M, 800K o 20000000)", text));
    }
    return static_cast<uint32_t>(bps);
}

std::string handshake_alert(HandshakeResult result, std::string_view ip, uint16_t client_version) {
    switch (result) {
        case HandshakeResult::OldApp:
            return "La app de la tablet es de una versión anterior: actualizala desde la sección Tablet "
                   "o instalá el APK de esta versión.";
        case HandshakeResult::VersionMismatch:
            return std::format("La app de la tablet usa el protocolo {} y este programa el {}: instalá la "
                               "misma versión de SideGlass en los dos.", client_version, kProtocolVersion);
        case HandshakeResult::Rejected:
            return std::format("Rechacé una conexión de {}: esa tablet no está emparejada con esta PC.", ip);
        default:
            return {};
    }
}

void apply_process_tuning() {
    disable_power_throttling();
    timeBeginPeriod(1); // released at process exit
}

struct HostServer::Impl {
    mutable std::mutex mtx;   // guards cfg + stats
    HostConfig cfg;
    LiveStats stats;
    StatsSink sink{mtx, stats};
    std::jthread thread;

    [[nodiscard]] HostConfig config() const {
        std::lock_guard lock(mtx);
        return cfg;
    }
    void run(std::stop_token st, UniqueSocket server, uint16_t adv_w, uint16_t adv_h);
};

namespace {

// Hands the last paired tablet from the handshake threads to the session thread.
class PairedSlot {
public:
    void put(PairedClient client) {
        {
            std::lock_guard lock(mtx_);
            client_ = std::move(client);
        }
        cv_.notify_all();
    }
    std::optional<PairedClient> wait_for(std::stop_token st, Clock::duration timeout) {
        std::unique_lock lock(mtx_);
        cv_.wait_for(lock, st, timeout, [&] { return client_.has_value(); });
        return std::exchange(client_, std::nullopt);
    }

private:
    std::mutex mtx_;
    std::condition_variable_any cv_;
    std::optional<PairedClient> client_;
};

void turn_on_display() {
    std::string err;
    if (!turn_on_virtual_display(err)) std::cerr << "[host] " << err << "\n";
}

// The virtual display while there is no tablet: out of reach of the mouse, or off if that fails.
class IdleDisplay {
public:
    explicit IdleDisplay(const HostServer::Impl& server) : server_(server) {}

    [[nodiscard]] Clock::duration poll_every() const { return std::chrono::milliseconds(parked_ ? 50 : 1000); }

    void on_session_start() { parked_ = false; }
    void on_session_end() { // the wait starts over
        idle_since_ = Clock::now();
        checked_ = false;
    }

    void tick() {
        if (parked_ && !keep_parked()) return;
        if (checked_ || Clock::now() - idle_since_ < kDisplayOffAfter || !server_.config().manages_display()) return;
        checked_ = true;
        const auto display = query_virtual_display();
        if (display.active || display.parked) put_away();
    }

private:
    // False if it stopped being ours: «Pausar el monitor virtual» was unticked or another display chosen.
    bool keep_parked() {
        if (!server_.config().manages_display()) {
            turn_on_display();
            parked_ = false;
            return false;
        }
        hold_cursor();
        if (Clock::now() - swept_ >= std::chrono::seconds(1)) {
            swept_ = Clock::now();
            sweep_parked_windows();
        }
        return true;
    }

    void put_away() {
        std::string err;
        parked_ = park_virtual_display(err);
        if (parked_) std::cout << "[host] Sin tablet: monitor virtual fuera de alcance.\n";
        else if (turn_off_virtual_display(err)) std::cout << "[host] Sin tablet: monitor virtual apagado.\n";
        else std::cout << "[host] " << err << "\n";
    }

    const HostServer::Impl& server_;
    Clock::time_point idle_since_ = Clock::now();
    Clock::time_point swept_ = Clock::now();
    bool checked_ = false;
    bool parked_ = false;
};

// The configuration may have changed (GUI) and displays may have been added or re-arranged since
// start-up (e.g. the virtual monitor was just extended): resolve both per session.
void serve_paired(PairedClient client, HostServer::Impl& server, std::stop_token st) {
    HostConfig cfg = server.config();
    if (cfg.manages_display()) turn_on_display();
    else release_cursor();

    const auto display = pick_best_display(enumerate_displays(), cfg.requested_display, cfg.requested_display_id);
    if (!display) {
        std::cerr << "[host] Display not found; closing the session.\n";
        return;
    }
    // Un monitor físico solo se transmite si el usuario lo eligió.
    if (!display->is_virtual && !cfg.display_chosen()) {
        raise_alert(server.sink, kNoDisplayAlert);
        return;
    }
    cfg.selected_display_index = display->index;
    ensure_sdr_if_virtual(*display, cfg);
    std::cout << std::format("[host] Streaming display [{}] {} {}x{}{}\n", display->index, display->device_name,
                             display->width, display->height, display->is_virtual ? " [VIRTUAL]" : "");
    try {
        serve_client(std::move(client), cfg, *display, st, server.sink);
    } catch (const std::exception& ex) {
        std::cerr << "[host] Session error: " << ex.what() << "\n";
    }
    server.sink.update([](LiveStats& ls) { ls.state = LiveStats::State::Waiting; });
}

// One tablet at a time.
void session_loop(std::stop_token st, HostServer::Impl& server, PairedSlot& slot) {
    ComGuard com;
    IdleDisplay idle(server);
    while (!st.stop_requested()) {
        auto client = slot.wait_for(st, idle.poll_every());
        if (st.stop_requested()) break;
        if (!client) {
            idle.tick();
            continue;
        }
        idle.on_session_start();
        serve_paired(std::move(*client), server, st);
        idle.on_session_end();
    }
}

// Handshakes run on their own short-lived threads, so an unpaired device that connects and stays
// silent cannot block the paired tablet. Only authenticated clients reach the session thread.
class HandshakePool {
public:
    HandshakePool(HostServer::Impl& server, PairedSlot& slot) : server_(server), slot_(slot) {}

    void forget_finished() {
        std::erase_if(running_, [](const Handshake& h) { return h.done->load(); });
    }

    void start(UniqueSocket client, const sockaddr_in& addr) {
        const uint32_t ip = addr.sin_addr.s_addr;
        if (std::count_if(running_.begin(), running_.end(), [ip](const Handshake& h) { return h.ip == ip; }) >=
            kMaxHandshakesPerIp) {
            return; // closes the socket
        }
        // Full: drop a pending one instead of the newcomer, which may be the paired tablet.
        if (running_.size() >= kMaxHandshakes) {
            std::vector<uint32_t> pending;
            for (const auto& h : running_) pending.push_back(h.ip);
            // erase() cancels and joins that thread.
            running_.erase(running_.begin() + static_cast<std::ptrdiff_t>(handshake_to_drop(pending)));
        }
        auto done = std::make_shared<std::atomic<bool>>(false);
        running_.push_back({ip, done, std::jthread(
            [this, done, key = server_.config().key, addr, sock = std::move(client)](std::stop_token cancel) mutable {
                shake(std::move(sock), addr, key, cancel);
                done->store(true);
            })});
    }

private:
    struct Handshake {
        uint32_t ip = 0;
        std::shared_ptr<std::atomic<bool>> done;
        std::jthread thread; // ends within its own deadline
    };

    void shake(UniqueSocket sock, const sockaddr_in& addr, const Key& key, std::stop_token cancel) {
        char ip[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
        PairedClient paired;
        uint16_t version = 0;
        const auto result = server_handshake(sock.get(), key, kHandshakeTimeout, paired.keys, &version, cancel);
        if (result != HandshakeResult::Ok) {
            const std::string alert = handshake_alert(result, ip, version);
            if (!alert.empty()) raise_alert(server_.sink, alert);
            return;
        }
        std::cout << std::format("[host] Paired tablet connected from {}\n", ip);
        paired.socket = std::move(sock);
        paired.addr = addr;
        slot_.put(std::move(paired));
    }

    HostServer::Impl& server_;
    PairedSlot& slot_;
    std::vector<Handshake> running_;
};

bool wait_connection(SOCKET server) {
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(server, &read_fds);
    timeval tv{};
    tv.tv_usec = 250000;
    return select(0, &read_fds, nullptr, nullptr, &tv) > 0;
}

} // namespace

HostServer::HostServer() : impl_(std::make_unique<Impl>()) {}

HostServer::~HostServer() {
    stop();
}

bool HostServer::running() const {
    std::lock_guard lock(impl_->mtx);
    return impl_->stats.state != LiveStats::State::Stopped;
}

void HostServer::update_config(const HostConfig& cfg) {
    std::lock_guard lock(impl_->mtx);
    impl_->cfg = cfg;
}

LiveStats HostServer::stats() const {
    std::lock_guard lock(impl_->mtx);
    return impl_->stats;
}

void HostServer::wait() {
    if (impl_->thread.joinable()) impl_->thread.join();
}

void HostServer::stop() {
    if (impl_->thread.joinable()) {
        impl_->thread.request_stop();
        impl_->thread.join();
    }
    std::lock_guard lock(impl_->mtx);
    impl_->stats = LiveStats{};
}

bool HostServer::start(const HostConfig& cfg, std::string& err) {
    stop();
    // Winsock is reference counted: this keeps it alive for the whole process after the first start.
    static WinsockGuard wsa;

    const auto displays = enumerate_displays();
    print_displays(displays);
    const auto selected = pick_best_display(displays, cfg.requested_display, cfg.requested_display_id);
    VirtualDisplayStatus off; // turned off until a tablet connects
    if (cfg.manages_display()) off = query_virtual_display();
    const bool waits_off = off.driver_present && !off.active;
    if (!selected && !waits_off) {
        err = "No se encontro la pantalla elegida.";
        return false;
    }
    if (std::all_of(cfg.key.begin(), cfg.key.end(), [](uint8_t b) { return b == 0; })) {
        err = "Falta la clave de emparejamiento.";
        return false;
    }
    const bool may_stream = !waits_off && (selected->is_virtual || cfg.display_chosen());
    if (!may_stream && !waits_off) {
        std::cout << "[host] " << kNoDisplayAlert << "\n";
    }

    UniqueSocket server = listen_on(cfg.port, err);
    if (!server) return false;

    {
        std::lock_guard lock(impl_->mtx);
        impl_->cfg = cfg;
        impl_->stats = LiveStats{};
        impl_->stats.state = LiveStats::State::Waiting;
        if (may_stream) {
            impl_->stats.display = std::format("{} {}x{}", selected->device_name, selected->width, selected->height);
        }
    }
    const uint16_t adv_w = cfg.width ? cfg.width : (waits_off ? off.current.width : selected->width);
    const uint16_t adv_h = cfg.height ? cfg.height : (waits_off ? off.current.height : selected->height);
    impl_->thread = std::jthread([this, srv = std::move(server), adv_w, adv_h](std::stop_token st) mutable {
        impl_->run(st, std::move(srv), adv_w, adv_h);
    });
    return true;
}

void HostServer::Impl::run(std::stop_token st, UniqueSocket server, uint16_t adv_w, uint16_t adv_h) {
    ComGuard com;
    const HostConfig start_cfg = config();
    DiscoveryBeacon beacon({
        .hostname = get_local_hostname(),
        .stream_port = start_cfg.port,
        .discovery_port = start_cfg.discovery_port,
        .width = adv_w,
        .height = adv_h,
        .fps = start_cfg.fps,
        .key_id = hex(key_id(start_cfg.key)),
    });
    std::cout << std::format(
        "[host] SideGlass listening on TCP :{} ({}x{} @ {}fps, max {:.1f} Mbps). Waiting for the tablet...\n",
        start_cfg.port, adv_w, adv_h, start_cfg.fps, start_cfg.bitrate_bps / 1e6);

    PairedSlot slot;
    std::jthread sessions([&](std::stop_token) { session_loop(st, *this, slot); });
    {
        HandshakePool handshakes(*this, slot);
        while (!st.stop_requested()) {
            handshakes.forget_finished();
            if (!wait_connection(server.get())) continue;
            sockaddr_in addr{};
            int addr_len = sizeof(addr);
            UniqueSocket client(accept(server.get(), reinterpret_cast<sockaddr*>(&addr), &addr_len));
            if (client) handshakes.start(std::move(client), addr);
        }
    }
    sessions.join();
    std::cout << "[host] Server stopped.\n";
}

} // namespace twinscreen
