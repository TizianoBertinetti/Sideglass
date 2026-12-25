#include "gui_panel.hpp"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <format>
#include <set>
#include <string>
#include <vector>

namespace twinscreen::gui_internal {

// Same placement rule as set_display_position() so the drawing does not jump when Windows
// reports the new arrangement.
void Panel::place_glass(StageBox& g, const StageBox& prim, DisplayPosition pos) {
    switch (pos) {
        case DisplayPosition::Right:
            g.x = prim.x + prim.w;
            g.y = prim.y + std::trunc((prim.h - g.h) / 2);
            break;
        case DisplayPosition::Left:
            g.x = prim.x - g.w;
            g.y = prim.y + std::trunc((prim.h - g.h) / 2);
            break;
        case DisplayPosition::Top:
            g.x = prim.x + std::trunc((prim.w - g.w) / 2);
            g.y = prim.y - g.h;
            break;
        case DisplayPosition::Bottom:
            g.x = prim.x + std::trunc((prim.w - g.w) / 2);
            g.y = prim.y + prim.h;
            break;
    }
}

// "53,1 cm · 1920 px" when the physical size is known, "1920 px" otherwise.
std::string Panel::measure(float mm, int px) {
    if (mm <= 0) return std::format("{} px", px);
    std::string cm = std::format("{:.1f}", mm / 10.0f);
    std::replace(cm.begin(), cm.end(), '.', ',');
    return std::format("{} cm · {} px", cm, px);
}

// Diagonal in inches, e.g. " · 23,8\"" (empty when unknown).
std::string Panel::diagonal(float mm_w, float mm_h) {
    if (mm_w <= 0 || mm_h <= 0) return {};
    std::string in = std::format("{:.1f}", std::hypot(mm_w, mm_h) / 25.4f);
    if (in.ends_with(".0")) in.resize(in.size() - 2);
    std::replace(in.begin(), in.end(), '.', ',');
    return " · " + in + "\"";
}

std::vector<Panel::StageBox> Panel::target_layout(const Snap& s, std::optional<DisplayPosition> pos) {
    std::vector<StageBox> v;
    int n = 0;
    for (const auto& d : s.displays) {
        StageBox b;
        b.key = d.is_virtual ? "glass" : d.device_name;
        b.x = static_cast<float>(d.left);
        b.y = static_cast<float>(d.top);
        b.w = static_cast<float>(d.width);
        b.h = static_cast<float>(d.height);
        b.real_w = d.width;
        b.real_h = d.height;
        b.mm_w = d.width_mm;
        b.mm_h = d.height_mm;
        b.glass = d.is_virtual;
        b.primary = d.is_primary;
        b.number = d.is_virtual ? 0 : ++n;
        v.push_back(std::move(b));
    }
    int prim = -1, glass = -1;
    for (int i = 0; i < static_cast<int>(v.size()); ++i) {
        if (v[i].glass) glass = i;
        else if (v[i].primary || prim < 0) prim = v[i].primary ? i : (prim < 0 ? i : prim);
    }
    if (prim < 0) return v;
    // Tablet screen size, as the app last reported it (in the same orientation as the glass).
    float tw = static_cast<float>(settings_.tablet_w_mm), th = static_cast<float>(settings_.tablet_h_mm);
    if (glass >= 0 && tw > 0 && th > 0 &&
        (v[static_cast<size_t>(glass)].real_w > v[static_cast<size_t>(glass)].real_h) != (tw > th)) {
        std::swap(tw, th);
    }
    if (glass < 0) {
        StageBox g;
        g.key = "glass";
        g.real_w = s.vdd.current.width ? s.vdd.current.width : 1728;
        g.real_h = s.vdd.current.height ? s.vdd.current.height : 1080;
        g.w = static_cast<float>(g.real_w);
        g.h = static_cast<float>(g.real_h);
        g.glass = true;
        g.phantom = true;
        v.push_back(std::move(g));
        glass = static_cast<int>(v.size()) - 1;
        if (tw > 0 && th > 0 && (v.back().real_w > v.back().real_h) != (tw > th)) std::swap(tw, th);
        pos = s.vdd.position;
    }
    StageBox& g = v[static_cast<size_t>(glass)];
    const StageBox& p = v[static_cast<size_t>(prim)];
    g.mm_w = tw;
    g.mm_h = th;
    // Physical scale: with both sizes known, the glass is drawn at its real size relative to
    // the main monitor (an 11" tablet looks small next to a 27" monitor), glued to its side.
    const bool physical = p.mm_w > 0 && p.w > 0 && tw > 0 && th > 0;
    if (physical) {
        const float mm_per_px = p.mm_w / p.w;
        g.w = tw / mm_per_px;
        g.h = th / mm_per_px;
        if (!pos) pos = s.vdd.position;
    }
    if (pos) {
        place_glass(g, p, *pos);
        // At physical scale a side-by-side tablet "stands on the desk": bottoms aligned.
        if (physical && (*pos == DisplayPosition::Left || *pos == DisplayPosition::Right)) g.y = p.y + p.h - g.h;
    }
    return v;
}

// Eases every box toward its target (desktop coordinates), so moving the tablet and the
// re-fitting of the stage are animated instead of jumping.
void Panel::animate(std::vector<StageBox>& boxes) {
    const float dt = std::min(ImGui::GetIO().DeltaTime, 1.0f / 30.0f);
    const float k = 1.0f - std::exp(-dt * 13.0f);
    animating_ = false;
    std::set<std::string> keys;
    for (auto& b : boxes) {
        keys.insert(b.key);
        auto it = anim_.find(b.key);
        if (it == anim_.end()) {
            anim_[b.key] = ImVec4(b.x, b.y, b.w, b.h);
            continue;
        }
        ImVec4& a = it->second;
        a.x += (b.x - a.x) * k;
        a.y += (b.y - a.y) * k;
        a.z += (b.w - a.z) * k;
        a.w += (b.h - a.w) * k;
        const float diff =
            std::max({std::abs(b.x - a.x), std::abs(b.y - a.y), std::abs(b.w - a.z), std::abs(b.h - a.w)});
        if (diff > 2.0f) {
            animating_ = true;
        } else {
            a = ImVec4(b.x, b.y, b.w, b.h);
        }
        b.x = a.x;
        b.y = a.y;
        b.w = a.z;
        b.h = a.w;
    }
    for (auto it = anim_.begin(); it != anim_.end();) {
        it = keys.contains(it->first) ? std::next(it) : anim_.erase(it);
    }
}

// Glass contents: the live picture of the virtual monitor, the cyan frame and the label chip.
void Panel::draw_glass(ImDrawList* dl, ImVec2 a, ImVec2 c, bool streaming, const std::string& name) {
    dl->AddRectFilled(a, c, u32(palette_.canvas));
    glass_seen_ = ImGui::IsRectVisible(a, c);
    ID3D11ShaderResourceView* v = preview_.running() ? preview_.view_for_width(c.x - a.x) : nullptr;
    if (use_gdi_) {
        sh_preview_wanted();
        if (!v) v = preview_srv_;
    }
    if (v) {
        dl->AddImage(ImTextureRef(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(v))), ImVec2(a.x + 1, a.y + 1),
                     ImVec2(c.x - 1, c.y - 1), ImVec2(0, 0), ImVec2(1, 1),
                     IM_COL32(255, 255, 255, streaming ? 255 : 175));
    } else {
        dl->PushClipRect(a, c, true);
        for (float t = -(c.y - a.y); t < c.x - a.x; t += dp(9)) {
            dl->AddLine(ImVec2(a.x + t, c.y), ImVec2(a.x + t + (c.y - a.y), a.y), u32(palette_.border), 1.0f);
        }
        dl->PopClipRect();
    }
    dl->AddRect(a, c, u32(palette_.accent), 0.0f, 0, dp(1.5f));
    viewfinder(dl, a, c, u32(palette_.accent), dp(5), dp(12), dp(2));
    const float tw = label_w(name);
    if (c.x - a.x > tw + dp(30) && c.y - a.y > dp(40)) {
        const ImVec2 q0(a.x + dp(7), a.y + dp(7));
        const ImVec2 q1(q0.x + tw + dp(14), q0.y + dp(19));
        dl->AddRectFilled(q0, q1, u32(palette_.canvas, 0.88f), dp(3));
        label(dl, ImVec2(q0.x + dp(7), q0.y + dp(4)), name, u32(palette_.accent));
    }
}

