#include "gui_panel.hpp"

#include "app_paths.hpp"
#include "logic.hpp"
#include "net_raii.hpp"
#include "process_util.hpp"
#include "system_setup.hpp"
#include "update_check.hpp"
#include "updater.hpp"

#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace twinscreen::gui_internal {

// --- Collapsible sections ----------------------------------------------------------------
bool Panel::section_header(int idx, const char* title, const std::string& summary, const ImVec4& summary_col) {
    auto* dl = ImGui::GetWindowDrawList();
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = dp(42);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(idx);
    const bool clicked = ImGui::InvisibleButton("##sec", ImVec2(w, h));
    if (idx == kTabletSection) tour_mark(TourStep::OpenTablet);
    const bool hov = ImGui::IsItemHovered();
    ImGui::PopID();
    if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (clicked) open_section_ = (open_section_ == idx) ? -1 : idx;
    const bool open = open_section_ == idx;

    dl->AddLine(p, ImVec2(p.x + w, p.y), u32(palette_.border));
    if (hov) dl->AddRectFilled(ImVec2(p.x, p.y + 1), ImVec2(p.x + w, p.y + h), u32(palette_.surface_hi, 0.45f));
    const float cy = p.y + h * 0.5f;
    dl->AddText(fonts_.din, dp(11), ImVec2(p.x + dp(2), cy - dp(6)), u32(open ? palette_.accent : palette_.muted),
                std::format("{:02}", idx + 1).c_str());
    tracked(dl, fonts_.din, dp(13.5f), ImVec2(p.x + dp(30), cy - dp(7.5f)), u32(palette_.text), title, dp(2.0f));

    // +/− at the right edge.
    const float cx = p.x + w - dp(10);
    const ImU32 cc = u32(open ? palette_.accent : palette_.muted);
    dl->AddLine(ImVec2(cx - dp(5), cy), ImVec2(cx + dp(5), cy), cc, dp(1.4f));
    if (!open) dl->AddLine(ImVec2(cx, cy - dp(5)), ImVec2(cx, cy + dp(5)), cc, dp(1.4f));

    const float sw = label_w(summary);
    label(dl, ImVec2(cx - dp(22) - sw, cy - dp(6)), summary, u32(summary_col));
    return open;
}

void Panel::begin_section_body() {
    ImGui::Dummy(ImVec2(0, dp(2)));
    ImGui::Indent(dp(30));
    ImGui::PushItemWidth(-FLT_MIN);
}

void Panel::end_section_body() {
    ImGui::PopItemWidth();
    ImGui::Unindent(dp(30));
    ImGui::Dummy(ImVec2(0, dp(12)));
}

