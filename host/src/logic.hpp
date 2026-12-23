// Decisiones sin efectos secundarios (se prueban en host/tests).
#pragma once

#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace twinscreen {

// Config.flags: el intra-refresh solo se anuncia si el encoder lo está haciendo de verdad. Si se
// anuncia sin serlo, la app no pide IDR tras una pérdida y la imagen queda rota.
[[nodiscard]] inline uint16_t config_flags(bool intra_refresh_active, bool hevc) {
    return static_cast<uint16_t>((intra_refresh_active ? kConfigFlagIntraRefresh : 0) |
                                 (hevc ? kConfigFlagHevc : 0));
}

// Virtual Display Driver: el adaptador es Root\MttVDD y su monitor MONITOR\MTT1337\...
[[nodiscard]] inline bool is_vdd_device_id(std::wstring_view id) {
    std::wstring s(id);
    for (auto& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s == L"root\\mttvdd" || s.starts_with(L"monitor\\mtt1337\\");
}

// "v1.2.3", "1.2" o "0.5.0-beta" -> {1,2,3}. nullopt si no empieza con un número.
[[nodiscard]] inline std::optional<std::array<int, 3>> parse_version(std::string_view text) {
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
    std::array<int, 3> v{};
    size_t i = 0;
    for (int part = 0; part < 3; ++part) {
        if (i >= text.size() || text[i] < '0' || text[i] > '9') {
            if (part == 0) return std::nullopt;
            break;
        }
        int n = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9' && n < 100000) n = n * 10 + (text[i++] - '0');
        v[part] = n;
        if (i >= text.size() || text[i] != '.') break;
        ++i;
    }
    return v;
}

// SHA-256 de `name` en un SHA256SUMS.txt ("<64 hex>  <nombre>" por línea), en minúsculas.
[[nodiscard]] inline std::optional<std::string> find_sha256(std::string_view sums, std::string_view name) {
    while (!sums.empty()) {
        const size_t end = sums.find('\n');
        auto line = sums.substr(0, end);
        sums = end == std::string_view::npos ? std::string_view{} : sums.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.size() != 66 + name.size() || !line.ends_with(name) || line[64] != ' ') continue;
        std::string hash(line.substr(0, 64));
        for (auto& c : hash) {
            if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
        }
        if (hash.find_first_not_of("0123456789abcdef") == std::string::npos) return hash;
    }
    return std::nullopt;
}

struct FileSwap {
    std::filesystem::path from;
    std::filesystem::path to;
};

[[nodiscard]] inline std::filesystem::path old_name(std::filesystem::path path) {
    path += L".old";
    return path;
}

// Pone cada `from` en su `to`, todos o ninguno. Windows deja renombrar un exe abierto pero no pisarlo: lo
// anterior se aparta como .old, vuelve a su lugar si algo falla y se borra al final (el exe en uso queda).
[[nodiscard]] inline bool replace_files(const std::vector<FileSwap>& swaps, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    size_t done = 0;
    bool ok = true;
    for (; done < swaps.size(); ++done) {
        const auto& s = swaps[done];
        const auto old = old_name(s.to);
        fs::remove(old, ec);
        const bool existed = fs::exists(s.to, ec);
        if (existed) {
            fs::rename(s.to, old, ec);
            if (ec) {
                ok = false;
                break;
            }
        }
        fs::rename(s.from, s.to, ec);
        if (ec) {
            std::error_code back;
            if (existed) fs::rename(old, s.to, back);
            ok = false;
            break;
        }
    }
    if (!ok) {
        err = "no se pudieron reemplazar los archivos (" + std::to_string(ec.value()) + ").";
        while (done-- > 0) {
            std::error_code back;
            fs::remove(swaps[done].to, back);
            if (fs::exists(old_name(swaps[done].to), back)) fs::rename(old_name(swaps[done].to), swaps[done].to, back);
        }
        return false;
    }
    for (const auto& s : swaps) fs::remove(old_name(s.to), ec);
    return true;
}

