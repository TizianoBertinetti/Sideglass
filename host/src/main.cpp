// SideGlass: one exe for everything.
//   SideGlass.exe                 -> control panel (GUI)
//   SideGlass.exe --setup         -> elevated Windows setup (launched by the GUI through UAC)
//   SideGlass.exe --uninstall     -> elevated removal of what --setup added
//   SideGlass.exe --serve [...]   -> headless server in the console (diagnostics / scripting)
//   SideGlass.exe --bench N ...   -> capture+encode benchmark, --list-displays, --help
#include "app_paths.hpp"
#include "display_manager.hpp"
#include "gui.hpp"
#include "host_server.hpp"
#include "log_sink.hpp"
#include "system_setup.hpp"
#include "version.hpp"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <format>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using twinscreen::HostConfig;

std::atomic<bool> g_stop{false};

void handle_signal(int) {
    g_stop = true;
}

// The exe is a GUI-subsystem program. For command-line modes, write to the console it was started
// from (or keep the redirected handles when the output goes to a file/pipe).
void attach_console() {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_UNKNOWN) {
        return; // already redirected to a file or pipe
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
        std::cout.clear();
        std::cerr.clear();
        std::cout << "\n";
    }
}

void print_usage() {
    std::cout <<
        "SideGlass " SIDEGLASS_VERSION " - tablet como segundo monitor\n"
        "Sin argumentos abre el panel de control.\n"
        "  --serve                  Servidor sin interfaz (consola)\n"
        "  --list-displays          Lista las pantallas detectadas\n"
        "  --display <idx|auto>     Pantalla a transmitir (auto = monitor virtual)\n"
        "  --width/--height <px>    Tamano del stream (default: nativo, ajustado al decoder de la tablet)\n"
        "  --fps <n>                Cuadros por segundo (default 60)\n"
        "  --bitrate <rate>         Bitrate maximo, ej. 20M (default 20M)\n"
        "  --encoder <auto|amf|nvenc|mf>  Codificador\n"
        "  --port <port>            Puerto TCP (default 55101)\n"
        "  --keep-hdr               No apagar el HDR del monitor virtual\n"
        "  --bench <s> [--bench-raw] [--bench-intra] [--dump file.h264]  Benchmark sin tablet\n"
        "  --setup                  Configura Windows (requiere administrador)\n"
        "  --uninstall              Quita lo que agregó la configuración (requiere administrador)\n";
}

struct CliOptions {
    HostConfig cfg;
    bool serve = false;
    bool list = false;
    bool help = false;
    bool setup = false;
    bool uninstall = false;
    int bench_seconds = 0;
    bool bench_raw = false;
    bool bench_intra = false;
    bool bench_hevc = false;
    std::string dump_path;
};

CliOptions parse_args(int argc, char* argv[]) {
    CliOptions o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error(std::format("Falta el valor de {}", arg));
            return argv[++i];
        };
        if (arg == "--help" || arg == "-h") o.help = true;
        else if (arg == "--serve") o.serve = true;
        else if (arg == "--setup") o.setup = true;
        else if (arg == "--uninstall") o.uninstall = true;
        else if (arg == "--list-displays") o.list = true;
        else if (arg == "--display") {
            const auto v = next();
            if (v == "auto") o.cfg.requested_display.reset();
            else o.cfg.requested_display = std::stoi(v);
        } else if (arg == "--width") o.cfg.width = static_cast<uint16_t>(std::stoi(next()));
        else if (arg == "--height") o.cfg.height = static_cast<uint16_t>(std::stoi(next()));
        else if (arg == "--fps") o.cfg.fps = static_cast<uint16_t>(std::clamp(std::stoi(next()), 10, 120));
        else if (arg == "--bitrate") o.cfg.bitrate_bps = twinscreen::parse_bitrate(next());
        else if (arg == "--encoder") {
            const auto v = next();
            if (v == "amf") o.cfg.encoder = twinscreen::EncoderBackend::Amf;
            else if (v == "mf") o.cfg.encoder = twinscreen::EncoderBackend::MediaFoundation;
            else if (v == "nvenc") o.cfg.encoder = twinscreen::EncoderBackend::Nvenc;
            else if (v == "auto") o.cfg.encoder = twinscreen::EncoderBackend::Auto;
            else throw std::runtime_error("Codificador desconocido: " + v);
        } else if (arg == "--port") o.cfg.port = static_cast<uint16_t>(std::stoi(next()));
        else if (arg == "--keep-hdr") o.cfg.keep_hdr = true;
        else if (arg == "--bench") {
            o.bench_seconds = std::max(1, std::stoi(next()));
        } else if (arg == "--bench-raw") o.bench_raw = true;
        else if (arg == "--bench-intra") o.bench_intra = true;
        else if (arg == "--bench-hevc") o.bench_hevc = true;
        else if (arg == "--dump") o.dump_path = next();
        else throw std::runtime_error(std::format("Opcion desconocida: {}", arg));
    }
    // Any streaming option without an explicit mode means "serve" (old command lines keep working).
    if (!o.help && !o.setup && !o.uninstall && !o.list && o.bench_seconds == 0) o.serve = true;
    return o;
}

int run_cli(int argc, char* argv[]) {
    attach_console();
    std::setvbuf(stdout, nullptr, _IONBF, 0); // live logs even when redirected to a file
    const CliOptions o = parse_args(argc, argv);
    if (o.help) {
        print_usage();
        return 0;
    }
    if (o.setup) {
        return twinscreen::perform_setup();
    }
    if (o.uninstall) {
        return twinscreen::perform_uninstall();
    }
    twinscreen::LogSink::instance().install(true); // also keep twinscreen.log
    if (o.list) {
        twinscreen::print_displays(twinscreen::enumerate_displays());
        return 0;
    }
    if (o.bench_seconds > 0) {
        return twinscreen::run_bench(o.cfg, o.bench_seconds, o.bench_raw, o.bench_intra, o.bench_hevc, o.dump_path);
    }

    twinscreen::HostServer server;
    std::string err;
    HostConfig cfg = o.cfg;
    // The key is never printed: pair from the window (QR or code).
    const auto key = twinscreen::load_or_create_key(twinscreen::app_data_dir() / "pairing.key", err);
    if (!key) {
        std::cerr << "[host] " << err << "\n";
        return 1;
    }
    cfg.key = *key;
    if (!server.start(cfg, err)) {
        std::cerr << "[host] " << err << "\n";
        return 1;
    }
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    while (!g_stop && server.running()) Sleep(200);
    server.stop();
    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    // Per-monitor DPI awareness: DXGI and SendInput coordinates are physical pixels, and the GUI
    // renders sharp on scaled monitors.
    // DLLs loaded at run time only from System32: the exe usually sits in Downloads.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    twinscreen::migrate_app_data();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    twinscreen::apply_process_tuning();
    int code = 0;
    try {
        code = argc > 1 ? run_cli(argc, argv) : twinscreen::run_gui();
    } catch (const std::exception& ex) {
        if (argc > 1) {
            std::cerr << "[host] Error: " << ex.what() << "\n";
        } else {
            MessageBoxA(nullptr, ex.what(), "SideGlass", MB_ICONERROR);
        }
        code = 1;
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return code;
}