void Panel::draw_sections(const LiveStats& st, const Snap& s) {
    // 01 PANTALLA
    std::string sum1;
    ImVec4 c1 = palette_.muted;
    if (!s.vdd.driver_present) {
        sum1 = "SIN MONITOR VIRTUAL";
        c1 = palette_.warn;
    } else if (!s.vdd.active) {
        sum1 = s.vdd.parked ? "EN PAUSA" : "APAGADO";
        if (!waits_off()) c1 = palette_.warn;
    } else {
        sum1 = std::format("{}×{} · {} HZ", s.vdd.current.width, s.vdd.current.height, s.vdd.current.hz);
    }
    if (section_header(0, "PANTALLA", sum1, c1)) {
        begin_section_body();
        draw_sec_screen(st, s);
        end_section_body();
    }

    // 02 TABLET
    const AdbDevice* usb = s.usb();
    std::string sum2 = "SIN CONECTAR";
    ImVec4 c2 = palette_.muted;
    if (st.state == LiveStats::State::Streaming) {
        sum2 = st.udp ? "WI-FI · EN VIVO" : "USB · EN VIVO";
        c2 = palette_.ok;
    } else if (usb) {
        sum2 = (usb->model.empty() ? std::string("TABLET") : upper_ascii(usb->model)) + " · USB";
        c2 = palette_.text;
    } else if (const AdbDevice* pend = s.pending_usb(); pend) {
        sum2 = pend->state == "unauthorized" ? "AUTORIZÁ LA DEPURACIÓN" : "DETECTANDO";
        c2 = palette_.warn;
    }
    if (section_header(1, "TABLET", sum2, c2)) {
        begin_section_body();
        draw_sec_tablet(st, s);
        end_section_body();
    }

    // 03 CALIDAD
    static constexpr std::array<const char*, 4> kEnc = {"AUTO", "AMF", "MEDIA FOUNDATION", "NVENC"};
    const std::string sum3 = std::format("{} FPS · {} MBPS · {}", settings_.fps, settings_.bitrate_mbps,
                                         kEnc[std::clamp(settings_.encoder, 0, 3)]);
    if (section_header(2, "CALIDAD", sum3, palette_.muted)) {
        begin_section_body();
        draw_sec_quality(st);
        end_section_body();
    }

    // 04 SISTEMA
    const bool setup = s.needs_setup();
    const std::string sum4 = setup                       ? "FALTA CONFIGURAR"
                             : s.public_network          ? "RED PÚBLICA"
                             : !s.update_version.empty() ? "HAY VERSIÓN NUEVA"
                                                         : "LISTO";
    if (section_header(3, "SISTEMA", sum4, setup || s.public_network ? palette_.warn : palette_.muted)) {
        begin_section_body();
        draw_sec_system(s);
        end_section_body();
    }
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y), u32(palette_.border));
    ImGui::Dummy(ImVec2(0, dp(4)));
}

