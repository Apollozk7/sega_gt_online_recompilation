#include "qol/factory_paints.h"
#include "qol/xbox_qol.h"
#include "render/ui_layout.h"
#include "render/ui_text.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

namespace sgt::host
{
namespace
{

constexpr uint32_t k_paint_table_va = 0x00406388u;
constexpr uint32_t k_paint_entry_stride = 0x1cu;
constexpr size_t k_paint_count = 813u;
constexpr size_t k_model_count = 175u;

#include "qol/factory_paints_data.inc"

struct ActiveModelPaint
{
    uint16_t pid_a = 0xffffu;
    uint16_t pid_b = 0xffffu;
    float blend_t = 1.0f;
};

std::mutex g_factory_paint_mutex;
bool g_original_captured = false;
int g_applied_mode = -1; // -1 unset, 0 original, 1 enhanced
std::array<uint8_t, k_paint_count * k_paint_entry_stride> g_original_table{};
std::array<ActiveModelPaint, k_model_count> g_active_model_paint{};

uint8_t clamp_u8(float v)
{
    const int iv = int(std::lround(std::clamp(v, 0.0f, 255.0f)));
    return static_cast<uint8_t>(std::clamp(iv, 0, 255));
}

void rgb_to_hsv(float r, float g, float b, float& h, float& s, float& v)
{
    const float mx = (std::max)({r, g, b});
    const float mn = (std::min)({r, g, b});
    const float d = mx - mn;
    v = mx;
    s = (mx > 1e-5f) ? (d / mx) : 0.0f;
    if (d < 1e-5f)
    {
        h = 0.0f;
        return;
    }
    if (mx == r)
    {
        h = 60.0f * std::fmod((g - b) / d, 6.0f);
    }
    else if (mx == g)
    {
        h = 60.0f * (((b - r) / d) + 2.0f);
    }
    else
    {
        h = 60.0f * (((r - g) / d) + 4.0f);
    }
    if (h < 0.0f)
    {
        h += 360.0f;
    }
}

void hsv_to_rgb(float h, float s, float v, float& r, float& g, float& b)
{
    h = std::fmod(h, 360.0f);
    if (h < 0.0f)
    {
        h += 360.0f;
    }
    const float c = v * s;
    const float x = c * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    const float m = v - c;
    float r1 = 0.0f, g1 = 0.0f, b1 = 0.0f;
    if (h < 60.0f)       { r1 = c; g1 = x; b1 = 0.0f; }
    else if (h < 120.0f) { r1 = x; g1 = c; b1 = 0.0f; }
    else if (h < 180.0f) { r1 = 0.0f; g1 = c; b1 = x; }
    else if (h < 240.0f) { r1 = 0.0f; g1 = x; b1 = c; }
    else if (h < 300.0f) { r1 = x; g1 = 0.0f; b1 = c; }
    else                 { r1 = c; g1 = 0.0f; b1 = x; }
    r = std::clamp(r1 + m, 0.0f, 1.0f);
    g = std::clamp(g1 + m, 0.0f, 1.0f);
    b = std::clamp(b1 + m, 0.0f, 1.0f);
}

void write_f32_le(uint8_t* dst, float v)
{
    std::memcpy(dst, &v, sizeof(v));
}

void build_xbox_paint_entry(const FactoryPaintSpec& spec, const uint8_t* orig_entry, uint8_t* out)
{
    // Preserve tail floats (+0x14, +0x18) from the original Xbox record.
    std::memcpy(out, orig_entry, k_paint_entry_stride);

    const float rf = float(spec.r);
    const float gf = float(spec.g);
    const float bf = float(spec.b);

    float amb_scale = 0.25f;
    float spec_power = 34.0f;
    float env_reflect = 0.22f;
    float sr = 248.0f, sg = 248.0f, sb = 250.0f;

    switch (spec.finish)
    {
    case FactoryFinish::solid:
        amb_scale = 0.26f;
        spec_power = 38.0f;
        env_reflect = 0.20f;
        sr = 248.0f; sg = 248.0f; sb = 250.0f;
        break;
    case FactoryFinish::vintage_solid:
        amb_scale = 0.27f;
        spec_power = 24.0f;
        env_reflect = 0.16f;
        sr = 240.0f; sg = 238.0f; sb = 232.0f;
        break;
    case FactoryFinish::metallic:
        amb_scale = 0.24f;
        spec_power = 30.0f;
        env_reflect = 0.24f;
        sr = 250.0f * 0.62f + rf * 0.38f;
        sg = 250.0f * 0.62f + gf * 0.38f;
        sb = 250.0f * 0.62f + bf * 0.38f;
        break;
    case FactoryFinish::pearl:
    {
        amb_scale = 0.25f;
        spec_power = 34.0f;
        env_reflect = 0.25f;
        float h = 0.0f, s = 0.0f, v = 0.0f;
        rgb_to_hsv(rf / 255.0f, gf / 255.0f, bf / 255.0f, h, s, v);
        float pr = 1.0f, pg = 1.0f, pb = 1.0f;
        hsv_to_rgb(h + 34.0f, std::clamp(s * 0.65f + 0.12f, 0.0f, 1.0f), 0.96f, pr, pg, pb);
        sr = 250.0f * 0.64f + pr * 255.0f * 0.36f;
        sg = 250.0f * 0.64f + pg * 255.0f * 0.36f;
        sb = 250.0f * 0.64f + pb * 255.0f * 0.36f;
        break;
    }
    case FactoryFinish::deep_metallic:
        amb_scale = 0.28f;
        spec_power = 28.0f;
        env_reflect = 0.23f;
        sr = 245.0f * 0.54f + rf * 0.46f;
        sg = 245.0f * 0.54f + gf * 0.46f;
        sb = 245.0f * 0.54f + bf * 0.46f;
        break;
    case FactoryFinish::raw_metal:
        amb_scale = 0.30f;
        spec_power = 44.0f;
        env_reflect = 0.42f;
        sr = 255.0f * 0.35f + rf * 0.65f;
        sg = 255.0f * 0.35f + gf * 0.65f;
        sb = 255.0f * 0.35f + bf * 0.65f;
        break;
    case FactoryFinish::race_gloss:
        amb_scale = 0.27f;
        spec_power = 32.0f;
        env_reflect = 0.20f;
        sr = 246.0f; sg = 246.0f; sb = 248.0f;
        break;
    }

    // Xbox PaintEntry stores D3DCOLOR little-endian bytes: [0]=B, [1]=G, [2]=R, [3]=A.
    out[0] = clamp_u8(bf * amb_scale);
    out[1] = clamp_u8(gf * amb_scale);
    out[2] = clamp_u8(rf * amb_scale);
    out[3] = 0xFFu;

    out[4] = spec.b;
    out[5] = spec.g;
    out[6] = spec.r;
    out[7] = 0xFFu;

    out[8] = clamp_u8(sb);
    out[9] = clamp_u8(sg);
    out[10] = clamp_u8(sr);
    out[11] = 0xFFu;

    write_f32_le(out + 0x0c, spec_power);
    write_f32_le(out + 0x10, env_reflect);
}

uint16_t va_to_pid(uint32_t va)
{
    if (va < k_paint_table_va)
    {
        return 0xffffu;
    }
    const uint32_t off = va - k_paint_table_va;
    if ((off % k_paint_entry_stride) != 0u)
    {
        return 0xffffu;
    }
    const uint32_t pid = off / k_paint_entry_stride;
    return (pid < k_paint_count) ? static_cast<uint16_t>(pid) : 0xffffu;
}

std::u16string ascii_to_u16(const std::string& s)
{
    std::u16string out;
    out.reserve(s.size());
    for (unsigned char c : s)
    {
        out.push_back(static_cast<char16_t>(c));
    }
    return out;
}

} // namespace

const char* factory_finish_label(FactoryFinish finish)
{
    switch (finish)
    {
    case FactoryFinish::solid:         return "Solid Gloss";
    case FactoryFinish::vintage_solid: return "Classic Enamel";
    case FactoryFinish::metallic:      return "Metallic";
    case FactoryFinish::pearl:         return "Pearlescent";
    case FactoryFinish::deep_metallic: return "Deep Metallic";
    case FactoryFinish::raw_metal:     return "Polished Alloy";
    case FactoryFinish::race_gloss:    return "Race Gloss";
    default:                           return "Solid Gloss";
    }
}

FactoryPaintPbr factory_pbr_for_finish(FactoryFinish finish)
{
    switch (finish)
    {
    case FactoryFinish::solid:         return {true, 0.14f, 0.04f, 1.00f, 0.032f};
    case FactoryFinish::vintage_solid: return {true, 0.19f, 0.02f, 0.78f, 0.055f};
    case FactoryFinish::metallic:      return {true, 0.19f, 0.58f, 1.00f, 0.028f};
    case FactoryFinish::pearl:         return {true, 0.15f, 0.44f, 1.00f, 0.024f};
    case FactoryFinish::deep_metallic: return {true, 0.17f, 0.66f, 1.00f, 0.028f};
    case FactoryFinish::raw_metal:     return {true, 0.12f, 0.90f, 0.35f, 0.055f};
    case FactoryFinish::race_gloss:    return {true, 0.15f, 0.10f, 0.95f, 0.036f};
    default:                           return {true, 0.16f, 0.04f, 1.00f, 0.035f};
    }
}

uint16_t factory_paint_pid_for_car(const Cpu& cpu, uint16_t model_id, uint8_t color_idx)
{
    if (model_id >= k_model_count)
    {
        return 0xffffu;
    }
    const uint8_t count = cpu.rd8(0x0040c648u + uint32_t(model_id));
    if (count == 0u || color_idx >= count)
    {
        return 0xffffu;
    }
    const uint32_t list_ptr = cpu.rd32(0x0040c388u + uint32_t(model_id) * 4u);
    if (list_ptr < 0x10000u || list_ptr > 0x04000000u)
    {
        return 0xffffu;
    }
    const uint16_t pid = cpu.rd16(list_ptr + uint32_t(color_idx) * 2u);
    return (pid < k_paint_count) ? pid : 0xffffu;
}

const FactoryPaintSpec* factory_paint_for_pid(uint16_t pid)
{
    if (pid >= k_paint_count)
    {
        return nullptr;
    }
    return &k_factory_paints[pid];
}

const FactoryPaintSpec* factory_paint_for_car(const Cpu& cpu, uint16_t model_id, uint8_t color_idx)
{
    const uint16_t pid = factory_paint_pid_for_car(cpu, model_id, color_idx);
    return factory_paint_for_pid(pid);
}

void sync_xbox_factory_paints(Cpu& cpu, bool enhanced)
{
    const int target_mode = enhanced ? 1 : 0;
    std::lock_guard guard(g_factory_paint_mutex);
    uint8_t* table = cpu.host(k_paint_table_va);
    if (!table)
    {
        return;
    }
    if (!g_original_captured)
    {
        std::memcpy(g_original_table.data(), table, g_original_table.size());
        g_original_captured = true;
    }
    if (g_applied_mode == target_mode)
    {
        return;
    }
    if (!enhanced)
    {
        std::memcpy(table, g_original_table.data(), g_original_table.size());
    }
    else
    {
        for (size_t pid = 0; pid < k_paint_count; ++pid)
        {
            const size_t byte_off = pid * k_paint_entry_stride;
            build_xbox_paint_entry(k_factory_paints[pid], g_original_table.data() + byte_off, table + byte_off);
        }
    }
    g_applied_mode = target_mode;
}

void observe_factory_paint_apply(const Cpu& cpu)
{
    const uint32_t car_obj = cpu.r[1];
    if (car_obj < 0x10000u || car_obj > 0x04000000u)
    {
        return;
    }
    const uint32_t model_id = cpu.rd32(car_obj);
    if (model_id >= k_model_count)
    {
        return;
    }
    const uint32_t paint_a = cpu.rd32(cpu.r[4] + 4u);
    const uint32_t paint_b = cpu.rd32(cpu.r[4] + 8u);
    const float blend_t = std::clamp(cpu.rdf32(cpu.r[4] + 12u), 0.0f, 1.0f);
    const uint16_t pid_a = va_to_pid(paint_a);
    const uint16_t pid_b = va_to_pid(paint_b);
    if (pid_a == 0xffffu && pid_b == 0xffffu)
    {
        return;
    }

    std::lock_guard guard(g_factory_paint_mutex);
    ActiveModelPaint& slot = g_active_model_paint[model_id];
    slot.pid_a = (pid_a != 0xffffu) ? pid_a : pid_b;
    slot.pid_b = (pid_b != 0xffffu) ? pid_b : slot.pid_a;
    slot.blend_t = (pid_b != 0xffffu) ? blend_t : 1.0f;
}

FactoryPaintPbr resolve_factory_paint_pbr(const Cpu& cpu, uint32_t scene_id, uint32_t owner_slot, uint32_t mesh_model)
{
    // During races, resolve directly from the per-slot model and paint index tables so duplicate
    // models in different factory colors each get their own authentic finish.
    if (scene_id >= 3u && owner_slot < 16u)
    {
        const uint32_t race_model = cpu.rd32(0x00523338u + owner_slot * 4u);
        const uint32_t race_color = cpu.rd32(0x00523378u + owner_slot * 4u);
        if (race_model < k_model_count && race_color < 256u)
        {
            if (const auto* spec = factory_paint_for_car(cpu, static_cast<uint16_t>(race_model), static_cast<uint8_t>(race_color)))
            {
                return factory_pbr_for_finish(spec->finish);
            }
        }
    }

    if (mesh_model >= k_model_count)
    {
        return {};
    }

    ActiveModelPaint amp{};
    {
        std::lock_guard guard(g_factory_paint_mutex);
        amp = g_active_model_paint[mesh_model];
    }

    const FactoryPaintSpec* spec_a = factory_paint_for_pid(amp.pid_a);
    const FactoryPaintSpec* spec_b = factory_paint_for_pid(amp.pid_b);
    if (!spec_a && !spec_b)
    {
        if (const auto* fallback = factory_paint_for_car(cpu, static_cast<uint16_t>(mesh_model), 0u))
        {
            return factory_pbr_for_finish(fallback->finish);
        }
        return {};
    }
    if (!spec_a)
    {
        return factory_pbr_for_finish(spec_b->finish);
    }
    if (!spec_b || amp.pid_a == amp.pid_b)
    {
        return factory_pbr_for_finish(spec_a->finish);
    }

    const FactoryPaintPbr pa = factory_pbr_for_finish(spec_a->finish);
    const FactoryPaintPbr pb = factory_pbr_for_finish(spec_b->finish);
    const float t = std::clamp(amp.blend_t, 0.0f, 1.0f);
    FactoryPaintPbr out{};
    out.valid = true;
    out.roughness = pb.roughness + (pa.roughness - pb.roughness) * t;
    out.metallic = pb.metallic + (pa.metallic - pb.metallic) * t;
    out.clear_coat = pb.clear_coat + (pa.clear_coat - pb.clear_coat) * t;
    out.clear_coat_roughness = pb.clear_coat_roughness + (pa.clear_coat_roughness - pb.clear_coat_roughness) * t;
    return out;
}

void draw_shop_paint_overlay(SDL_Renderer* renderer, const XboxQolOverlay& ov, uint8_t ov_alpha)
{
    if (!renderer || !ov.shop_paint.visible || ov.shop_paint.name.empty() || ov_alpha < 8u)
    {
        return;
    }

    const auto& sp = ov.shop_paint;
    const float alpha = float(ov_alpha) / 255.0f;
    const auto alpha_u8 = [&](uint8_t a) -> uint8_t
    {
        return static_cast<uint8_t>((unsigned(a) * unsigned(ov_alpha)) / 255u);
    };

    const std::u16string name_u16 = ascii_to_u16(sp.name);
    std::string sub_str = sp.finish;
    if (sp.count > 0u)
    {
        sub_str += "  (" + std::to_string(unsigned(sp.index)) + "/" + std::to_string(unsigned(sp.count)) + ")";
    }
    const std::u16string sub_u16 = ascii_to_u16(sub_str);

    const float name_sz = 10.5f;
    const float sub_sz = 8.2f;
    const float name_w = modern_text_width(renderer, name_u16, name_sz);
    const float sub_w = modern_text_width(renderer, sub_u16, sub_sz);
    const float text_w = (std::max)(name_w, sub_w);

    // Anchor on the left UI column right next to the highlighted Car Shop color swatch (x=80, y=175 in 640x480 space).
    const float anchor = 0.0f;
    const float card_x = 114.0f;
    const float card_y = 161.0f;
    const float accent_w = 4.0f;
    const float pad_left = 10.0f;
    const float pad_right = 10.0f;
    const float card_w = (std::max)(118.0f, accent_w + pad_left + text_w + pad_right);
    const float card_h = 29.0f;

    // Subtle pointer notch connecting the pill to the highlighted swatch on the left.
    const SDL_FRect card{card_x, card_y, card_w, card_h};
    const SDL_FRect accent{card_x, card_y, accent_w, card_h};
    const SDL_FRect connector{card_x - 5.0f, card_y + card_h * 0.5f - 1.5f, 5.0f, 3.0f};

    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    // Dark translucent backing panel.
    SDL_SetRenderDrawColor(renderer, 10, 14, 22, alpha_u8(216));
    render_ui_fill(renderer, &card, anchor);

    // OEM swatch accent stripe + connector tick.
    SDL_SetRenderDrawColor(renderer, sp.r, sp.g, sp.b, ov_alpha);
    render_ui_fill(renderer, &accent, anchor);
    render_ui_fill(renderer, &connector, anchor);

    // Crisp outer border.
    const SDL_FRect card_screen = ui_rect(renderer, card, anchor);
    SDL_SetRenderDrawColor(renderer, 96, 134, 186, alpha_u8(185));
    SDL_RenderRect(renderer, &card_screen);

    // OEM color name + finish label.
    const float tx = card_x + accent_w + pad_left;
    modern_text(renderer, name_u16, tx, card_y + 3.5f, name_sz, 0xf4f8ffu, alpha, anchor);
    modern_text(renderer, sub_u16, tx, card_y + 16.5f, sub_sz, 0x9ec0e6u, alpha, anchor);
}

} // namespace sgt::host
