#include "qol/xbox_qol.h"
#include "render/ui_layout.h"
#include "render/ui_text.h"
#include "xbox/career_state.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace host = sgt::host;

void XboxQol::observe_parts_shop_preview(Cpu& c)
{
    auto read_f32 = [&](uint32_t addr) -> float
    {
        const uint32_t bits = c.rd32(addr);
        float v = 0.f;
        std::memcpy(&v, &bits, 4);
        return v;
    };

    if (c.eip == 0x4bab0u)
    {
        parts_preview_slot = c.rd32(c.r[4] + 4u);
        parts_preview_cat = c.rd32(c.r[4] + 8u);
        parts_preview_tier = c.rd32(c.r[4] + 12u);
        return;
    }

    if (c.rd32(0x51fc60u) >= 3u)
    {
        return;
    }

    const uint32_t cat = parts_preview_cat;
    const uint32_t tier = parts_preview_tier;
    if (cat == 6u || cat == 7u || cat > 17u)
    {
        std::lock_guard guard(lock);
        overlay.parts_preview.visible = false;
        return;
    }

    const uint64_t now = SDL_GetTicks();
    XboxQolPartsPreview p{};
    p.visible = true;
    p.category = cat;
    p.preview_tier = tier;

    const float hp_unit_scale = read_f32(0x2b2790u);
    p.is_ps_unit = (hp_unit_scale > 0.995f);
    const float kg_base = read_f32(0x2a26c0u);
    auto calc_hp = [&](uint32_t car) -> int
    {
        const float raw = float(int16_t(c.rd16(car + 4u))) * read_f32(car + 0x124u) * read_f32(car + 0x120u) * hp_unit_scale;
        return int(std::lround(raw));
    };
    auto calc_kg = [&](uint32_t car) -> int
    {
        const float raw = (read_f32(car + 0x64u) - kg_base) * 2.f + kg_base;
        return int(std::lround(raw));
    };
    auto fmt_pct = [](float delta_ratio) -> std::string
    {
        const int pct = int(std::lround(delta_ratio * 100.f));
        if (pct > 0) return "+" + std::to_string(pct) + "%";
        return std::to_string(pct) + "%";
    };

    if (c.eip == 0x4bb98u)
    {
        const uint32_t cur_car = c.r[5]; // ebp: untouched backup copy
        const uint32_t new_car = c.r[3]; // ebx: preview car with part applied
        if (!cur_car || !new_car)
        {
            return;
        }
        p.current_hp = calc_hp(cur_car);
        p.preview_hp = calc_hp(new_car);
        p.current_kg = calc_kg(cur_car);
        p.preview_kg = calc_kg(new_car);

        const float cur_scale = read_f32(cur_car + 0x124u);
        const float new_scale = read_f32(new_car + 0x124u);
        for (size_t k = 0; k < 20u; ++k)
        {
            p.current_curve[k] = read_f32(cur_car + 0x7cu + uint32_t(k) * 4u) * cur_scale;
            p.preview_curve[k] = read_f32(new_car + 0x7cu + uint32_t(k) * 4u) * new_scale;
        }

        const bool is_engine = (cat == 0u || cat == 1u || cat == 3u || cat == 4u || cat == 5u || cat == 11u || cat == 12u);
        if (is_engine)
        {
            p.has_dyno = true;
            float cur_mid = 0.f, new_mid = 0.f, cur_top = 0.f, new_top = 0.f;
            for (size_t k = 6u; k <= 12u; ++k)
            {
                cur_mid += p.current_curve[k];
                new_mid += p.preview_curve[k];
            }
            for (size_t k = 14u; k <= 19u; ++k)
            {
                cur_top += p.current_curve[k];
                new_top += p.preview_curve[k];
            }
            p.mid_pct = cur_mid > 1e-4f ? int(std::lround(((new_mid - cur_mid) / cur_mid) * 100.f)) : 0;
            p.top_pct = cur_top > 1e-4f ? int(std::lround(((new_top - cur_top) / cur_top) * 100.f)) : 0;

            if (cat == 12u)
            {
                p.current_tier = c.rd8(cur_car + 0x230u);
                p.header = "TURBINE DYNO";
                if (tier == 2u || tier == 3u) { p.summary = "Stage 1 (1.30x): balanced boost"; }
                else if (tier == 4u || tier == 5u) { p.summary = "Stage 2 (1.40x): mid-high boost"; }
                else if (tier == 6u || tier == 7u) { p.summary = "Stage 3 (1.70x): max peak HP"; }
                else if (tier == 8u || tier == 9u) { p.summary = "GT Spec (1.42x): midrange peak"; }
                else if (tier == 10u || tier == 11u) { p.summary = "Works Spec (1.42x): high-RPM pull"; }
                else { p.summary = "Stock turbine response"; }
                if ((tier == 8u || tier == 9u || tier == 10u || tier == 11u) && (p.current_tier == 6u || p.current_tier == 7u))
                {
                    p.sub_note = "Lower peak than Stage 3 (1.70x)";
                }
                else if (tier == 10u || tier == 11u)
                {
                    p.sub_note = "Holds power flatter to redline";
                }
                else if (tier == 8u || tier == 9u)
                {
                    p.sub_note = "Earlier spool than Works Spec";
                }
            }
            else if (cat == 3u)
            {
                p.current_tier = c.rd8(cur_car + 0x234u);
                p.header = "TUNED ROM DYNO";
                if (tier == 1u) { p.summary = "Stage 1: +5% across rev range"; }
                else if (tier == 2u) { p.summary = "GT Spec: +8% across rev range"; }
                else if (tier == 3u) { p.summary = "Works Spec: +12% max ECU remap"; }
                else { p.summary = "Factory ECU fuel/ignition map"; }
            }
            else if (cat == 4u)
            {
                p.current_tier = c.rd8(cur_car + 0x237u);
                p.header = "NA TUNE DYNO";
                if (tier == 1u) { p.summary = "Stage 1: +10% NA torque curve"; }
                else if (tier == 2u) { p.summary = "Stage 2: +15% NA torque curve"; }
                else if (tier == 3u) { p.summary = "Stage 3: +25% high-rev NA peak"; }
                else { p.summary = "Stock naturally aspirated tune"; }
            }
            else if (cat == 0u)
            {
                p.current_tier = c.rd8(cur_car + 0x232u);
                p.header = "MUFFLER / INTAKE DYNO";
                p.summary = "Higher airflow cuts backpressure";
            }
            else if (cat == 1u)
            {
                p.current_tier = c.rd8(cur_car + 0x236u);
                p.header = "PORT POLISH DYNO";
                p.summary = "+7% head flow across rev range";
            }
            else if (cat == 5u)
            {
                p.current_tier = c.rd8(cur_car + 0x231u);
                p.header = "TURBO KIT DYNO";
                p.summary = "+15% forced-induction conversion";
            }
            else if (cat == 11u)
            {
                p.current_tier = c.rd8(cur_car + 0x233u);
                p.header = "INTERCOOLER DYNO";
                p.summary = "Cooler charge air boosts power";
            }
            if (p.current_tier == tier && p.sub_note.empty())
            {
                p.sub_note = "Currently installed";
            }
        }
        else if (cat == 10u)
        {
            // Tires (0x2a6d90: pairs of grip, stability up to 0.66)
            p.current_tier = c.rd8(cur_car + 0x22cu);
            const uint32_t ct = (std::min)(p.current_tier, 6u);
            const uint32_t nt = (std::min)(tier, 6u);
            const float cg = read_f32(0x2a6d90u + ct * 8u);
            const float cs = read_f32(0x2a6d94u + ct * 8u);
            const float ng = read_f32(0x2a6d90u + nt * 8u);
            const float ns = read_f32(0x2a6d94u + nt * 8u);
            p.header = "TIRES SPEC";
            p.bar_count = 2;
            p.bars[0] = {"GRIP", cg / 0.66f, ng / 0.66f, std::to_string(int(std::lround(ng * 100.f / 0.66f))) + "%", ng > cg + 0.005f ? 1 : (ng < cg - 0.005f ? -1 : 0)};
            p.bars[1] = {"STABILITY", cs / 0.66f, ns / 0.66f, std::to_string(int(std::lround(ns * 100.f / 0.66f))) + "%", ns > cs + 0.005f ? 1 : (ns < cs - 0.005f ? -1 : 0)};
            if (nt == 5u) { p.summary = "GT Spec: softer grip, stable"; }
            else if (nt == 6u) { p.summary = "Works Spec: highest peak grip"; }
            else if (nt == 4u) { p.summary = "Racing: high grip & cornering"; }
            else if (nt == 3u) { p.summary = "Semi-Racing: balanced grip"; }
            else if (nt == 2u) { p.summary = "Sport: mild street grip boost"; }
            else { p.summary = "Standard street compound"; }
            if (p.current_tier == tier) { p.sub_note = "Currently installed"; }
        }
        else if (cat == 9u)
        {
            // Brakes (0x2a6dc8: stopping power up to 1.15)
            p.current_tier = c.rd8(cur_car + 0x22eu);
            const uint32_t ct = (std::min)(p.current_tier, 6u);
            const uint32_t nt = (std::min)(tier, 6u);
            const float cb = read_f32(0x2a6dc8u + ct * 4u);
            const float nb = read_f32(0x2a6dc8u + nt * 4u);
            p.header = "BRAKES SPEC";
            p.bar_count = 1;
            p.bars[0] = {"BRAKING", cb / 1.15f, nb / 1.15f, std::to_string(int(std::lround(nb * 100.f / 1.15f))) + "%", nb > cb + 0.005f ? 1 : (nb < cb - 0.005f ? -1 : 0)};
            if (nt == 5u) { p.summary = "GT Spec: progressive modulation"; }
            else if (nt == 6u) { p.summary = "Works Spec: max stopping power"; }
            else if (nt == 4u) { p.summary = "Racing: strong late-braking"; }
            else if (nt == 3u) { p.summary = "Semi-Racing: crisp bite"; }
            else if (nt == 2u) { p.summary = "Sport: upgraded pads & rotors"; }
            else { p.summary = "Stock calipers & rotors"; }
            if (p.current_tier == tier) { p.sub_note = "Currently installed"; }
        }
        else if (cat == 2u)
        {
            // Weight Reduction
            p.current_tier = c.rd8(cur_car + 0x235u);
            const int dkg = p.preview_kg - p.current_kg;
            p.header = "WEIGHT REDUCTION";
            p.bar_count = 1;
            const float cur_n = std::clamp(float(p.current_tier) / 4.f, 0.f, 1.f);
            const float new_n = std::clamp(float(tier) / 4.f, 0.f, 1.f);
            p.bars[0] = {"LIGHTNESS", cur_n, new_n, (dkg <= 0 ? std::to_string(dkg) : "+" + std::to_string(dkg)) + " kg", dkg < 0 ? 1 : (dkg > 0 ? -1 : 0)};
            p.summary = "Lighter chassis + lower CG";
            if (p.current_tier == tier) { p.sub_note = "Currently installed"; }
        }
        else if (cat == 13u)
        {
            // LSD (0x2a6ed8: accel, decel lock)
            p.current_tier = c.rd8(cur_car + 0x23au);
            const uint32_t ct = (std::min)(p.current_tier, 4u);
            const uint32_t nt = (std::min)(tier, 4u);
            const float ca = read_f32(0x2a6ed8u + ct * 8u);
            const float cd = read_f32(0x2a6edcu + ct * 8u);
            const float na = read_f32(0x2a6ed8u + nt * 8u);
            const float nd = read_f32(0x2a6edcu + nt * 8u);
            p.header = "LSD SPEC";
            p.bar_count = 2;
            p.bars[0] = {"DECEL LOCK", ca, na, std::to_string(int(std::lround(na * 100.f))) + "%", na != ca ? 1 : 0};
            p.bars[1] = {"ACCEL LOCK", cd, nd, std::to_string(int(std::lround(nd * 100.f))) + "%", nd > cd + 0.005f ? 1 : (nd < cd - 0.005f ? -1 : 0)};
            p.summary = "Controls corner-exit wheelspin";
            if (p.current_tier == tier) { p.sub_note = "Currently installed"; }
        }
        else if (cat == 14u)
        {
            // Stabilizer (0x2a6f00: 1.0, 1.15, 1.35)
            p.current_tier = c.rd8(cur_car + 0x23bu);
            const uint32_t ct = (std::min)(p.current_tier, 2u);
            const uint32_t nt = (std::min)(tier, 2u);
            const float cs = read_f32(0x2a6f00u + ct * 4u);
            const float ns = read_f32(0x2a6f00u + nt * 4u);
            p.header = "STABILIZER SPEC";
            p.bar_count = 1;
            p.bars[0] = {"ANTI-ROLL", (cs - 1.f) / 0.35f, (ns - 1.f) / 0.35f, fmt_pct(ns - 1.f), ns > cs + 0.005f ? 1 : (ns < cs - 0.005f ? -1 : 0)};
            p.summary = "Cuts body roll in quick corners";
            if (p.current_tier == tier) { p.sub_note = "Currently installed"; }
        }
        else if (cat == 15u)
        {
            // Flywheel (0x2a6f0c: inertia 1.0/0.89/0.75, mass 0/-2/-4)
            p.current_tier = c.rd8(cur_car + 0x23cu);
            const uint32_t ct = (std::min)(p.current_tier, 2u);
            const uint32_t nt = (std::min)(tier, 2u);
            const float ci = read_f32(0x2a6f0cu + ct * 8u);
            const float ni = read_f32(0x2a6f0cu + nt * 8u);
            const float nm = read_f32(0x2a6f10u + nt * 8u);
            p.header = "FLYWHEEL SPEC";
            p.bar_count = 1;
            p.bars[0] = {"RESPONSE", (1.f - ci) / 0.25f, (1.f - ni) / 0.25f, fmt_pct(1.f - ni), ni < ci - 0.005f ? 1 : (ni > ci + 0.005f ? -1 : 0)};
            p.summary = "Faster rev pickup (" + std::to_string(int(std::lround(nm))) + " kg)";
            if (p.current_tier == tier) { p.sub_note = "Currently installed"; }
        }
        else
        {
            p.visible = false;
        }
    }
    else if (c.eip == 0x4bbcdu)
    {
        // Categories 8 (Suspension), 16 (Transmission), 17 (Overhaul)
        const uint32_t car = 0x4e448cu + parts_preview_slot * 0x2a0u;
        if (cat == 8u)
        {
            p.current_tier = c.rd8(car + 0x22du);
            const uint32_t ct = (std::min)(p.current_tier, 7u);
            const uint32_t nt = (std::min)(tier, 7u);
            const float cs_f = read_f32(0x2a6cb0u + ct * 0x1cu);
            const float cs_r = read_f32(0x2a6cb0u + ct * 0x1cu + 8u);
            const float cd_c = read_f32(0x2a6cb0u + ct * 0x1cu + 16u);
            const float ns_f = read_f32(0x2a6cb0u + nt * 0x1cu);
            const float ns_r = read_f32(0x2a6cb0u + nt * 0x1cu + 8u);
            const float nd_n = read_f32(0x2a6cb0u + nt * 0x1cu + 16u);
            const int drop_cm = int(std::lround(-read_f32(0x2a6cb0u + nt * 0x1cu + 24u) * 100.f));
            const float c_avg = 0.5f * (cs_f + cs_r);
            const float n_avg = 0.5f * (ns_f + ns_r);
            p.header = "SUSPENSION SPEC";
            p.bar_count = 2;
            p.bars[0] = {"STIFFNESS", (c_avg - 1.f) / 3.3f, (n_avg - 1.f) / 3.3f, std::to_string(int(std::lround(n_avg * 10.f)) / 10) + "." + std::to_string(int(std::lround(n_avg * 10.f)) % 10) + "x", n_avg > c_avg + 0.05f ? 1 : (n_avg < c_avg - 0.05f ? -1 : 0)};
            p.bars[1] = {"DAMPING", (cd_c - 1.f) / 0.11f, (nd_n - 1.f) / 0.11f, "-" + std::to_string(drop_cm) + " cm", nd_n > cd_c + 0.005f ? 1 : (nd_n < cd_c - 0.005f ? -1 : 0)};
            if (nt == 6u) { p.summary = "GT Spec: softer rear-biased"; }
            else if (nt == 7u) { p.summary = "Works Spec: stiffest track spec"; }
            else if (nt == 5u) { p.summary = "Circuit Spec: front-biased firm"; }
            else if (nt == 4u) { p.summary = "Racing: stiff balanced setup"; }
            else if (nt == 3u) { p.summary = "Semi-Racing: sporty damper kit"; }
            else if (nt == 2u) { p.summary = "Sport: mild street lowering"; }
            else { p.summary = "Stock springs & ride height"; }
            if (p.current_tier == tier) { p.sub_note = "Currently installed"; }
        }
        else if (cat == 16u)
        {
            p.header = "TRANSMISSION SPEC";
            if (tier == 1u) { p.summary = "Long-Ratio: higher top speed"; }
            else if (tier == 2u) { p.summary = "Close-Ratio: quicker accel"; }
            else { p.summary = "Standard: balanced gear ratios"; }
        }
        else if (cat == 17u)
        {
            p.header = "OVERHAUL";
            p.summary = "Restores engine & chassis wear";
        }
        else
        {
            p.visible = false;
        }
    }

    std::lock_guard guard(lock);
    parts_preview_ms = now;
    overlay.parts_preview = std::move(p);
    refresh_overlay_locked(now);
}

