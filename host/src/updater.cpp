#include "updater.hpp"
#include "update_check.hpp"

#include "app_paths.hpp"
#include "logic.hpp"
#include "process_util.hpp"
#include "secure.hpp"
#include "version.hpp"

#include <windows.h>

#include <format>
#include <fstream>
#include <iterator>
#include <vector>

namespace twinscreen {
namespace {

namespace fs = std::filesystem;

#ifdef SIDEGLASS_TEST_DOWNLOADS // solo para probar contra un servidor local (ver CMakeLists)
constexpr wchar_t kDownloads[] = SIDEGLASS_TEST_DOWNLOADS;
constexpr wchar_t kProtocol[] = L"=http";
#else
constexpr auto& kDownloads = kReleaseDownloads;
constexpr wchar_t kProtocol[] = L"=https";
#endif

std::wstring system32(const wchar_t* name) {
    wchar_t dir[MAX_PATH]{};
    GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\" + name;
}

std::optional<std::string> read_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(f), {});
}

bool fetch(const std::string& version, const std::string& name, const fs::path& dest) {
    return run_process(system32(L"curl.exe"),
                       std::format(L"-fsSL --proto {} --connect-timeout 15 --max-time 600 -o \"{}\" {}/v{}/{}", kProtocol,
                                   dest.wstring(), kDownloads, widen(version), widen(name)),
                       610'000)
        .ok();
}

// Baja un archivo de la release y lo compara con el SHA256SUMS.txt de esa misma release.
bool fetch_checked(const std::string& version, const std::string& name, const fs::path& dir, std::string& err) {
    if (!fetch(version, "SHA256SUMS.txt", dir / L"SHA256SUMS.txt") || !fetch(version, name, dir / name)) {
        err = "no se pudo descargar (¿hay internet?).";
        return false;
    }
    const auto sums = read_file(dir / L"SHA256SUMS.txt");
    const auto data = read_file(dir / name);
    const auto want = sums ? find_sha256(*sums, name) : std::nullopt;
    if (!want || !data ||
        hex(sha256({reinterpret_cast<const uint8_t*>(data->data()), data->size()})) != *want) {
        err = "la descarga no coincide con su SHA-256: no se instala.";
        return false;
    }
    return true;
}

// Carpeta de trabajo al lado del exe: el reemplazo final es un cambio de nombre en el mismo disco.
struct WorkDir {
    fs::path path = exe_path().parent_path() / L".sideglass-update";
    bool ok = false;
    WorkDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
        ok = fs::create_directory(path, ec);
    }
    ~WorkDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

constexpr char kNoWrite[] = "no se puede escribir en la carpeta del programa.";

} // namespace

fs::path local_apk() {
    return exe_path().parent_path() / L"SideGlass.apk";
}

bool download_apk(std::string& err) {
    const WorkDir work;
    if (!work.ok) {
        err = kNoWrite;
        return false;
    }
    const std::string name = "SideGlass-" SIDEGLASS_VERSION ".apk";
    if (!fetch_checked(SIDEGLASS_VERSION, name, work.path, err)) return false;
    return replace_files({{work.path / name, local_apk()}}, err);
}

bool download_adb(std::string& err) {
    const auto dir = app_data_dir();
    const auto zip = dir / L"platform-tools.zip";
    const bool ok =
        run_process(system32(L"curl.exe"),
                    std::format(L"-q -fsSL --proto =https --connect-timeout 15 --max-time 300 -o \"{}\" "
                                L"https://dl.google.com/android/repository/platform-tools-latest-windows.zip",
                                zip.wstring()),
                    310'000)
            .ok() &&
        run_process(system32(L"tar.exe"), std::format(L"-xf \"{}\" -C \"{}\"", zip.wstring(), dir.wstring()), 60'000).ok();
    std::error_code ec;
    fs::remove(zip, ec);
    if (ok && fs::exists(dir / L"platform-tools" / L"adb.exe", ec)) return true;
    err = "no se pudo bajar adb (¿hay internet?).";
    return false;
}

bool install_update(const std::string& version, std::string& err) {
    const WorkDir work;
    if (!work.ok) {
        err = kNoWrite;
        return false;
    }
    const std::string name = "SideGlass-" + version + "-windows-x64.zip";
    if (!fetch_checked(version, name, work.path, err)) return false;
    const auto unpacked = work.path / L"nuevo";
    std::error_code ec;
    fs::create_directory(unpacked, ec);
    if (!run_process(system32(L"tar.exe"),
                     std::format(L"-xf \"{}\" -C \"{}\"", (work.path / name).wstring(), unpacked.wstring()), 60'000)
             .ok() ||
        !fs::exists(unpacked / L"SideGlass.exe", ec) || !fs::exists(unpacked / L"SideGlass.apk", ec)) {
        err = "el paquete descargado está incompleto.";
        return false;
    }
    std::vector<FileSwap> swaps{{unpacked / L"SideGlass.exe", exe_path()}, {unpacked / L"SideGlass.apk", local_apk()}};
    // Los documentos solo si la carpeta es la del paquete: suelto en Descargas, un README.md puede ser de otra cosa.
    const auto dir = exe_path().parent_path();
    if (fs::exists(dir / L"THIRD_PARTY_NOTICES.md", ec)) {
        for (const auto* doc : {L"README.md", L"CHANGELOG.md", L"LICENSE", L"THIRD_PARTY_NOTICES.md"}) {
            if (fs::exists(unpacked / doc, ec)) swaps.push_back({unpacked / doc, dir / doc});
        }
    }
    return replace_files(swaps, err);
}

void clean_update_leftovers() {
    // El exe viejo no se puede borrar mientras su proceso termina de cerrarse.
    for (int i = 0; i < 20; ++i) {
        std::error_code ec;
        fs::remove(old_name(exe_path()), ec);
        if (!ec) return;
        Sleep(250);
    }
}

} // namespace twinscreen