void Panel::draw_screen_resolution(const LiveStats& st, const Snap& s) {
    const auto& vdd = s.vdd;
    const bool is_busy = !s.busy.empty();
    sub_label("RESOLUCIÓN DE LA TABLET");
    if (vdd.current != mode_seen_) {
        mode_seen_ = vdd.current;
        mode_sel_ = -1;
    }
    if (mode_sel_ < 0 || mode_sel_ >= static_cast<int>(vdd.modes.size())) {
        mode_sel_ = 0;
        for (int i = 0; i < static_cast<int>(vdd.modes.size()); ++i) {
            if (vdd.modes[i].width == vdd.current.width && vdd.modes[i].height == vdd.current.height &&
                vdd.modes[i].hz == vdd.current.hz) {
                mode_sel_ = i;
            }
        }
    }
    const ClientHello limits = tablet_limits(settings_);
    std::vector<std::array<uint16_t, 2>> sizes;
    for (const auto& m : vdd.modes) sizes.push_back({m.width, m.height});
    const int best = recommended_mode(sizes, limits, settings_.tablet_w_mm, settings_.tablet_h_mm);
    auto mode_label = [&](const DisplayMode& m) {
        std::string str = std::format("{} × {} @ {} Hz", m.width, m.height, m.hz);
        if (best >= 0 && m.width == sizes[best][0] && m.height == sizes[best][1]) {
            str += "   recomendada, sin escalado";
        }
        return str;
    };
    const float apply_w = ImGui::CalcTextSize("Aplicar").x + dp(28);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - apply_w - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::BeginCombo("##mode", mode_label(vdd.modes[mode_sel_]).c_str())) {
        for (int i = 0; i < static_cast<int>(vdd.modes.size()); ++i) {
            if (ImGui::Selectable(mode_label(vdd.modes[i]).c_str(), i == mode_sel_)) mode_sel_ = i;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    const DisplayMode want = vdd.modes[mode_sel_];
    const bool same =
        want.width == vdd.current.width && want.height == vdd.current.height && want.hz == vdd.current.hz;
    ImGui::BeginDisabled(is_busy || same);
    if (ImGui::Button("Aplicar", ImVec2(apply_w, 0))) {
        const std::wstring dev = vdd.device;
        const bool restart = st.state == LiveStats::State::Streaming;
        post_task("Cambiando la resolución", [this, dev, want, restart] {
            std::string err;
            const bool ok = set_display_mode(dev, want, err);
            sh_.set_notice(ok ? std::format("Resolución {}×{} aplicada.", want.width, want.height) : err, !ok);
            if (ok && restart) restart_pending_ = true;
        });
    }
    ImGui::EndDisabled();
    if (settings_.tablet_max_w > 0 && !fits_decoder(vdd.current.width, vdd.current.height, limits)) {
        dim_text(std::format("La tablet decodifica hasta {}×{}: esta resolución se escala antes de enviarla.",
                             limits.max_width, limits.max_height));
    }
}

void Panel::draw_screen_capture_source(const Snap& s) {
    ImGui::Dummy(ImVec2(0, dp(4)));
    sub_label("PANTALLA A CAPTURAR");
    std::string current = settings_.display_id.empty() ? "Automática (monitor virtual)" : "La elegida no está conectada";
    for (const auto& d : s.displays) {
        if (!d.id.empty() && d.id == settings_.display_id) {
            current = std::format("{}: {}×{}{}", d.index, d.width, d.height, d.is_virtual ? " (virtual)" : "");
        }
    }
    if (ImGui::BeginCombo("##disp", current.c_str())) {
        if (ImGui::Selectable("Automática (monitor virtual)", settings_.display_id.empty())) {
            settings_.display_id.clear();
            settings_changed();
        }
        for (const auto& d : s.displays) {
            const std::string l = std::format("{}: {} {}×{}{}{}", d.index, d.device_name, d.width, d.height,
                                              d.is_virtual ? " (virtual)" : "", d.is_primary ? " (principal)" : "");
            if (ImGui::Selectable(l.c_str(), !d.id.empty() && settings_.display_id == d.id)) {
                settings_.display_id = d.id;
                settings_changed();
            }
        }
        ImGui::EndCombo();
    }
}

void Panel::draw_sec_screen(const LiveStats& st, const Snap& s) {
    const auto& vdd = s.vdd;
    const bool is_busy = !s.busy.empty();
    if (!vdd.driver_present) {
        status_line(palette_.warn,
                    "No hay monitor virtual: sin él no hay segunda pantalla. Instalalo desde Sistema, o elegí a mano una pantalla para copiar.");
    } else if (!vdd.active && waits_off()) {
        status_line(palette_.muted,
                    std::format("El monitor virtual está en pausa. Al conectar la tablet se prende en {}×{} y en el mismo lado.",
                                vdd.current.width, vdd.current.height));
    } else if (!vdd.active) {
        status_line(palette_.warn, "El monitor virtual está instalado pero apagado.");
        ImGui::BeginDisabled(is_busy);
        if (primary_button("Extender el escritorio a la tablet")) {
            post_task("Extendiendo el escritorio", [this] {
                std::string err;
                const bool ok = extend_displays(err);
                sh_.set_notice(ok ? "Escritorio extendido." : err, !ok);
            });
        }
        ImGui::EndDisabled();
    } else if (!vdd.modes.empty()) {
        draw_screen_resolution(st, s);
    }

    if (vdd.driver_present &&
        ImGui::Checkbox("Pausar el monitor virtual cuando no hay tablet", &settings_.auto_display)) {
        settings_changed();
    }
    draw_screen_capture_source(s);
}

void Panel::draw_tablet_usb(const LiveStats& st, const Snap& s) {
    const AdbDevice* usb = s.usb();
    const AdbDevice* pending = s.pending_usb();
    const bool is_busy = !s.busy.empty();

    sub_label("USB");
    if (!s.adb_path) {
        status_line(palette_.muted,
                    "No encontré adb. Instalá Android Platform-Tools o copialo junto al exe en adb\\adb.exe.");
    } else if (usb) {
        status_line(palette_.ok, std::format("{} · {}", usb->model.empty() ? "Tablet" : usb->model, usb->serial));
        const auto it = s.installed.find(usb->serial);
        const bool checked = it != s.installed.end();
        const bool has_app = checked && it->second;
        if (checked && !has_app) {
            status_line(palette_.warn, "La app SideGlass no está instalada en la tablet.", &palette_.warn);
        }
        ImGui::BeginDisabled(is_busy || st.state == LiveStats::State::Stopped || !has_app);
        if (primary_button("Abrir app")) {
            const std::string serial = usb->serial;
            const auto path = *s.adb_path;
            const std::string uri = pairing_uri(settings_.key, get_local_hostname());
            post_task("Abriendo la app por USB", [this, serial, path, uri] {
                Adb adb(path);
                std::string err;
                adb.pair(serial, uri);
                const bool ok = adb.reverse(serial, kDefaultStreamPort, err) &&
                                adb.launch_app(serial, kDefaultStreamPort, err);
                sh_.set_notice(ok ? "App abierta en la tablet." : "No se pudo abrir la app: " + err, !ok);
            });
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(is_busy);
        if (ImGui::Button(has_app ? "Actualizar app" : "Instalar app")) {
            install_apk(usb->serial, *s.adb_path);
        }
        ImGui::EndDisabled();
        if (!apk_available() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Primero la descarga: no está guardada en esta PC.");
        }
    } else if (pending && pending->state == "unauthorized") {
        status_line(palette_.warn, "Aceptá «Permitir depuración USB» en la pantalla de la tablet.");
    } else if (pending) {
        status_line(palette_.warn,
                    std::format("Tablet detectada ({}). Reconectá el cable si no avanza.", pending->state));
    } else {
        status_line(palette_.muted, "Conectá la tablet por cable con la Depuración USB activada.");
    }
    if (!s.adb_path && ImGui::Button("Descargar Android Platform-Tools")) {
        ShellExecuteW(nullptr, L"open", L"https://developer.android.com/tools/releases/platform-tools", nullptr, nullptr,
                      SW_SHOWNORMAL);
    }
    if (ImGui::Checkbox("Abrir la app sola al conectar el cable", &settings_.auto_usb)) settings_changed();
}

void Panel::draw_tablet_wifi(const LiveStats& st, const Snap& s) {
    ImGui::Dummy(ImVec2(0, dp(6)));
    sub_label("WI-FI");
    std::string ips;
    for (const auto& ip : s.ips) ips += (ips.empty() ? "" : "   ") + ip;
    status_line(st.state != LiveStats::State::Stopped ? palette_.ok : palette_.muted,
                ips.empty() ? std::string("Sin IP local") : ips);
    dim_text("La app encuentra esta PC sola en la misma red. Puertos: 55101 TCP y 55100 UDP.");
    if (s.public_network) {
        status_line(palette_.warn, "Windows marca esta red como pública: el firewall bloquea la conexión por "
                                   "Wi-Fi. Si es tu red, cambiala a privada en Configuración > Red e Internet.");
    }
    if (!s.ips.empty() && ImGui::Button("Copiar IP")) {
        ImGui::SetClipboardText(s.ips.front().c_str());
        sh_.set_notice("IP copiada: " + s.ips.front(), false);
    }
}

void Panel::draw_sec_tablet(const LiveStats& st, const Snap& s) {
    draw_tablet_usb(st, s);
    draw_tablet_wifi(st, s);
    draw_pairing();
    ImGui::Dummy(ImVec2(0, dp(6)));
    if (ImGui::Button("Ver la visita guiada")) go_tour(TourStep::Ask);
}

// QR and manual code. Hidden until asked for: whoever sees them can connect.
void Panel::draw_pairing() {
    ImGui::Dummy(ImVec2(0, dp(6)));
    sub_label("EMPAREJAMIENTO");
    dim_text("Solo una tablet emparejada puede conectarse. Por USB se empareja sola.");
    if (ImGui::Button(show_pairing_ ? "Ocultar QR y código" : "Emparejar por Wi-Fi (mostrar QR)")) {
        show_pairing_ = !show_pairing_;
    }
    tour_mark(TourStep::ShowQr);
    if (!show_pairing_) return;

    draw_qr(pairing_uri(settings_.key, get_local_hostname()), dp(220));
    tour_mark(TourStep::ScanQr);
    dim_text("En la app: Emparejar con QR. Sin cámara, escribí este código:");
    const std::string manual = pairing_code(settings_.key);
    ImGui::PushFont(fonts_.mono, 13.0f);
    ImGui::TextWrapped("%s", manual.c_str());
    ImGui::PopFont();
    if (ImGui::Button("Copiar código")) {
        if (copy_secret(static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw), manual)) {
            sh_.set_notice("Código copiado (fuera del historial del portapapeles). Borralo al terminar.", false);
        } else {
            sh_.set_notice("No se pudo copiar el código.", true);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(confirm_new_key_ ? "Confirmar: desemparejar todas" : "Generar clave nueva")) {
        if (!confirm_new_key_) {
            confirm_new_key_ = true;
        } else {
            confirm_new_key_ = false;
            renew_key();
        }
    }
}

void Panel::renew_key() {
    Key key{};
    if (!random_bytes(key) || !save_key(app_data_dir() / "pairing.key", key)) {
        sh_.set_notice("No se pudo generar la clave nueva.", true);
        return;
    }
    settings_.key = key;
    {
        std::lock_guard lock(sh_.mtx);
        sh_.pair_uri = pairing_uri(key, get_local_hostname());
        sh_.prepared.clear(); // USB tablets get the new key right away
    }
    server_.update_config(to_config(settings_));
    if (server_.running()) restart_server(); // drops whoever was connected with the old key
    sh_.set_notice("Clave nueva: volvé a emparejar las tablets.", false);
}

bool Panel::apk_available() {
    std::error_code ec;
    return std::filesystem::exists(local_apk(), ec);
}

// Over the cable or wireless debugging. Once installed, the copy on the PC is not needed anymore.
void Panel::install_apk(const std::string& serial, const std::filesystem::path& adb_path, bool wireless) {
    const std::string uri = wireless ? pairing_uri(settings_.key, get_local_hostname()) : "";
    post_task("Instalando la app (si la tablet pregunta, tocá Instalar)", [this, serial, adb_path, uri] {
        const std::filesystem::path apk = local_apk();
        if (std::string err; !apk_available() && !download_apk(err)) {
            sh_.set_notice("App de Android: " + err, true);
            return;
        }
        Adb adb(adb_path);
        std::string out;
        const bool ok = adb.install(serial, apk, out);
        {
            std::lock_guard lock(sh_.mtx);
            sh_.app_installed.erase(serial); // re-check on the next poll
            sh_.prepared.erase(serial);      // and open it if the server is running
        }
        if (ok) {
            std::error_code ec;
            std::filesystem::remove(apk, ec);
            // The cable hands over the key when it opens the app; without it, now is the chance.
            if (!uri.empty()) tour_paired_ = adb.pair(serial, uri);
            tour_installed_ = true;
            sh_.set_notice("App instalada en la tablet.", false);
        } else if (out.find("USER_RESTRICTED") != std::string::npos) {
            sh_.set_notice("La tablet bloqueó la instalación: confirmá en la tablet (o activá "
                           "\"Instalar vía USB\" en Opciones de desarrollador) y probá de nuevo.",
                           true);
        } else {
            sh_.set_notice("La instalación falló: " + out, true);
        }
    });
}

void Panel::draw_sec_quality(const LiveStats& st) {
    bool changed = false;
    const float label_w = ImGui::GetContentRegionAvail().x * 0.34f;
    auto row = [&](const char* lbl) {
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
        ImGui::TextUnformatted(lbl);
        ImGui::PopStyleColor();
        ImGui::SameLine(label_w + dp(30));
        ImGui::SetNextItemWidth(-FLT_MIN);
    };
    row("Cuadros por segundo");
    int fps_idx = settings_.fps == 30 ? 0 : (settings_.fps >= 90 ? 2 : 1);
    if (ImGui::Combo("##fps", &fps_idx, "30 fps\0" "60 fps\0" "90 fps\0")) {
        settings_.fps = fps_idx == 0 ? 30 : (fps_idx == 2 ? 90 : 60);
        changed = true;
    }
    row("Bitrate máximo");
    changed |= ImGui::SliderInt("##br", &settings_.bitrate_mbps, 4, 50, "%d Mbps", ImGuiSliderFlags_AlwaysClamp);
    row("Codificador");
    changed |= ImGui::Combo("##enc", &settings_.encoder,
                            "Automático (según tu placa)\0" "AMD AMF\0" "Media Foundation (Intel y otras)\0" "NVIDIA NVENC\0");
    changed |= ImGui::Checkbox("Mantener HDR en el monitor virtual (colores lavados)", &settings_.keep_hdr);
    if (changed) settings_changed();
    if (st.state == LiveStats::State::Streaming) {
        dim_text("Los cambios se aplican en la próxima conexión.");
        if (ImGui::Button("Reconectar ahora")) restart_pending_ = true;
    }
}

void Panel::draw_system_windows(const Snap& s) {
    const bool is_busy = !s.busy.empty();
    sub_label("WINDOWS");
    status_line(s.vdd.driver_present ? palette_.ok : palette_.warn,
                s.vdd.driver_present ? "Monitor virtual instalado." : "Falta el monitor virtual.");
    if (s.firewall_ok.has_value()) {
        status_line(*s.firewall_ok ? palette_.ok : palette_.warn,
                    *s.firewall_ok ? "Firewall: puertos de SideGlass abiertos en red privada."
                                   : "Firewall: faltan las reglas para Wi-Fi.");
    }
    if (s.public_network) status_line(palette_.warn, "La red actual es pública: Wi-Fi no va a conectar.");
    ImGui::BeginDisabled(is_busy);
    const bool clicked = s.needs_setup() ? primary_button("Configurar Windows (administrador)")
                                         : ImGui::Button("Reparar configuración (administrador)");
    tour_mark(TourStep::Setup);
    ImGui::EndDisabled();
    if (clicked) {
        post_task("Configurando Windows (aceptá el aviso de administrador)", [this] {
            std::error_code ec;
            std::filesystem::remove(setup_log_path(), ec);
            const int code = run_elevated(L"--setup");
            std::ifstream f(setup_log_path());
            std::string line;
            while (std::getline(f, line)) {
                if (!line.empty()) std::cout << "[setup] " << line << "\n";
            }
            const bool fw_ok = firewall_rules_present();
            {
                std::lock_guard lock(sh_.mtx);
                sh_.firewall_ok = fw_ok;
                if (code == 0) { // la tablet pudo haber sido rechazada por no haber monitor: se la abre otra vez
                    sh_.prepared.clear();
                    sh_.watch_now = true;
                }
            }
            sh_.cv.notify_all();
            if (code == -1) sh_.set_notice("Configuración cancelada.", true);
            else if (code == 0) sh_.set_notice("Windows configurado.", false);
            else sh_.set_notice("La configuración terminó con errores (ver el registro).", true);
        });
    }
    ImGui::BeginDisabled(is_busy);
    const bool undo = ImGui::Button(confirm_uninstall_ ? "Confirmar: quitar lo que agregó SideGlass"
                                                       : "Desinstalar la configuración (administrador)");
    ImGui::EndDisabled();
    if (undo && !confirm_uninstall_) {
        confirm_uninstall_ = true;
    } else if (undo) {
        confirm_uninstall_ = false;
        post_task("Quitando la configuración (aceptá el aviso de administrador)", [this] {
            const int code = run_elevated(L"--uninstall");
            const bool fw_ok = firewall_rules_present();
            {
                std::lock_guard lock(sh_.mtx);
                sh_.firewall_ok = fw_ok;
            }
            if (code == -1) sh_.set_notice("Cancelado.", true);
            else if (code == 0) sh_.set_notice("Se quitó lo que había agregado SideGlass.", false);
            else sh_.set_notice("No se pudo quitar todo (ver setup.log en la carpeta de registros).", true);
        });
    }
}

void Panel::draw_system_appearance() {
    ImGui::Dummy(ImVec2(0, dp(6)));
    sub_label("APARIENCIA");
    const float label_w = ImGui::GetContentRegionAvail().x * 0.34f;
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, palette_.muted);
    ImGui::TextUnformatted("Tema");
    ImGui::PopStyleColor();
    ImGui::SameLine(label_w + dp(30));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##theme", &settings_.theme, "Automático (Windows)\0" "Oscuro\0" "Claro\0")) {
        palette_ = resolve_palette(settings_.theme);
        theme_dirty_ = true;
        settings_changed();
    }
    if (ImGui::Checkbox("Empezar a transmitir al abrir SideGlass", &settings_.autostart)) settings_changed();
}