void Panel::draw_stage_chrome(ImDrawList* dl, ImVec2 p0, ImVec2 p1, bool can_drag) {
    dl->AddRectFilled(p0, p1, u32(palette_.well), dp(8));
    dl->AddRect(p0, p1, u32(palette_.border), dp(8), 0, 1.0f);

    // Registration crosses in the corners.
    const ImU32 reg = u32(palette_.muted, 0.45f);
    const float ro = dp(12), rl = dp(4);
    for (const ImVec2 cr : {ImVec2(p0.x + ro, p0.y + ro), ImVec2(p1.x - ro, p0.y + ro),
                            ImVec2(p0.x + ro, p1.y - ro), ImVec2(p1.x - ro, p1.y - ro)}) {
        dl->AddLine(ImVec2(cr.x - rl, cr.y), ImVec2(cr.x + rl + 1, cr.y), reg, 1.0f);
        dl->AddLine(ImVec2(cr.x, cr.y - rl), ImVec2(cr.x, cr.y + rl + 1), reg, 1.0f);
    }
    if (tour_ == TourStep::Place) {
        tour_hole_ = TourBox{p0.x - dp(3), p0.y - dp(3), (p1.x - p0.x) + dp(6), (p1.y - p0.y) + dp(6)};
    }
    label(dl, ImVec2(p0.x + dp(26), p0.y + dp(8)), "DISPOSICIÓN DE PANTALLAS", u32(palette_.muted));
    if (can_drag) {
        const char* hint = "ARRASTRÁ LA TABLET PARA CAMBIARLA DE LADO";
        label(dl, ImVec2(p1.x - dp(26) - label_w(hint), p0.y + dp(8)), hint, u32(palette_.muted, 0.75f));
    }
}

