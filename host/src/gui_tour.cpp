#include "gui_panel.hpp"

#include "app_paths.hpp"
#include "process_util.hpp"
#include "system_setup.hpp"
#include "update_check.hpp"
#include "updater.hpp"

#include "imgui_internal.h" // BringWindowToDisplayFront

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <vector>

namespace twinscreen::gui_internal {

// --- Guided tour: dims the window and leaves a hole over the real control to press ---------
void Panel::go_tour(std::optional<TourStep> step) {
    tour_ = step;
    tour_since_ = Clock::now();
    tour_installed_ = false;
    if (step == TourStep::Ask) tour_paired_ = false;
    if (step == TourStep::Setup) open_section_ = kSystemSection;
    std::optional<WirelessPair> code;
    if (step == TourStep::Wireless) {
        std::array<uint8_t, 12> raw{};
        if (random_bytes(raw)) {
            const std::string h = hex(raw);
            code = WirelessPair{"sideglass-" + h.substr(0, 8), h.substr(8)};
        }
    }
    tour_wifi_qr_ = code ? code->qr() : "";
    {
        std::lock_guard lock(sh_.mtx);
        sh_.wireless_pair = code;
    }
    if (!step && !settings_.tour_done) {
        settings_.tour_done = true;
        save_settings(settings_);
    }
}

void Panel::update_tour(const LiveStats& st, const Snap& s) {
    tour_hole_.reset();
    if (!tour_) return;
    if ((*tour_ == TourStep::Usb || *tour_ == TourStep::Wireless) && tour_installed_) {
        go_tour(TourStep::Setup);
    }
    const TourSeen seen{.needs_setup = s.needs_setup(),
                        .running = st.state != LiveStats::State::Stopped,
                        .streaming = st.state == LiveStats::State::Streaming,
                        .tablet_open = open_section_ == kTabletSection,
                        .pairing_shown = show_pairing_};
    if (const auto next = tour_advance(*tour_, seen)) go_tour(next);
}

// The tablet that will connect by itself over the cable, with the app already installed.
const AdbDevice* Panel::cable_ready(const Snap& s) {
    const AdbDevice* usb = s.usb();
    const auto it = usb ? s.installed.find(usb->serial) : s.installed.end();
    return it != s.installed.end() && it->second ? usb : nullptr;
}

// Call right after the control that `step` points at.
void Panel::tour_mark(TourStep step) {
    if (tour_ != step) return;
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const float top = ImGui::GetWindowPos().y, bottom = top + ImGui::GetWindowHeight();
    if (a.y < top || b.y > bottom) {
        ImGui::SetScrollFromPosY((a.y + b.y) * 0.5f - top, 0.5f);
        animating_ = true; // draw the scrolled frame right away
    }
    const float m = dp(4);
    const float y0 = std::max(a.y - m, top), y1 = std::min(b.y + m, bottom);
    if (y1 - y0 > dp(12)) tour_hole_ = TourBox{a.x - m, y0, b.x - a.x + m * 2, y1 - y0};
}

// Four panels around the hole: they keep the clicks, so nothing else is pressed by accident.
void Panel::draw_tour_shades(float vw, float vh, ImGuiWindowFlags flags) {
    const TourBox h = tour_hole_.value_or(TourBox{0, vh, 0, 0});
    const float hx = std::clamp(h.x, 0.0f, vw), hr = std::clamp(h.x + h.w, hx, vw);
    const std::array<TourBox, 4> shades = {{{0, 0, vw, h.y},
                                            {0, h.y + h.h, vw, vh - h.y - h.h},
                                            {0, h.y, hx, h.h},
                                            {hr, h.y, vw - hr, h.h}}};
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, palette_.is_dark ? 0.68f : 0.5f));
    for (int i = 0; i < 4; ++i) {
        const TourBox& r = shades[static_cast<size_t>(i)];
        if (r.w < 1 || r.h < 1) continue;
        ImGui::SetNextWindowPos(ImVec2(r.x, r.y));
        ImGui::SetNextWindowSize(ImVec2(r.w, r.h));
        ImGui::Begin(std::format("##shade{}", i).c_str(), nullptr, flags);
        ImGui::End();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    if (tour_hole_) {
        ImGui::GetForegroundDrawList()->AddRect(ImVec2(h.x, h.y), ImVec2(h.x + h.w, h.y + h.h), u32(palette_.accent),
                                                dp(5), 0, dp(2.5f));
    }
}