void Panel::draw_system_version(const Snap& s) {
    ImGui::Dummy(ImVec2(0, dp(6)));
    sub_label("VERSIÓN " SIDEGLASS_VERSION);
    if (ImGui::Checkbox("Avisar si hay una versión nueva (consulta GitHub al abrir)", &settings_.check_updates)) {
        settings_changed();
    }
    if (!s.update_version.empty()) {
        status_line(palette_.accent, "Hay una versión nueva: " + s.update_version);
        ImGui::BeginDisabled(!s.busy.empty());
        if (primary_button("Actualizar y reiniciar")) {
            post_task("Descargando la versión " + s.update_version, [this, version = s.update_version] {
                std::string err;
                if (install_update(version, err)) restart_updated_ = true;
                else sh_.set_notice("No se actualizó: " + err, true);
            });
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Ver los cambios")) {
            ShellExecuteW(nullptr, L"open", kReleasesUrl, nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    std::error_code ec;
    const auto apk_bytes = std::filesystem::file_size(local_apk(), ec);
    if (!ec) {
        status_line(palette_.muted, std::format("App de Android guardada en esta PC: {:.1f} MB", apk_bytes / 1e6));
        ImGui::BeginDisabled(!s.busy.empty());
        if (ImGui::Button("Borrar la copia")) {
            std::filesystem::remove(local_apk(), ec);
            if (ec) sh_.set_notice("No se pudo borrar la app guardada.", true);
            else sh_.set_notice("Copia borrada. La app de la tablet sigue instalada.", false);
        }
        ImGui::EndDisabled();
        dim_text("Se borra sola al instalarla. Vuelve con cada versión nueva o al tocar Instalar app.");
    }
}

void Panel::draw_system_log() {
    ImGui::Dummy(ImVec2(0, dp(6)));
    sub_label("REGISTRO");
    const float h = ImGui::GetTextLineHeightWithSpacing() * 8.0f;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, palette_.well);
    ImGui::PushFont(fonts_.mono, 13.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(dp(8), dp(3)));
    if (ImGui::BeginChild("loglines", ImVec2(0, h), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar)) {
        ImGuiListClipper visible;
        visible.Begin(static_cast<int>(log_.size()));
        while (visible.Step()) {
            for (int i = visible.DisplayStart; i < visible.DisplayEnd; ++i) {
                const std::string& l = log_[static_cast<size_t>(i)];
                const bool err = l.find(" ! ") != std::string::npos || l.find("ERROR") != std::string::npos;
                ImGui::PushStyleColor(ImGuiCol_Text, err ? palette_.danger : palette_.muted);
                ImGui::TextUnformatted(l.c_str());
                ImGui::PopStyleColor();
            }
        }
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopFont();
    ImGui::PopStyleColor();
    if (ImGui::Button("Abrir carpeta de registros")) {
        ShellExecuteW(nullptr, L"open", app_data_dir().wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void Panel::draw_sec_system(const Snap& s) {
    draw_system_windows(s);
    draw_system_appearance();
    draw_system_version(s);
    draw_system_log();
}

} // namespace twinscreen::gui_internal