// Dimensions go on the outer sides of the arrangement.
void Panel::draw_stage_dimensions(ImDrawList* dl, const StageTransform& tr, const StageBox& b, ImVec2 a, ImVec2 c) {
    const float ccx = (tr.minx + tr.maxx) * 0.5f, ccy = (tr.miny + tr.maxy) * 0.5f;
    const float eps_x = (tr.maxx - tr.minx) * 0.02f, eps_y = (tr.maxy - tr.miny) * 0.02f;
    const float bcx = b.x + b.w * 0.5f, bcy = b.y + b.h * 0.5f;
    const float hy = bcy < ccy - eps_y ? a.y - dp(16) : c.y + dp(16);
    dimension(dl, ImVec2(a.x, hy), ImVec2(c.x, hy), measure(b.mm_w, b.real_w));
    const bool left = bcx < ccx - eps_x;
    const float vx = left ? a.x - dp(14) : c.x + dp(14);
    dimension(dl, ImVec2(vx, a.y), ImVec2(vx, c.y), measure(b.mm_h, b.real_h), left ? -1 : 1);
}

// Physical monitors: thin outlines with their measures.
const Panel::StageBox* Panel::draw_stage_monitors(ImDrawList* dl, const StageTransform& tr,
                                                  const std::vector<StageBox>& boxes) {
    const StageBox* prim = nullptr;
    for (const auto& b : boxes) {
        if (b.glass) continue;
        if (!prim || b.primary) prim = &b;
        ImVec2 a, c;
        tr.screen_rect(b, a, c);
        dl->AddRectFilled(a, c, u32(palette_.surface), dp(3));
        dl->AddRect(a, c, u32(palette_.border, 1.6f), dp(3), 0, 1.0f);
        const float pad = dp(10);
        if (c.x - a.x > dp(70) && c.y - a.y > dp(40)) {
            label(dl, ImVec2(a.x + pad, a.y + pad), std::format("MONITOR {}{}", b.number, diagonal(b.mm_w, b.mm_h)),
                  u32(palette_.muted));
            if (b.primary && c.y - a.y > dp(64)) {
                label(dl, ImVec2(a.x + pad, c.y - pad - dp(11)), "PRINCIPAL", u32(palette_.muted, 0.7f));
            }
        } else {
            dl->AddText(fonts_.din, dp(12), ImVec2(a.x + dp(5), a.y + dp(4)), u32(palette_.muted),
                        std::to_string(b.number).c_str());
        }
        draw_stage_dimensions(dl, tr, b, a, c);
    }
    return prim;
}