void Panel::draw_tour(const LiveStats& st, const Snap& s) {
    if (!tour_) return;
    // Over the cable there is nothing to press: the app opens by itself.
    const bool by_cable = cable_ready(s) && settings_.auto_usb;
    if (tour_number(*tour_) == tour_number(TourStep::OpenTablet) && (by_cable || tour_paired_)) tour_hole_.reset();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float vw = vp->WorkSize.x, vh = vp->WorkSize.y;
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                        ImGuiWindowFlags_NoNav;
    draw_tour_shades(vw, vh, kFlags);

    const float gap = dp(12);
    const float cw = std::min(dp(400), vw - gap * 2);
    const TourBox at = tour_card_place(tour_hole_, cw, tour_card_h_ > 0 ? tour_card_h_ : dp(240), vw, vh, gap);
    ImGui::SetNextWindowPos(ImVec2(at.x, at.y));
    ImGui::SetNextWindowSizeConstraints(ImVec2(cw, 0), ImVec2(cw, vh - gap * 2));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dp(18), dp(14)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, dp(8));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette_.surface);
    ImGui::PushStyleColor(ImGuiCol_Border, palette_.border);
    ImGui::Begin("##tour", nullptr, (kFlags & ~ImGuiWindowFlags_NoScrollbar) | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow()); // pressing a panel would cover it
    ImGui::PushFont(fonts_.body, 0.0f);
    draw_tour_card(st, s, by_cable);
    ImGui::PopFont();
    const float height = ImGui::GetWindowHeight();
    if (std::abs(height - tour_card_h_) > 0.5f) animating_ = true; // place it again with its real height
    tour_card_h_ = height;
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

void Panel::tour_title(const char* text) {
    ImGui::PushFont(fonts_.body, 20.0f);
    ImGui::TextWrapped("%s", text);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, dp(2)));
}

void Panel::draw_tour_ask(float full) {
    tour_title("¿Ya tenés SideGlass en la tablet?");
    if (colored_button("Sí, ya la tengo", palette_.accent, palette_.accent_hi, palette_.accent, ImVec2(full, 0),
                       palette_.on_accent)) {
        go_tour(TourStep::Setup);
    }
    ImGui::TextWrapped("Si todavía no, elegí cómo instalarla:");
    if (ImGui::Button("Con el cable USB", ImVec2(full, 0))) go_tour(TourStep::Usb);
    if (ImGui::Button("Sin cable (Android 11 o más nuevo)", ImVec2(full, 0))) go_tour(TourStep::Wireless);
    if (ImGui::Button("Bajarla yo desde la tablet", ImVec2(full, 0))) go_tour(TourStep::Link);
}

void Panel::draw_tour_link() {
    tour_title("Bajarla desde la tablet");
    ImGui::TextWrapped("Escaneá el código con la cámara, bajá el archivo que termina en .apk y abrilo. Si "
                       "Android pregunta, permití instalar desde tu navegador.");
    const std::string url = narrow(kReleasesUrl);
    draw_qr(url, dp(180));
    if (primary_button("Ya la instalé")) {
        std::error_code ec;
        std::filesystem::remove(local_apk(), ec);
        go_tour(TourStep::Setup);
    }
    ImGui::SameLine();
    if (ImGui::Button("Copiar el link")) ImGui::SetClipboardText(url.c_str());
    ImGui::SameLine();
    if (ImGui::Button("Volver")) go_tour(TourStep::Ask);
}

void Panel::draw_tour_connect(TourStep step, const Snap& s, bool by_cable) {
    tour_title("Conectá la tablet");
    if (by_cable) {
        ImGui::TextWrapped("Está conectada por cable: la app se abre sola en la tablet. Desbloqueá la "
                           "pantalla para verla.");
    } else if (tour_paired_) {
        ImGui::TextWrapped("Ya quedó emparejada: abrí SideGlass en la tablet y elegí esta PC en la lista.");
    } else if (step == TourStep::OpenTablet) {
        ImGui::TextWrapped("Con el cable USB se conecta sola. Por Wi-Fi, tocá la sección TABLET.");
    } else if (step == TourStep::ShowQr) {
        ImGui::TextWrapped("Tocá «Emparejar por Wi-Fi (mostrar QR)».");
    } else {
        ImGui::TextWrapped("Abrí SideGlass en la tablet, tocá «Escanear QR» y apuntá a este código. Después "
                           "elegí esta PC en la lista.");
    }
    if (s.public_network && !by_cable) {
        status_line(palette_.warn, "Windows marca esta red como pública y bloquea la conexión. Si es la "
                                   "tuya, cambiala a privada en Configuración > Red e Internet.");
    }
}

void Panel::draw_tour_place(const LiveStats& st) {
    if (st.state == LiveStats::State::Streaming) {
        tour_title("Listo: la tablet es tu segunda pantalla");
        ImGui::TextWrapped("En este dibujo, arrastrá la tablet al lado donde la tenés en el escritorio. Para "
                           "usarla, llevá una ventana hacia ese lado.");
    } else {
        tour_title("Cuando la tablet se conecte");
        ImGui::TextWrapped("Va a aparecer en este dibujo: arrastrala al lado donde la tenés en el escritorio.");
    }
    if (primary_button("Terminar")) go_tour(std::nullopt);
    dim_text("La visita queda en la sección TABLET, abajo de todo.");
}