void draw_parts_shop_overlay(SDL_Renderer* renderer, const XboxQolOverlay& ov, uint8_t ov_alpha)
{
    const auto& p = ov.parts_preview;
    if (!renderer || !p.visible || ov_alpha <= 2)
    {
        return;
    }

    const auto to_u16 = [](const std::string& s) -> std::u16string
    {
        std::u16string out;
        out.reserve(s.size());
        for (unsigned char ch : s)
        {
            out.push_back(char16_t(ch));
        }
        return out;
    };

    const float alpha = float(ov_alpha) / 255.0f;
    const auto alpha_u8 = [&](uint8_t a) -> uint8_t
    {
        return static_cast<uint8_t>((unsigned(a) * ov_alpha) / 255u);
    };

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    constexpr float anchor = 640.0f;
    constexpr float card_w = 232.0f;
    constexpr float card_x = 632.0f - card_w;
    const bool widescreen_clear = host::ui_point(renderer, {card_x, 0.0f}, anchor).x >= 446.0f;
    const bool compact = !widescreen_clear;

    const float card_y = compact ? 75.0f : 8.0f;
    float card_h = 84.0f;
    if (p.has_dyno)
    {
        card_h = compact ? 93.0f : (p.sub_note.empty() ? 142.0f : 156.0f);
    }
    else if (p.bar_count >= 2)
    {
        card_h = compact ? 93.0f : (p.sub_note.empty() ? 124.0f : 138.0f);
    }
    else if (p.bar_count == 1)
    {
        card_h = compact ? 82.0f : (p.sub_note.empty() ? 98.0f : 112.0f);
    }
    else
    {
        card_h = compact ? 64.0f : 74.0f;
    }

    // Tone accent color from primary delta
    int tone = 0;
    if (p.has_dyno)
    {
        const int dhp = p.preview_hp - p.current_hp;
        tone = dhp > 0 ? 1 : (dhp < 0 ? -1 : 0);
    }
    else if (p.bar_count > 0)
    {
        tone = p.bars[0].delta_sign;
    }
    const uint8_t acc_r = tone > 0 ? 74 : (tone < 0 ? 255 : 102);
    const uint8_t acc_g = tone > 0 ? 236 : (tone < 0 ? 184 : 216);
    const uint8_t acc_b = tone > 0 ? 138 : (tone < 0 ? 78 : 255);
    const unsigned acc_hex = tone > 0 ? 0x4aec8au : (tone < 0 ? 0xffb84eu : 0x66d8ffu);

    // Solid dark backdrop + native remastered glass panel + top accent line
    const SDL_FRect card{card_x, card_y, card_w, card_h};
    SDL_SetRenderDrawColor(renderer, 7, 11, 18, alpha_u8(216));
    host::render_ui_fill(renderer, &card, anchor);
    host::modern_panel(renderer, card, false, 0.95f * alpha, anchor);

    const SDL_FRect top_bar{card_x + 2.0f, card_y + 1.0f, card_w - 4.0f, 2.0f};
    SDL_SetRenderDrawColor(renderer, acc_r, acc_g, acc_b, alpha_u8(230));
    host::render_ui_fill(renderer, &top_bar, anchor);

    // Header row
    const float pad_x = 10.0f;
    const float inner_w = card_w - pad_x * 2.0f;
    const float header_size = compact ? 9.5f : 10.5f;
    host::modern_text(renderer, to_u16(p.header), card_x + pad_x, card_y + 6.0f, header_size, 0x80e6ffu, alpha, anchor);

    if (p.has_dyno)
    {
        const int dhp = p.preview_hp - p.current_hp;
        std::string badge;
        if (dhp == 0 && p.sub_note == "Currently installed")
        {
            badge = "INSTALLED";
        }
        else
        {
            badge = (dhp > 0 ? "+" : "") + std::to_string(dhp) + (p.is_ps_unit ? " PS" : " HP");
        }
        const std::u16string badge_u16 = to_u16(badge);
        const float bw = host::modern_text_width(renderer, badge_u16, header_size);
        host::modern_text(renderer, badge_u16, card_x + card_w - pad_x - bw, card_y + 6.0f, header_size, acc_hex, alpha, anchor);
    }
    else if (p.sub_note == "Currently installed")
    {
        const std::u16string badge_u16 = u"INSTALLED";
        const float bw = host::modern_text_width(renderer, badge_u16, 8.5f);
        host::modern_text(renderer, badge_u16, card_x + card_w - pad_x - bw, card_y + 7.5f, 8.5f, 0x66d8ffu, alpha, anchor);
    }

    const SDL_FRect divider{card_x + pad_x, card_y + 22.0f, inner_w, 1.0f};
    SDL_SetRenderDrawColor(renderer, 92, 134, 182, alpha_u8(95));
    host::render_ui_fill(renderer, &divider, anchor);

    if (p.has_dyno)
    {
        const int dhp = p.preview_hp - p.current_hp;
        const float gx = card_x + pad_x;
        const float gy = card_y + 26.0f;
        const float gw = inner_w;
        const float gh = compact ? 38.0f : 62.0f;

        const SDL_FRect plot{gx, gy, gw, gh};
        SDL_SetRenderDrawColor(renderer, 5, 9, 16, alpha_u8(232));
        host::render_ui_fill(renderer, &plot, anchor);
        const SDL_FRect plot_screen = host::ui_rect(renderer, plot, anchor);
        SDL_SetRenderDrawColor(renderer, 84, 126, 174, alpha_u8(155));
        SDL_RenderRect(renderer, &plot_screen);

        // Subtle RPM grid lines (25%, 50%, 75%) and horizontal mid-line
        SDL_SetRenderDrawColor(renderer, 46, 66, 94, alpha_u8(130));
        for (int g = 1; g <= 3; ++g)
        {
            const float lx = gx + gw * (float(g) * 0.25f);
            const SDL_FPoint p0 = host::ui_point(renderer, {lx, gy + 1.0f}, anchor);
            const SDL_FPoint p1 = host::ui_point(renderer, {lx, gy + gh - 1.0f}, anchor);
            SDL_RenderLine(renderer, p0.x, p0.y, p1.x, p1.y);
        }
        {
            const SDL_FPoint p0 = host::ui_point(renderer, {gx + 1.0f, gy + gh * 0.5f}, anchor);
            const SDL_FPoint p1 = host::ui_point(renderer, {gx + gw - 1.0f, gy + gh * 0.5f}, anchor);
            SDL_RenderLine(renderer, p0.x, p0.y, p1.x, p1.y);
        }

        float max_v = 1e-4f;
        float min_v = 1e30f;
        for (size_t k = 0; k < 20u; ++k)
        {
            max_v = (std::max)(max_v, (std::max)(p.current_curve[k], p.preview_curve[k]));
            min_v = (std::min)(min_v, (std::min)(p.current_curve[k], p.preview_curve[k]));
        }
        const float lo_v = (std::max)(0.0f, min_v * 0.85f);
        const float span = (std::max)(1e-4f, max_v * 1.10f - lo_v);

        const auto sample_y = [&](float val) -> float
        {
            const float norm = std::clamp((val - lo_v) / span, 0.0f, 1.0f);
            return gy + gh - 5.0f - norm * (gh - 12.0f);
        };
        const auto curve_pt = [&](float kf, float val) -> SDL_FPoint
        {
            const float lx = gx + 4.0f + (gw - 8.0f) * (kf / 19.0f);
            return host::ui_point(renderer, {lx, sample_y(val)}, anchor);
        };

        // Shaded gain/loss area between current and preview curves
        constexpr int k_fill_steps = 57;
        for (int s = 0; s <= k_fill_steps; ++s)
        {
            const float kf = 19.0f * (float(s) / float(k_fill_steps));
            const size_t i0 = (std::min)(size_t(kf), size_t(18));
            const float frac = kf - float(i0);
            const float cv = p.current_curve[i0] + (p.current_curve[i0 + 1u] - p.current_curve[i0]) * frac;
            const float nv = p.preview_curve[i0] + (p.preview_curve[i0 + 1u] - p.preview_curve[i0]) * frac;
            if (std::fabs(nv - cv) < span * 0.004f)
            {
                continue;
            }
            const SDL_FPoint cp = curve_pt(kf, cv);
            const SDL_FPoint np = curve_pt(kf, nv);
            if (nv > cv)
            {
                SDL_SetRenderDrawColor(renderer, 74, 236, 138, alpha_u8(54));
            }
            else
            {
                SDL_SetRenderDrawColor(renderer, 255, 176, 72, alpha_u8(60));
            }
            SDL_RenderLine(renderer, cp.x, cp.y, np.x, np.y);
        }

        // Current curve (cool slate)
        SDL_SetRenderDrawColor(renderer, 162, 184, 208, alpha_u8(215));
        for (size_t k = 0; k + 1u < 20u; ++k)
        {
            const SDL_FPoint a = curve_pt(float(k), p.current_curve[k]);
            const SDL_FPoint b = curve_pt(float(k + 1u), p.current_curve[k + 1u]);
            SDL_RenderLine(renderer, a.x, a.y, b.x, b.y);
        }

        // Preview curve (bold 2px)
        SDL_SetRenderDrawColor(renderer, acc_r, acc_g, acc_b, ov_alpha);
        for (size_t k = 0; k + 1u < 20u; ++k)
        {
            const SDL_FPoint a = curve_pt(float(k), p.preview_curve[k]);
            const SDL_FPoint b = curve_pt(float(k + 1u), p.preview_curve[k + 1u]);
            SDL_RenderLine(renderer, a.x, a.y, b.x, b.y);
            SDL_RenderLine(renderer, a.x, a.y - 1.0f, b.x, b.y - 1.0f);
        }

        // Crisp legend inside plot
        host::modern_text(renderer, u"CUR", gx + 5.0f, gy + 2.5f, 7.5f, 0xa2b8d0u, alpha, anchor);
        host::modern_text(renderer, u"NEW", gx + 28.0f, gy + 2.5f, 7.5f, acc_hex, alpha, anchor);
        if (!compact)
        {
            const std::u16string rpm_lbl = u"RPM";
            const float rw = host::modern_text_width(renderer, rpm_lbl, 7.0f);
            host::modern_text(renderer, rpm_lbl, gx + gw - rw - 4.0f, gy + gh - 10.0f, 7.0f, 0x6f88a6u, alpha, anchor);
        }

        // Mid / Top RPM band deltas
        const auto fmt_s = [](int v) -> std::string
        {
            return (v > 0 ? "+" : "") + std::to_string(v) + "%";
        };
        const auto pct_color = [](int v) -> unsigned
        {
            return v > 0 ? 0x56f098u : (v < 0 ? 0xffb84eu : 0x9cb4ceu);
        };
        const float band_y = gy + gh + 4.0f;
        const float band_sz = compact ? 8.0f : 9.0f;
        const std::u16string mid_lbl = u"MID ";
        const std::u16string mid_val = to_u16(fmt_s(p.mid_pct));
        const std::u16string top_lbl = u"   TOP ";
        const std::u16string top_val = to_u16(fmt_s(p.top_pct));
        float tx = gx;
        host::modern_text(renderer, mid_lbl, tx, band_y, band_sz, 0x9ab0c8u, alpha, anchor);
        tx += host::modern_text_width(renderer, mid_lbl, band_sz);
        host::modern_text(renderer, mid_val, tx, band_y, band_sz, pct_color(p.mid_pct), alpha, anchor);
        tx += host::modern_text_width(renderer, mid_val, band_sz);
        host::modern_text(renderer, top_lbl, tx, band_y, band_sz, 0x9ab0c8u, alpha, anchor);
        tx += host::modern_text_width(renderer, top_lbl, band_sz);
        host::modern_text(renderer, top_val, tx, band_y, band_sz, pct_color(p.top_pct), alpha, anchor);

        // Summary + optional sub-note
        const float sum_y = band_y + (compact ? 11.0f : 15.0f);
        host::modern_paragraph(renderer, to_u16(p.summary), gx, sum_y, inner_w, compact ? 8.0f : 9.0f, 0xf2f7ffu, alpha, anchor);
        if (!compact && !p.sub_note.empty())
        {
            const unsigned note_col = dhp < 0 ? 0xffcb6bu : 0x9ec0e2u;
            host::modern_paragraph(renderer, to_u16(p.sub_note), gx, sum_y + 16.0f, inner_w, 8.5f, note_col, alpha, anchor);
        }
        return;
    }

    // Chassis / Drivetrain stat bars
    float ry = card_y + 27.0f;
    const float row_step = compact ? 20.0f : 26.0f;
    for (int i = 0; i < p.bar_count; ++i)
    {
        const auto& b = p.bars[size_t(i)];
        const float lbl_sz = compact ? 8.0f : 8.5f;
        host::modern_text(renderer, to_u16(b.label), card_x + pad_x, ry, lbl_sz, 0xbcd0e6u, alpha, anchor);

        const std::u16string val_u16 = to_u16(b.value_text);
        const float vw = host::modern_text_width(renderer, val_u16, lbl_sz);
        const unsigned val_col = b.delta_sign > 0 ? 0x56f098u : (b.delta_sign < 0 ? 0xffb84eu : 0xe8f2ffu);
        host::modern_text(renderer, val_u16, card_x + card_w - pad_x - vw, ry, lbl_sz, val_col, alpha, anchor);

        const float bx = card_x + pad_x;
        const float by = ry + (compact ? 10.5f : 12.0f);
        const float bw = inner_w;
        const float bh = compact ? 5.5f : 7.0f;
        const SDL_FRect track{bx, by, bw, bh};
        SDL_SetRenderDrawColor(renderer, 12, 18, 28, alpha_u8(232));
        host::render_ui_fill(renderer, &track, anchor);
        const SDL_FRect track_screen = host::ui_rect(renderer, track, anchor);
        SDL_SetRenderDrawColor(renderer, 64, 92, 126, alpha_u8(135));
        SDL_RenderRect(renderer, &track_screen);

        const float cn = std::clamp(b.current_norm, 0.0f, 1.0f);
        const float nn = std::clamp(b.preview_norm, 0.0f, 1.0f);
        if (cn > 0.0f)
        {
            const SDL_FRect cur_fill{bx, by, bw * cn, bh};
            SDL_SetRenderDrawColor(renderer, 108, 132, 160, alpha_u8(150));
            host::render_ui_fill(renderer, &cur_fill, anchor);
        }
        if (nn > 0.0f)
        {
            const SDL_FRect new_fill{bx, by, bw * nn, bh};
            if (b.delta_sign > 0)
            {
                SDL_SetRenderDrawColor(renderer, 74, 236, 138, alpha_u8(215));
            }
            else if (b.delta_sign < 0)
            {
                SDL_SetRenderDrawColor(renderer, 255, 184, 78, alpha_u8(215));
            }
            else
            {
                SDL_SetRenderDrawColor(renderer, 102, 204, 255, alpha_u8(210));
            }
            host::render_ui_fill(renderer, &new_fill, anchor);
        }

        // Current installed level marker tick
        const SDL_FPoint tick_top = host::ui_point(renderer, {bx + bw * cn, by - 1.5f}, anchor);
        const SDL_FPoint tick_bot = host::ui_point(renderer, {bx + bw * cn, by + bh + 1.5f}, anchor);
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, ov_alpha);
        SDL_RenderLine(renderer, tick_top.x, tick_top.y, tick_bot.x, tick_bot.y);
        SDL_RenderLine(renderer, tick_top.x + 1.0f, tick_top.y, tick_bot.x + 1.0f, tick_bot.y);

        ry += row_step;
    }

    if (!p.summary.empty())
    {
        host::modern_paragraph(renderer, to_u16(p.summary), card_x + pad_x, ry + 2.0f, inner_w, compact ? 8.0f : 9.0f, 0xf2f7ffu, alpha, anchor);
        ry += 16.0f;
    }
    if (!compact && !p.sub_note.empty() && p.sub_note != "Currently installed")
    {
        host::modern_paragraph(renderer, to_u16(p.sub_note), card_x + pad_x, ry + 2.0f, inner_w, 8.5f, 0x9ec0e2u, alpha, anchor);
    }
}