void Panel::draw_stage_glass(ImDrawList* dl, const StageTransform& tr, const LiveStats& st, const Snap& s,
                             const StageBox& g, const StageBox& prim) {
    const bool glass_live = !g.phantom;
    const bool can_drag = glass_live && s.busy.empty() && s.displays.size() > 1;
    ImVec2 a, c, pa, pc;
    tr.screen_rect(g, a, c);
    tr.screen_rect(prim, pa, pc);
    const float gw = c.x - a.x, gh = c.y - a.y;

    ImGui::SetCursorScreenPos(a);
    ImGui::InvisibleButton("##glass", ImVec2(std::max(1.0f, gw), std::max(1.0f, gh)));
    const bool hovered = ImGui::IsItemHovered();
    const bool dragging = can_drag && ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, dp(3));
    if (can_drag && (hovered || dragging)) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);

    // While dragging, the glass follows the mouse (kept inside the stage) and the slot it
    // would snap to is drawn dashed; the stage itself re-fits to that arrangement.
    ImVec2 da = a, dc = c;
    if (dragging) {
        const ImVec2 m = ImGui::GetMousePos();
        const float pcx = (pa.x + pc.x) * 0.5f, pcy = (pa.y + pc.y) * 0.5f;
        const float dx = (m.x - pcx) / std::max(1.0f, (pc.x - pa.x) * 0.5f);
        const float dy = (m.y - pcy) / std::max(1.0f, (pc.y - pa.y) * 0.5f);
        drag_target_ = std::abs(dx) >= std::abs(dy) ? (dx >= 0 ? DisplayPosition::Right : DisplayPosition::Left)
                                                    : (dy >= 0 ? DisplayPosition::Bottom : DisplayPosition::Top);
        const float in = dp(14);
        const float cx =
            std::clamp(m.x, tr.p0.x + in + gw * 0.5f, std::max(tr.p0.x + in + gw * 0.5f, tr.p1.x - in - gw * 0.5f));
        const float top_in = dp(30); // keep the stage title visible
        const float cy = std::clamp(m.y, tr.p0.y + top_in + gh * 0.5f,
                                    std::max(tr.p0.y + top_in + gh * 0.5f, tr.p1.y - in - gh * 0.5f));
        da = ImVec2(cx - gw * 0.5f, cy - gh * 0.5f);
        dc = ImVec2(cx + gw * 0.5f, cy + gh * 0.5f);
        dashed_rect(dl, a, c, u32(palette_.accent, 0.85f), dp(5), dp(1.2f));
    }
    if (ImGui::IsItemDeactivated() && drag_target_) {
        const DisplayPosition target = *drag_target_;
        drag_target_.reset();
        // Start the settle animation from where the glass was dropped.
        const ImVec2 m = ImGui::GetMousePos();
        anim_["glass"] =
            ImVec4((m.x - gw * 0.5f - tr.ox) / tr.scale + tr.minx, (m.y - gh * 0.5f - tr.oy) / tr.scale + tr.miny, g.w, g.h);
        if (can_drag && target != s.vdd.position) {
            pending_pos_ = target;
            pending_until_ = Clock::now() + std::chrono::seconds(6);
            const std::wstring dev = s.vdd.device;
            static constexpr std::array<const char*, 4> kNames = {"derecha", "izquierda", "arriba", "abajo"};
            const char* name = kNames[static_cast<int>(target)];
            post_task("Moviendo la tablet", [this, dev, target, name] {
                std::string err;
                const bool ok = set_display_position(dev, target, err);
                sh_.set_notice(ok ? std::format("Tablet movida: {} del monitor principal.", name) : err, !ok);
            });
        }
    }

    if (glass_live) {
        draw_glass(dl, da, dc, st.state == LiveStats::State::Streaming, "SIDEGLASS" + diagonal(g.mm_w, g.mm_h));
        if (!dragging) draw_stage_dimensions(dl, tr, g, a, c);
    } else {
        dashed_rect(dl, a, c, u32(s.vdd.driver_present ? palette_.muted : palette_.warn, 0.9f), dp(5), dp(1.2f));
        const char* l1 = s.vdd.driver_present ? "SIN TABLET" : "SIN MONITOR VIRTUAL";
        const float l1w = label_w(l1);
        label(dl, ImVec2((a.x + c.x - l1w) * 0.5f, (a.y + c.y) * 0.5f - dp(6)), l1,
              u32(s.vdd.driver_present ? palette_.muted : palette_.warn));
        if (s.vdd.driver_present && waits_off()) {
            const char* l2 = "SE PRENDE SOLA";
            const float l2w = label_w(l2);
            if (l2w + dp(16) < c.x - a.x) {
                label(dl, ImVec2((a.x + c.x - l2w) * 0.5f, (a.y + c.y) * 0.5f + dp(10)), l2, u32(palette_.muted, 0.8f));
            }
        }
    }
}