// Versión más alta entre los "tag_name" de la respuesta de GitHub, si es más nueva que `current`.
[[nodiscard]] inline std::optional<std::string> newer_release(std::string_view json, std::string_view current) {
    const auto mine = parse_version(current);
    if (!mine) return std::nullopt;
    std::optional<std::string> best;
    auto best_v = *mine;
    constexpr std::string_view key = "\"tag_name\"";
    for (size_t pos = json.find(key); pos != std::string_view::npos; pos = json.find(key, pos + key.size())) {
        size_t i = pos + key.size();
        while (i < json.size() && (json[i] == ' ' || json[i] == ':')) ++i;
        if (i >= json.size() || json[i] != '"') continue;
        const size_t end = json.find('"', ++i);
        if (end == std::string_view::npos) break;
        const auto tag = json.substr(i, end - i);
        const auto v = parse_version(tag);
        if (v && *v > best_v) {
            best_v = *v;
            best = std::to_string(best_v[0]) + "." + std::to_string(best_v[1]) + "." + std::to_string(best_v[2]);
        }
    }
    return best;
}

struct ResolutionBlock {
    std::string id;   // "ancho x alto"
    std::string text; // <resolution>...</resolution> tal como está en el archivo
    std::string key;  // el bloque sin espacios, para comparar aunque otro programa lo haya reformateado
};

[[nodiscard]] inline std::vector<ResolutionBlock> resolution_blocks(const std::string& xml) {
    auto compact = [](std::string v) {
        std::erase_if(v, [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; });
        return v;
    };
    auto value = [&](const std::string& block, const std::string& tag) {
        const auto a = block.find("<" + tag + ">");
        const auto b = block.find("</" + tag + ">");
        if (a == std::string::npos || b == std::string::npos) return std::string{};
        return compact(block.substr(a + tag.size() + 2, b - a - tag.size() - 2));
    };
    std::vector<ResolutionBlock> out;
    size_t pos = 0;
    while ((pos = xml.find("<resolution>", pos)) != std::string::npos) {
        const auto end = xml.find("</resolution>", pos);
        if (end == std::string::npos) break;
        const std::string text = xml.substr(pos, end + 13 - pos);
        out.push_back({value(text, "width") + "x" + value(text, "height"), text, compact(text)});
        pos = end + 13;
    }
    return out;
}

// Agrega a una vdd_settings.xml ajena solo las resoluciones que le faltan; no toca nada más.
// nullopt = ya las tiene todas o el archivo no se entiende (no se modifica).
[[nodiscard]] inline std::optional<std::string> merge_vdd_settings(const std::string& existing,
                                                                   const std::string& ours) {
    const auto close = existing.rfind("</resolutions>");
    if (close == std::string::npos) return std::nullopt;
    const auto have = resolution_blocks(existing);
    std::string add;
    for (const auto& b : resolution_blocks(ours)) {
        if (std::none_of(have.begin(), have.end(), [&](const ResolutionBlock& h) { return h.id == b.id; })) {
            add += "    " + b.text + "\n    ";
        }
    }
    if (add.empty()) return std::nullopt;
    std::string merged = existing;
    merged.insert(close, add);
    return merged;
}

// Lo inverso, para desinstalar: saca de la configuración actual las resoluciones que agregó SideGlass
// (las de `ours` que no estaban en `original` y que nadie cambió después). Todo lo demás queda.
// nullopt = no hay nada para sacar.
[[nodiscard]] inline std::optional<std::string> remove_added_resolutions(const std::string& current,
                                                                         const std::string& ours,
                                                                         const std::string& original) {
    const auto mine = resolution_blocks(ours);
    const auto before = resolution_blocks(original);
    std::string out = current;
    size_t pos = 0;
    for (const auto& block : resolution_blocks(current)) {
        const size_t at = out.find(block.text, pos);
        const bool added =
            std::any_of(mine.begin(), mine.end(), [&](const ResolutionBlock& m) { return m.key == block.key; }) &&
            std::none_of(before.begin(), before.end(), [&](const ResolutionBlock& o) { return o.id == block.id; });
        if (!added) {
            pos = at + block.text.size();
            continue;
        }
        size_t from = at;
        size_t to = at + block.text.size();
        if (at >= 4 && out.compare(at - 4, 4, "    ") == 0 && out.compare(to, 5, "\n    ") == 0) {
            from -= 4; // tal como lo insertó merge_vdd_settings()
            to += 5;
        } else { // reformateado: la línea entera
            while (from > 0 && (out[from - 1] == ' ' || out[from - 1] == '\t')) --from;
            if (to < out.size() && out[to] == '\r') ++to;
            if (to < out.size() && out[to] == '\n') ++to;
        }
        out.erase(from, to - from);
        pos = from;
    }
    if (out == current) return std::nullopt;
    return out;
}