void Panel::draw_tour_card(const LiveStats& st, const Snap& s, bool by_cable) {
    const TourStep step = *tour_;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    label(ImGui::GetWindowDrawList(), ImVec2(p.x, p.y + dp(8)),
          std::format("PASO {} DE {}", tour_number(step), kTourSteps), u32(palette_.muted));
    const float exit_w = ImGui::CalcTextSize("Salir").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - exit_w);
    if (ImGui::Button("Salir")) {
        show_pairing_ = false;
        go_tour(std::nullopt);
        return;
    }
    const float full = ImGui::GetContentRegionAvail().x;
    bool can_skip = true;
    switch (step) {
        case TourStep::Ask:
            can_skip = false;
            draw_tour_ask(full);
            break;
        case TourStep::Usb:
        case TourStep::Wireless:
            can_skip = false;
            draw_tour_install(s, step == TourStep::Wireless);
            break;
        case TourStep::Link:
            can_skip = false;
            draw_tour_link();
            break;
        case TourStep::Setup:
            tour_title("Prepará Windows");
            ImGui::TextWrapped("Falta el monitor virtual o el permiso del firewall. Tocá «Configurar Windows» y "
                               "aceptá el aviso de administrador. Se hace una sola vez.");
            break;
        case TourStep::Start:
            tour_title("Empezá a transmitir");
            ImGui::TextWrapped("Tocá INICIAR.");
            break;
        case TourStep::OpenTablet:
        case TourStep::ShowQr:
        case TourStep::ScanQr:
            draw_tour_connect(step, s, by_cable);
            break;
        case TourStep::Place:
            can_skip = false;
            draw_tour_place(st);
            break;
    }
    if (can_skip && ImGui::Button("Saltar este paso")) go_tour(tour_skip(step));
}

void Panel::draw_tour_install_need_adb(const Snap& s) {
    ImGui::TextWrapped("Para instalar desde la PC hace falta adb, una herramienta de Google que esta PC no tiene. "
                       "Pesa unos 8 MB. Al bajarla aceptás los términos del SDK de Android.");
    if (s.notice_error && s.notice_at > tour_since_) status_line(palette_.danger, s.notice, &palette_.danger);
    if (primary_button("Bajarla de Google")) {
        post_task("Bajando adb de Google", [this] {
            std::string err;
            if (!download_adb(err)) {
                sh_.set_notice("adb: " + err, true);
                return;
            }
            std::lock_guard lock(sh_.mtx);
            sh_.find_adb = sh_.watch_now = true;
            sh_.cv.notify_all();
        });
    }
    ImGui::SameLine();
    if (ImGui::Button("Volver")) go_tour(TourStep::Ask);
}

void Panel::draw_tour_install_devices(const Snap& s, bool wireless) {
    std::vector<const AdbDevice*> ready;
    bool waiting_ok = false;
    for (const auto& d : s.devices) {
        if (d.usb == wireless) continue;
        if (d.state == "device") ready.push_back(&d);
        else waiting_ok |= d.state == "unauthorized";
    }
    if (ready.empty()) {
        ImGui::TextWrapped(
            "%s", wireless
                      ? "1. En la tablet: Ajustes, Acerca de la tablet, y tocá siete veces «Número de compilación» (en Xiaomi, "
                        "«Versión del SO»).\n2. En Opciones de desarrollador, activá «Depuración inalámbrica» y entrá ahí.\n"
                        "3. Tocá «Vincular dispositivo con código QR» y apuntá a este código."
                      : "1. En la tablet: Ajustes, Acerca de la tablet, y tocá siete veces «Número de compilación» (en Xiaomi, "
                        "«Versión del SO»).\n2. En Opciones de desarrollador, activá «Depuración USB».\n3. Conectá el cable.");
        if (wireless && !tour_wifi_qr_.empty()) draw_qr(tour_wifi_qr_, dp(180));
        if (waiting_ok) status_line(palette_.warn, "Aceptá «Permitir depuración USB» en la pantalla de la tablet.");
        else status_line(palette_.muted, "Esperando a la tablet…");
    } else {
        status_line(palette_.ok, "Tablet encontrada.");
    }
    if (s.notice_error && s.notice_at > tour_since_) status_line(palette_.danger, s.notice, &palette_.danger);
    for (const AdbDevice* d : ready) {
        const auto it = s.installed.find(d->serial);
        const std::string name = d->model.empty() ? d->serial : d->model;
        ImGui::PushID(d->serial.c_str());
        if (it != s.installed.end() && it->second) {
            status_line(palette_.ok, "Ya está instalada en " + name + ".");
            if (primary_button("Seguir")) go_tour(TourStep::Setup);
            ImGui::SameLine();
            if (ImGui::Button("Instalarla de nuevo")) install_apk(d->serial, *s.adb_path, wireless);
        } else if (primary_button(("Instalar en " + name).c_str())) {
            install_apk(d->serial, *s.adb_path, wireless);
        }
        ImGui::PopID();
    }
    if (ImGui::Button("Volver")) go_tour(TourStep::Ask);
}

void Panel::draw_tour_install(const Snap& s, bool wireless) {
    tour_title(wireless ? "Instalar sin cable" : "Instalar con el cable");
    if (!s.busy.empty()) {
        status_line(palette_.accent, s.busy + "…");
        return;
    }
    if (!s.adb_path) {
        draw_tour_install_need_adb(s);
        return;
    }
    draw_tour_install_devices(s, wireless);
}

} // namespace twinscreen::gui_internal