// Bottom line of the stage: which tablet, and a fix-it action when the glass is off.
void Panel::draw_stage_footer(ImDrawList* dl, ImVec2 p0, ImVec2 p1, const LiveStats& st, const Snap& s,
                              bool glass_live) {
    const float by = p1.y - dp(28);
    const AdbDevice* usb = s.usb();
    std::string dev_text;
    ImVec4 dev_col = palette_.muted;
    if (st.state == LiveStats::State::Streaming) {
        dev_text = st.udp ? std::format("WI-FI · {}", st.client_ip)
                          : (usb && !usb->model.empty() ? upper_ascii(usb->model) + " · USB" : std::string("USB"));
        dev_text += std::format(" · {}×{}", st.width, st.height);
        dev_col = palette_.ok;
    } else if (usb) {
        dev_text = (usb->model.empty() ? std::string("TABLET") : upper_ascii(usb->model)) + " · USB LISTO";
        dev_col = palette_.text;
    } else {
        dev_text = "SIN TABLET · CONECTÁ EL CABLE O ABRÍ LA APP EN WI-FI";
    }
    dl->AddCircleFilled(ImVec2(p0.x + dp(30), by + dp(5.5f)), dp(3), u32(dev_col));
    label(dl, ImVec2(p0.x + dp(40), by), dev_text, u32(dev_col));

    if (!glass_live && s.vdd.driver_present && !waits_off()) {
        const char* bl = "EXTENDER ESCRITORIO";
        const float bw = label_w(bl) + dp(24);
        const ImVec2 q0(p1.x - dp(26) - bw, by - dp(8));
        const ImVec2 q1(p1.x - dp(26), by + dp(19));
        ImGui::SetCursorScreenPos(q0);
        ImGui::BeginDisabled(!s.busy.empty());
        if (ImGui::InvisibleButton("##extend", ImVec2(q1.x - q0.x, q1.y - q0.y))) {
            post_task("Extendiendo el escritorio", [this] {
                std::string err;
                const bool ok = extend_displays(err);
                sh_.set_notice(ok ? "Escritorio extendido: la tablet ya es un monitor." : err, !ok);
            });
        }
        const bool hv = ImGui::IsItemHovered();
        ImGui::EndDisabled();
        dl->AddRectFilled(q0, q1, u32(palette_.accent, hv ? 0.22f : 0.12f), dp(4));
        dl->AddRect(q0, q1, u32(palette_.accent, 0.8f), dp(4), 0, 1.0f);
        label(dl, ImVec2(q0.x + dp(12), q0.y + dp(8)), bl, u32(palette_.accent));
    }
}