// Cupo de handshakes lleno: cuál descartar para que entre uno nuevo. `ips` en orden de llegada (no
// vacía); devuelve el más viejo de la IP que más pendientes tiene.
[[nodiscard]] inline size_t handshake_to_drop(const std::vector<uint32_t>& ips) {
    size_t victim = 0;
    std::ptrdiff_t most = 0;
    for (size_t i = 0; i < ips.size(); ++i) {
        const auto n = std::count(ips.begin(), ips.end(), ips[i]);
        if (n > most) {
            most = n;
            victim = i;
        }
    }
    return victim;
}

struct NetworkInfo {
    bool is_public = false;
    bool internet = false;
};

// Avisar si la red por la que se sale a internet es pública (las reglas de firewall son solo para
// redes privadas), o si no hay internet y todas las redes conectadas son públicas. Los adaptadores
// virtuales "no identificados" no alcanzan para avisar.
[[nodiscard]] inline bool should_warn_public_network(const std::vector<NetworkInfo>& nets) {
    if (std::any_of(nets.begin(), nets.end(), [](const NetworkInfo& n) { return n.internet; })) {
        return std::any_of(nets.begin(), nets.end(), [](const NetworkInfo& n) { return n.internet && n.is_public; });
    }
    return !nets.empty() && std::all_of(nets.begin(), nets.end(), [](const NetworkInfo& n) { return n.is_public; });
}

// Pasa los datos de la carpeta vieja (%LOCALAPPDATA%\TwinScreen) a la nueva sin pisar ni borrar
// nada que ya exista. Si no se puede renombrar (la versión vieja sigue abierta), copia.
inline void migrate_data_dir(const std::filesystem::path& old_dir, const std::filesystem::path& new_dir) {
    std::error_code ec;
    if (std::filesystem::exists(new_dir, ec) || !std::filesystem::is_directory(old_dir, ec)) return;
    std::filesystem::rename(old_dir, new_dir, ec);
    if (!ec) return;
    ec.clear();
    std::filesystem::copy(old_dir, new_dir,
                          std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing, ec);
}

// Guarda el registro de la sesión anterior antes de truncarlo.
inline void keep_previous_log(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return;
    auto previous = file;
    previous.replace_extension(".anterior.log");
    std::filesystem::remove(previous, ec);
    std::filesystem::rename(file, previous, ec);
}

// ¿La tablet puede recibir este modo sin que la PC lo achique?
[[nodiscard]] inline bool fits_decoder(uint16_t w, uint16_t h, const ClientHello& limits) {
    const auto fit = fit_stream_size(w, h, limits);
    return fit.width == w && fit.height == h;
}

// Modo recomendado del monitor virtual: el más grande que la tablet decodifica sin escalar,
// prefiriendo la forma de su pantalla. -1 si ninguno entra.
[[nodiscard]] inline int recommended_mode(const std::vector<std::array<uint16_t, 2>>& modes,
                                          const ClientHello& limits, int screen_w_mm, int screen_h_mm) {
    int best = -1;
    bool best_shape = false;
    uint32_t best_area = 0;
    for (size_t i = 0; i < modes.size(); ++i) {
        const auto [w, h] = modes[i];
        if (!fits_decoder(w, h, limits)) continue;
        bool shape = false;
        if (screen_w_mm > 0 && screen_h_mm > 0) {
            const double ratio = (static_cast<double>(w) / h) / (static_cast<double>(screen_w_mm) / screen_h_mm);
            shape = ratio > 0.97 && ratio < 1.03;
        }
        const uint32_t area = static_cast<uint32_t>(w) * h;
        if (best < 0 || (shape && !best_shape) || (shape == best_shape && area > best_area)) {
            best = static_cast<int>(i);
            best_shape = shape;
            best_area = area;
        }
    }
    return best;
}

} // namespace twinscreen