void Panel::draw_stage(const LiveStats& st, const Snap& s, float w, float h) {
    auto* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + w, p0.y + h);
    const bool glass_live =
        std::any_of(s.displays.begin(), s.displays.end(), [](const DisplayInfo& d) { return d.is_virtual; });
    const bool can_drag = glass_live && s.busy.empty() && s.displays.size() > 1;
    draw_stage_chrome(dl, p0, p1, can_drag);

    // Layout: the real arrangement, or where the tablet is being dragged / was just dropped.
    if (pending_pos_ && (s.vdd.position == *pending_pos_ || Clock::now() > pending_until_)) pending_pos_.reset();
    const std::optional<DisplayPosition> layout_pos = drag_target_ ? drag_target_ : pending_pos_;
    std::vector<StageBox> boxes = target_layout(s, glass_live ? layout_pos : std::nullopt);
    if (boxes.empty()) {
        const char* msg = "Buscando pantallas...";
        const ImVec2 ts = ImGui::CalcTextSize(msg);
        dl->AddText(ImVec2(p0.x + (w - ts.x) * 0.5f, p0.y + (h - ts.y) * 0.5f), u32(palette_.muted), msg);
        ImGui::Dummy(ImVec2(w, h));
        return;
    }
    animate(boxes);

    StageTransform tr{};
    tr.p0 = p0;
    tr.p1 = p1;
    tr.minx = FLT_MAX;
    tr.miny = FLT_MAX;
    tr.maxx = -FLT_MAX;
    tr.maxy = -FLT_MAX;
    for (const auto& b : boxes) {
        tr.minx = std::min(tr.minx, b.x);
        tr.miny = std::min(tr.miny, b.y);
        tr.maxx = std::max(tr.maxx, b.x + b.w);
        tr.maxy = std::max(tr.maxy, b.y + b.h);
    }
    layout_aspect_ = (tr.maxy - tr.miny) / std::max(1.0f, tr.maxx - tr.minx);
    const float ax0 = p0.x + dp(80), ax1 = p1.x - dp(80);
    const float ay0 = p0.y + dp(58), ay1 = p1.y - dp(64);
    tr.scale = std::min((ax1 - ax0) / std::max(1.0f, tr.maxx - tr.minx), (ay1 - ay0) / std::max(1.0f, tr.maxy - tr.miny));
    tr.ox = ax0 + ((ax1 - ax0) - (tr.maxx - tr.minx) * tr.scale) * 0.5f;
    tr.oy = ay0 + ((ay1 - ay0) - (tr.maxy - tr.miny) * tr.scale) * 0.5f;
    tr.gap = dp(2.5f);

    const StageBox* prim = draw_stage_monitors(dl, tr, boxes);
    const StageBox* g = nullptr;
    for (const auto& b : boxes) {
        if (b.glass) g = &b;
    }
    if (g && prim) draw_stage_glass(dl, tr, st, s, *g, *prim);
    draw_stage_footer(dl, p0, p1, st, s, glass_live);

    ImGui::SetCursorScreenPos(p0);
    ImGui::Dummy(ImVec2(w, h));
}

// --- Telemetry: readouts, host latency bar and fps trace --------------------------------
void Panel::draw_telemetry_readouts(ImDrawList* dl, ImVec2 p, float w, const LiveStats& st, bool live) {
    struct Readout {
        const char* lbl;
        std::string value;
        const char* unit;
    };
    const std::array<Readout, 4> rs = {{
        {"CUADROS", live ? std::format("{:.0f}", st.fps) : "—", "fps"},
        {"DATOS", live ? std::format("{:.1f}", st.mbps) : "—", "Mbps"},
        {"CODIFICACIÓN", live ? std::format("{:.1f}", st.enc_ms) : "—", "ms"},
        {"CAPTURA A ENVÍO", live ? std::format("{:.1f}", st.latency_ms) : "—", "ms"},
    }};
    const float col_w = w / 4.0f;
    const float vfs = dp(30);
    for (int i = 0; i < 4; ++i) {
        const float x = p.x + i * col_w + (i > 0 ? dp(14) : 0.0f);
        if (i > 0) {
            dl->AddLine(ImVec2(p.x + i * col_w, p.y + dp(2)), ImVec2(p.x + i * col_w, p.y + dp(52)),
                        u32(palette_.border));
        }
        label(dl, ImVec2(x, p.y), rs[i].lbl, u32(palette_.muted));
        const ImU32 vc = u32(live ? palette_.text : palette_.muted);
        dl->AddText(fonts_.din, vfs, ImVec2(x, p.y + dp(16)), vc, rs[i].value.c_str());
        const float vw = text_w(fonts_.din, vfs, rs[i].value);
        dl->AddText(fonts_.din, dp(12.5f), ImVec2(x + vw + dp(5), p.y + dp(16) + vfs - dp(17)), u32(palette_.muted),
                    rs[i].unit);
    }
}

// Latency against the time budget of one frame.
float Panel::draw_telemetry_latency(ImDrawList* dl, ImVec2 p, float w, const LiveStats& st, bool live) {
    const float budget = 1000.0f / static_cast<float>(std::max(30, settings_.fps));
    const float enc = live ? static_cast<float>(st.enc_ms) : 0.0f;
    const float rest = live ? std::max(0.0f, static_cast<float>(st.latency_ms) - enc) : 0.0f;
    label(dl, p, "LATENCIA EN LA PC", u32(palette_.muted));
    const std::string right = live ? std::format("{:.1f} ms DE {:.1f} ms POR CUADRO", enc + rest, budget)
                                   : std::format("PRESUPUESTO {:.1f} ms POR CUADRO", budget);
    label(dl, ImVec2(p.x + w - label_w(right), p.y), right, u32(palette_.muted));
    const float bar_y = p.y + dp(18), bar_h = dp(6);
    dl->AddRectFilled(ImVec2(p.x, bar_y), ImVec2(p.x + w, bar_y + bar_h), u32(palette_.surface_hi), dp(1));
    const float k = w / budget;
    const float enc_w = std::min(w, enc * k);
    const float rest_w = std::min(w - enc_w, rest * k);
    const bool over = enc + rest > budget;
    if (enc_w > 0) {
        dl->AddRectFilled(ImVec2(p.x, bar_y), ImVec2(p.x + enc_w, bar_y + bar_h),
                          u32(over ? palette_.warn : palette_.accent), dp(1));
    }
    if (rest_w > 0) {
        dl->AddRectFilled(ImVec2(p.x + enc_w, bar_y), ImVec2(p.x + enc_w + rest_w, bar_y + bar_h),
                          u32(palette_.text, 0.45f));
    }
    for (int ms = 1; ms < static_cast<int>(budget); ++ms) {
        const float tx = p.x + ms * k;
        const float th = (ms % 5 == 0) ? dp(5) : dp(3);
        dl->AddLine(ImVec2(tx, bar_y + bar_h + dp(2)), ImVec2(tx, bar_y + bar_h + dp(2) + th),
                    u32(palette_.border, 1.4f));
    }
    const float ly = bar_y + bar_h + dp(12);
    float lx = p.x;
    dl->AddRectFilled(ImVec2(lx, ly + dp(4)), ImVec2(lx + dp(8), ly + dp(10)), u32(palette_.accent), dp(1));
    lx += dp(14);
    lx += label(dl, ImVec2(lx, ly), live ? std::format("CODIFICACIÓN {:.1f} ms", enc) : std::string("CODIFICACIÓN"),
                u32(palette_.muted)) +
          dp(18);
    dl->AddRectFilled(ImVec2(lx, ly + dp(4)), ImVec2(lx + dp(8), ly + dp(10)), u32(palette_.text, 0.45f), dp(1));
    lx += dp(14);
    label(dl, ImVec2(lx, ly), live ? std::format("CAPTURA Y ENVÍO {:.1f} ms", rest) : std::string("CAPTURA Y ENVÍO"),
          u32(palette_.muted));
    return ly + dp(26);
}

// FPS trace with the target line.
float Panel::draw_telemetry_fps_trace(ImDrawList* dl, ImVec2 p, float w) {
    const float gh = dp(42);
    const float top = static_cast<float>(std::max(30, settings_.fps)) * 1.15f;
    const float target_y = p.y + gh - (settings_.fps / top) * gh;
    dashed_line(dl, ImVec2(p.x, target_y), ImVec2(p.x + w - dp(34), target_y), u32(palette_.border, 1.5f), dp(3), 1.0f);
    dl->AddText(fonts_.din, dp(11), ImVec2(p.x + w - dp(28), target_y - dp(7)), u32(palette_.muted),
                std::format("{} fps", settings_.fps).c_str());
    dl->AddLine(ImVec2(p.x, p.y + gh), ImVec2(p.x + w, p.y + gh), u32(palette_.border));
    if (hist_count_ > 1) {
        std::array<ImVec2, kHist> pts{};
        const int count = hist_count_;
        const float pw = w - dp(34);
        for (int i = 0; i < count; ++i) {
            const int idx = (hist_pos_ - count + i + kHist) % kHist;
            const float v = std::min(fps_hist_[idx], top);
            pts[i] =
                ImVec2(p.x + pw * (kHist - count + i) / static_cast<float>(kHist - 1), p.y + gh - (v / top) * gh);
        }
        dl->AddPolyline(pts.data(), count, u32(palette_.accent), dp(1.5f));
        dl->AddCircleFilled(pts[count - 1], dp(2.5f), u32(palette_.accent));
    }
    return p.y + gh + dp(8);
}

void Panel::draw_telemetry_detail(const LiveStats& st, const Snap& s) {
    std::string detail;
    if (st.state == LiveStats::State::Stopped) {
        detail =
            "Tocá INICIAR. Por USB la app se abre sola en la tablet; por Wi-Fi abrí SideGlass en la tablet y elegí esta PC.";
    } else if (st.state == LiveStats::State::Waiting) {
        detail = "Esperando que la tablet se conecte por USB o Wi-Fi.";
        if (s.vdd.driver_present && !s.vdd.active && waits_off()) {
            detail += " El monitor virtual se prende en ese momento.";
        } else if (settings_.display_id.empty() &&
                   std::none_of(s.displays.begin(), s.displays.end(),
                                [](const DisplayInfo& d) { return d.is_virtual; })) {
            detail += " No hay monitor virtual: no se transmite ninguna pantalla hasta que lo configures o "
                      "elijas una en «Pantalla a capturar».";
        } else if (!st.display.empty()) {
            detail += " Pantalla a transmitir: " + st.display + ".";
        }
    } else {
        detail = std::format("{} · {}×{} · {} · {}", st.client_ip, st.width, st.height,
                             st.udp ? "Wi-Fi (UDP)" : "USB (TCP)", st.encoder);
        if (st.udp) {
            detail +=
                std::format(" · bitrate {:.1f} Mbps · cola de red {} ms", st.target_bps / 1e6, st.net_queue_ms);
        }
    }
    dim_text(detail);
}

void Panel::draw_telemetry(const LiveStats& st, const Snap& s) {
    auto* dl = ImGui::GetWindowDrawList();
    const bool live = st.state == LiveStats::State::Streaming;
    const float w = ImGui::GetContentRegionAvail().x;
    ImVec2 p = ImGui::GetCursorScreenPos();

    draw_telemetry_readouts(dl, p, w, st, live);
    p.y += dp(66);
    p.y = draw_telemetry_latency(dl, p, w, st, live);
    p.y = draw_telemetry_fps_trace(dl, p, w);

    ImGui::SetCursorScreenPos(p);
    draw_telemetry_detail(st, s);
}

} // namespace twinscreen::gui_internal
