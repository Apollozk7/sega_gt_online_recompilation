#pragma once
#include "cpu.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// ============================================================================
// Authoritative Stage Lighting Reader (Xbox Guest RAM -> Native Renderer)
// ============================================================================
//
// Reads each stage's true, un-premultiplied lighting directly from the game's
// original Xbox memory tables (verified via Ghidra against default.xbe):
//
//   - 0x51fc60 : Active scene ID (3 = race, 4/5 = replay/demo, 0 = garage/showroom/menu)
//   - 0x5235cc : Active course ID (0..47, passed to course lighting setup 0x1496b0)
//   - 0x447eac : Course lighting descriptor table (48 entries x 28 bytes):
//       +0x00 banks_ptr        -> [bank0_scenery_ptr, bank1_car_ptr], each 4 x 0x50-byte lights
//       +0x04 fog_ptr          -> [race_fog_ptr, replay_fog_ptr, cube_fog_ptr]
//       +0x08 shadow_strength  -> float (0.5 dusk/night, 0.7-0.8 daylight)
//       +0x10 paint_reflection -> float car paint reflection scale
//       +0x14 glass_reflection -> float car glass reflection scale
//   - 0x523960 : Live light manager (bank * 4 + slot) * 0x50-byte records:
//       +0x00 int32 type (0=off, 1=point, 2=spot/headlight, 3=directional)
//       +0x10 float dir[3] (world-space light ray travel direction, y < 0; sun dir = -dir)
//       +0x1c int16 ambient[3]  (fixed 8.8: divide by 256.0f)
//       +0x22 int16 diffuse[3]  (fixed 8.8: divide by 256.0f)
//       +0x28 int16 specular[3] (fixed 8.8: divide by 256.0f)
//       +0x30 uint32 pitch, +0x34 uint32 yaw (65536 = 360 deg, see 0x9db00)
//       +0x4d int8 enabled
//       +0x510 + bank*0x14 : packed scene ambient ARGB
//       +0x554 / +0x558    : primary shadow/sun bank & slot (set by 0x9e270)
//   - device + 0x7ac / 0x7cc (device = cpu.rd32(0x214f88)):
//       Live un-premultiplied D3DLIGHT8 pointers and enable mask (used as fallback
//       in non-course scenes like My Garage / Showroom where 0x447eac is inactive).
//
// WHY THIS EXISTS (NOTE FOR AGENTS):
//   Do NOT scrape `shader_lights[i]` for sun color or key light share! On Xbox NV2A
//   (`flush_lighting_fast` in xbox_platform.cpp), D3DLIGHT8 diffuse/ambient/specular
//   are premultiplied by the current mesh's `material.Diffuse` on every draw call.
//   Always use `XboxGraphics::stage_lighting` on CPU and the persistent GPU buffer
//   `XboxGraphics::stage_ibl_buffer` (layout in `shaders/xbox_stage_ibl.hlsli`) on GPU
//   for sun direction, un-premultiplied sun radiance, shadow strength, night detection,
//   true world-up, and live sampled sky/horizon/ground IBL.
// ============================================================================

struct StageLocalLight
{
    uint32_t type = 0; // 1 = point, 2 = spot
    std::array<float, 3> world_pos{0.0f, 0.0f, 0.0f};
    std::array<float, 3> world_dir{0.0f, -1.0f, 0.0f}; // ray travel direction (for spot)
    std::array<float, 3> diffuse{0.0f, 0.0f, 0.0f};
    std::array<float, 3> diffuse_linear{0.0f, 0.0f, 0.0f};
    std::array<float, 3> specular{0.0f, 0.0f, 0.0f};
    float range = 30.0f;
    std::array<float, 3> attenuation{0.5f, 0.01f, 0.02f};
    float luma = 0.0f;
    float weight = 0.0f; // share of total scene illumination (0..1)
};

struct XboxStageLighting
{
    bool valid = false;
    bool from_course_table = false;
    bool is_night = false;
    bool has_headlights = false;
    uint32_t scene_id = 0;
    uint32_t course_id = 0;

    // World-space unit vector TOWARD the primary directional sun/moon (y > 0 above horizon).
    std::array<float, 3> sun_world_dir{0.0f, 1.0f, 0.0f};
    // Eye-space unit vector TOWARD the primary directional sun/moon (row-vector * view).
    std::array<float, 3> sun_eye_dir{0.0f, 1.0f, 0.0f};
    // True world axes (1,0,0), (0,1,0), (0,0,1) transformed into eye space.
    std::array<float, 3> view_right_eye{1.0f, 0.0f, 0.0f};
    std::array<float, 3> view_up_eye{0.0f, 1.0f, 0.0f};
    std::array<float, 3> view_fwd_eye{0.0f, 0.0f, 1.0f};
    float sun_elevation = 1.0f;

    // Authoritative un-premultiplied sRGB light colors from guest tables.
    std::array<float, 3> sun_diffuse{0.92f, 0.92f, 0.90f};
    std::array<float, 3> sun_specular{0.92f, 0.92f, 0.92f};
    std::array<float, 3> sun_ambient{0.18f, 0.20f, 0.24f};
    std::array<float, 3> scenery_diffuse{0.90f, 0.90f, 0.88f};
    std::array<float, 3> fill_diffuse{0.0f, 0.0f, 0.0f};
    std::array<float, 3> scene_ambient{0.0f, 0.0f, 0.0f};

    // Linear RGB equivalents ready for GPU shaders & StageIbl upload.
    std::array<float, 3> sun_diffuse_linear{0.82f, 0.82f, 0.78f};
    std::array<float, 3> sun_specular_linear{0.82f, 0.82f, 0.82f};
    std::array<float, 3> sun_ambient_linear{0.03f, 0.035f, 0.045f};
    std::array<float, 3> scenery_diffuse_linear{0.80f, 0.80f, 0.76f};
    std::array<float, 3> fallback_sky_linear{0.25f, 0.30f, 0.40f};
    std::array<float, 3> fallback_ground_linear{0.08f, 0.08f, 0.09f};

    // Authored stage lighting metrics.
    float direct_share = 0.72f;     // Primary sun share of total incident light (0..1).
    float sun_strength = 0.85f;     // Continuous 0..1 daylight strength (~1.0 day, ~0.75 sunset, ~0.25 overcast, ~0.02 night).
    float scenery_strength = 0.85f; // Continuous 0..1 Bank 0 scenery daylight strength (prevents bright Bank 1 car light leaking onto night roads).
    float shadow_strength = 0.70f;  // Authored course shadow opacity from 0x447eac + 0x08 (0.5 dusk/night, 0.7-0.8 day).
    float paint_reflection = 0.60f; // Authored car paint reflection weight from 0x447eac + 0x10.
    float glass_reflection = 0.60f; // Authored car glass reflection weight from 0x447eac + 0x14.

    // Active local point/spot lights (e.g. Garage/Showroom overhead lights, tunnel point lights).
    static constexpr unsigned max_local_lights = 4;
    std::array<StageLocalLight, max_local_lights> local_lights{};
    unsigned local_light_count = 0;

    // Authored course fog record from 0x447eac + 0x04.
    bool fog_valid = false;
    uint32_t fog_mode = 0;
    std::array<float, 3> fog_color{0.0f, 0.0f, 0.0f};
    std::array<float, 3> fog_color_linear{0.0f, 0.0f, 0.0f};
    float fog_start = 0.0f;
    float fog_end = 0.0f;
};

namespace xbox_stage_lighting_detail
{
inline bool valid_guest_ptr(uint32_t address, uint32_t size = 4)
{
    return address >= 0x10000u && address + size <= 0x04000000u && address + size > address;
}

inline float srgb_to_linear_channel(float c)
{
    c = (std::max)(c, 0.0f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

inline std::array<float, 3> srgb_to_linear_rgb(const std::array<float, 3>& rgb)
{
    return {srgb_to_linear_channel(rgb[0]), srgb_to_linear_channel(rgb[1]), srgb_to_linear_channel(rgb[2])};
}

inline float luma_rgb(const std::array<float, 3>& rgb)
{
    return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

inline std::array<float, 3> normalize3(const std::array<float, 3>& v, const std::array<float, 3>& fallback)
{
    const float len2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (!std::isfinite(len2) || len2 < 1e-8f) return fallback;
    const float inv = 1.0f / std::sqrt(len2);
    return {v[0] * inv, v[1] * inv, v[2] * inv};
}

inline std::array<float, 3> transform_world_dir_to_eye(const std::array<float, 3>& world_dir, const std::array<float, 16>& view)
{
    const std::array<float, 3> eye{
        world_dir[0] * view[0] + world_dir[1] * view[4] + world_dir[2] * view[8],
        world_dir[0] * view[1] + world_dir[1] * view[5] + world_dir[2] * view[9],
        world_dir[0] * view[2] + world_dir[1] * view[6] + world_dir[2] * view[10]};
    return normalize3(eye, {0.0f, 1.0f, 0.0f});
}

inline std::array<float, 3> unpack_argb_rgb(uint32_t argb)
{
    return {float((argb >> 16) & 255u) / 255.0f, float((argb >> 8) & 255u) / 255.0f, float(argb & 255u) / 255.0f};
}

inline int16_t read_s16(Cpu& cpu, uint32_t address)
{
    return static_cast<int16_t>(cpu.rd16(address));
}

struct ParsedLightRecord
{
    int32_t type = 0;
    bool enabled = false;
    std::array<float, 3> world_pos{0.0f, 0.0f, 0.0f};
    std::array<float, 3> toward_dir{0.0f, 1.0f, 0.0f};
    std::array<float, 3> ambient{0.0f, 0.0f, 0.0f};
    std::array<float, 3> diffuse{0.0f, 0.0f, 0.0f};
    std::array<float, 3> specular{0.0f, 0.0f, 0.0f};
    float range = 30.0f;
    std::array<float, 3> attenuation{0.5f, 0.01f, 0.02f};
};

inline ParsedLightRecord read_light_record(Cpu& cpu, uint32_t addr, bool from_live_manager)
{
    ParsedLightRecord out{};
    if (!valid_guest_ptr(addr, 0x50)) return out;
    out.type = static_cast<int32_t>(cpu.rd32(addr + 0x00));
    out.enabled = from_live_manager ? (cpu.rd8(addr + 0x4d) != 0) : (out.type != 0);
    if (out.type <= 0 || out.type > 3) return out;

    out.world_pos = {cpu.rdf32(addr + 0x04), cpu.rdf32(addr + 0x08), cpu.rdf32(addr + 0x0c)};
    const float rng = cpu.rdf32(addr + 0x3c);
    if (std::isfinite(rng) && rng > 0.1f && rng < 10000.0f) out.range = rng;
    const std::array<float, 3> att{cpu.rdf32(addr + 0x40), cpu.rdf32(addr + 0x44), cpu.rdf32(addr + 0x48)};
    if (std::isfinite(att[0]) && std::isfinite(att[1]) && std::isfinite(att[2]) &&
        (att[0] > 0.0f || att[1] > 0.0f || att[2] > 0.0f))
        out.attenuation = {(std::max)(0.0f, att[0]), (std::max)(0.0f, att[1]), (std::max)(0.0f, att[2])};

    for (unsigned c = 0; c < 3; ++c)
    {
        out.ambient[c] = (std::max)(0.0f, float(read_s16(cpu, addr + 0x1c + 2 * c)) / 256.0f);
        out.diffuse[c] = (std::max)(0.0f, float(read_s16(cpu, addr + 0x22 + 2 * c)) / 256.0f);
        out.specular[c] = (std::max)(0.0f, float(read_s16(cpu, addr + 0x28 + 2 * c)) / 256.0f);
    }

    // Light ray travel direction (pointing downward when sun is overhead).
    std::array<float, 3> ray_dir{cpu.rdf32(addr + 0x10), cpu.rdf32(addr + 0x14), cpu.rdf32(addr + 0x18)};
    const float ray_len2 = ray_dir[0] * ray_dir[0] + ray_dir[1] * ray_dir[1] + ray_dir[2] * ray_dir[2];
    if (!std::isfinite(ray_len2) || ray_len2 < 1e-6f)
    {
        // Reconstruct from 16-bit pitch/yaw exactly as 0x9db00 does using 65536 = 2*pi.
        constexpr float kAngleScale = 6.2831853071795864769f / 65536.0f;
        const float pitch = float(cpu.rd32(addr + 0x30) & 0xffffu) * kAngleScale;
        const float yaw = float(cpu.rd32(addr + 0x34) & 0xffffu) * kAngleScale;
        const float cp = std::cos(pitch), sp = std::sin(pitch);
        const float cy = std::cos(yaw), sy = std::sin(yaw);
        ray_dir = {-sy * cp, sp, -cy * cp};
    }
    // Direction TOWARD the light source in world space is -ray_dir.
    out.toward_dir = normalize3({-ray_dir[0], -ray_dir[1], -ray_dir[2]}, {0.0f, 1.0f, 0.0f});
    return out;
}

inline void add_or_merge_local_light(XboxStageLighting& out, const StageLocalLight& candidate)
{
    if (!std::isfinite(candidate.world_pos[0]) || !std::isfinite(candidate.world_pos[1]) || !std::isfinite(candidate.world_pos[2]))
        return;
    if (candidate.luma <= 0.001f || candidate.range <= 0.1f)
        return;
    // Ignore inverted below-floor reflection lights (e.g. Showroom Bank 1b at y = -2.0).
    if (candidate.world_pos[1] < -0.25f)
        return;
    // Ignore origin dummy spot records used as course headlight placeholders.
    if (candidate.type == 2 &&
        candidate.world_pos[0] * candidate.world_pos[0] + candidate.world_pos[1] * candidate.world_pos[1] + candidate.world_pos[2] * candidate.world_pos[2] < 1e-4f)
        return;

    for (unsigned i = 0; i < out.local_light_count; ++i)
    {
        auto& existing = out.local_lights[i];
        const float dx = existing.world_pos[0] - candidate.world_pos[0];
        const float dy = existing.world_pos[1] - candidate.world_pos[1];
        const float dz = existing.world_pos[2] - candidate.world_pos[2];
        if (dx * dx + dy * dy + dz * dz < 0.0625f) // within 0.25 m (Bank 0 & Bank 1 copy of same lamp)
        {
            for (unsigned c = 0; c < 3; ++c)
            {
                existing.diffuse[c] = (std::max)(existing.diffuse[c], candidate.diffuse[c]);
                existing.specular[c] = (std::max)(existing.specular[c], candidate.specular[c]);
            }
            existing.diffuse_linear = srgb_to_linear_rgb(existing.diffuse);
            existing.luma = luma_rgb(existing.diffuse);
            existing.range = (std::max)(existing.range, candidate.range);
            return;
        }
    }
    if (out.local_light_count < XboxStageLighting::max_local_lights)
    {
        out.local_lights[out.local_light_count++] = candidate;
    }
    else
    {
        unsigned weakest = 0;
        for (unsigned i = 1; i < XboxStageLighting::max_local_lights; ++i)
            if (out.local_lights[i].luma < out.local_lights[weakest].luma) weakest = i;
        if (candidate.luma > out.local_lights[weakest].luma)
            out.local_lights[weakest] = candidate;
    }
}

inline void finalize_local_lights(XboxStageLighting& out, float total_luma)
{
    if (out.local_light_count > 1)
    {
        std::sort(out.local_lights.begin(), out.local_lights.begin() + out.local_light_count,
            [](const StageLocalLight& a, const StageLocalLight& b) { return a.luma > b.luma; });
    }
    const float denom = (std::max)(total_luma, 0.25f);
    for (unsigned i = 0; i < out.local_light_count; ++i)
        out.local_lights[i].weight = std::clamp(out.local_lights[i].luma / denom, 0.05f, 0.95f);
}
} // namespace xbox_stage_lighting_detail

// Reads authoritative stage lighting from guest RAM and transforms world-space
// vectors into eye space using camera_view (row-vector convention matching D3D8).
inline XboxStageLighting read_xbox_stage_lighting(Cpu& cpu, const std::array<float, 16>* camera_view)
{
    using namespace xbox_stage_lighting_detail;
    XboxStageLighting out{};
    out.scene_id = cpu.rd32(0x51fc60);
    out.course_id = cpu.rd32(0x5235cc);

    if (camera_view)
    {
        out.view_right_eye = normalize3({(*camera_view)[0], (*camera_view)[1], (*camera_view)[2]}, {1.0f, 0.0f, 0.0f});
        out.view_up_eye = normalize3({(*camera_view)[4], (*camera_view)[5], (*camera_view)[6]}, {0.0f, 1.0f, 0.0f});
        out.view_fwd_eye = normalize3({(*camera_view)[8], (*camera_view)[9], (*camera_view)[10]}, {0.0f, 0.0f, 1.0f});
    }

    const bool is_course_scene = (out.scene_id == 3 || out.scene_id == 4 || out.scene_id == 5) && out.course_id < 48;
    if (is_course_scene)
    {
        const uint32_t desc_addr = 0x447eac + out.course_id * 28u;
        const uint32_t banks_ptr = cpu.rd32(desc_addr + 0x00);
        const uint32_t fog_ptr = cpu.rd32(desc_addr + 0x04);
        const float shadow_s = cpu.rdf32(desc_addr + 0x08);
        const float paint_r = cpu.rdf32(desc_addr + 0x10);
        const float glass_r = cpu.rdf32(desc_addr + 0x14);
        if (std::isfinite(shadow_s) && shadow_s > 0.0f && shadow_s <= 2.0f) out.shadow_strength = shadow_s;
        if (std::isfinite(paint_r) && paint_r >= 0.0f && paint_r <= 2.0f) out.paint_reflection = paint_r;
        if (std::isfinite(glass_r) && glass_r >= 0.0f && glass_r <= 2.0f) out.glass_reflection = glass_r;

        // Read authored course fog record (slot 0 = race, slot 1 = replay).
        if (valid_guest_ptr(fog_ptr, 8))
        {
            const uint32_t fog_slot = (out.scene_id == 4 || out.scene_id == 5) ? 1u : 0u;
            const uint32_t fog_rec = cpu.rd32(fog_ptr + fog_slot * 4u);
            if (valid_guest_ptr(fog_rec, 16))
            {
                out.fog_mode = cpu.rd32(fog_rec + 0x00);
                out.fog_color = unpack_argb_rgb(cpu.rd32(fog_rec + 0x04));
                out.fog_color_linear = srgb_to_linear_rgb(out.fog_color);
                out.fog_start = cpu.rdf32(fog_rec + 0x08);
                out.fog_end = cpu.rdf32(fog_rec + 0x0c);
                out.fog_valid = true;
            }
        }

        // Read live light manager (0x523960) and authored course light banks (0x447eac).
        ParsedLightRecord primary{};
        bool found_primary = false;
        const uint32_t sun_bank = cpu.rd32(0x523960 + 0x554);
        const uint32_t sun_slot = cpu.rd32(0x523960 + 0x558);
        if (sun_bank < 2 && sun_slot < 4)
        {
            const auto rec = read_light_record(cpu, 0x523960 + (sun_bank * 4u + sun_slot) * 0x50u, true);
            if (rec.enabled && rec.type == 3 && luma_rgb(rec.diffuse) > 0.001f)
            {
                primary = rec;
                found_primary = true;
            }
        }

        // Read scene ambient from live manager (bank 1 = car ambient, bank 0 = scenery ambient).
        const uint32_t amb_bank = sun_bank < 2 ? sun_bank : 1u;
        out.scene_ambient = unpack_argb_rgb(cpu.rd32(0x523960 + 0x510 + amb_bank * 0x14u));

        std::array<float, 3> bank0_primary_diff{0.0f, 0.0f, 0.0f};
        std::array<float, 3> fill_sum{0.0f, 0.0f, 0.0f};
        std::array<float, 3> extra_amb_sum{0.0f, 0.0f, 0.0f};
        bool found_bank0 = false;

        if (valid_guest_ptr(banks_ptr, 8))
        {
            const uint32_t bank_ptrs[2]{cpu.rd32(banks_ptr + 0x00), cpu.rd32(banks_ptr + 0x04)};
            for (unsigned b = 0; b < 2; ++b)
            {
                if (!valid_guest_ptr(bank_ptrs[b], 4 * 0x50)) continue;
                for (unsigned s = 0; s < 4; ++s)
                {
                    const auto rec = read_light_record(cpu, bank_ptrs[b] + s * 0x50u, false);
                    if (rec.type == 2) out.has_headlights = true;
                    if (rec.type == 1)
                    {
                        StageLocalLight loc{};
                        loc.type = 1;
                        loc.world_pos = rec.world_pos;
                        loc.diffuse = rec.diffuse;
                        loc.diffuse_linear = srgb_to_linear_rgb(rec.diffuse);
                        loc.specular = rec.specular;
                        loc.range = rec.range;
                        loc.attenuation = rec.attenuation;
                        loc.luma = luma_rgb(rec.diffuse);
                        add_or_merge_local_light(out, loc);
                        continue;
                    }
                    if (rec.type != 3) continue;
                    if (b == 0 && !found_bank0 && luma_rgb(rec.diffuse) > 0.001f)
                    {
                        bank0_primary_diff = rec.diffuse;
                        found_bank0 = true;
                    }
                    if (!found_primary && b == 1 && luma_rgb(rec.diffuse) > 0.001f)
                    {
                        primary = rec;
                        found_primary = true;
                    }
                    else if (b == 1 && s > 0)
                    {
                        for (unsigned c = 0; c < 3; ++c)
                        {
                            fill_sum[c] += rec.diffuse[c];
                            extra_amb_sum[c] += rec.ambient[c];
                        }
                    }
                }
            }
            if (!found_primary && found_bank0)
            {
                primary = read_light_record(cpu, bank_ptrs[0], false);
                found_primary = primary.type == 3;
            }
        }
        // Also pick up any live point lights modified in 0x523960 during the race.
        for (unsigned b = 0; b < 2; ++b)
        {
            for (unsigned s = 0; s < 4; ++s)
            {
                const auto rec = read_light_record(cpu, 0x523960 + (b * 4u + s) * 0x50u, true);
                if (!rec.enabled || rec.type != 1) continue;
                StageLocalLight loc{};
                loc.type = 1;
                loc.world_pos = rec.world_pos;
                loc.diffuse = rec.diffuse;
                loc.diffuse_linear = srgb_to_linear_rgb(rec.diffuse);
                loc.specular = rec.specular;
                loc.range = rec.range;
                loc.attenuation = rec.attenuation;
                loc.luma = luma_rgb(rec.diffuse);
                add_or_merge_local_light(out, loc);
            }
        }

        if (found_primary)
        {
            out.valid = true;
            out.from_course_table = true;
            out.sun_world_dir = primary.toward_dir;
            out.sun_elevation = out.sun_world_dir[1];
            out.sun_diffuse = primary.diffuse;
            out.sun_specular = primary.specular;
            out.sun_ambient = primary.ambient;
            out.scenery_diffuse = found_bank0 ? bank0_primary_diff : primary.diffuse;
            out.fill_diffuse = fill_sum;
            if (camera_view) out.sun_eye_dir = transform_world_dir_to_eye(out.sun_world_dir, *camera_view);
            else out.sun_eye_dir = out.sun_world_dir;

            out.sun_diffuse_linear = srgb_to_linear_rgb(out.sun_diffuse);
            out.sun_specular_linear = srgb_to_linear_rgb(out.sun_specular);
            out.sun_ambient_linear = srgb_to_linear_rgb(out.sun_ambient);
            out.scenery_diffuse_linear = srgb_to_linear_rgb(out.scenery_diffuse);

            const float sun_luma = luma_rgb(out.sun_diffuse);
            const float scenery_luma = luma_rgb(out.scenery_diffuse);
            const float spec_luma = luma_rgb(out.sun_specular);
            float local_luma_sum = 0.0f;
            for (unsigned i = 0; i < out.local_light_count; ++i) local_luma_sum += out.local_lights[i].luma;
            const float total_luma = sun_luma + luma_rgb(fill_sum) + local_luma_sum + luma_rgb(primary.ambient) + luma_rgb(extra_amb_sum) + luma_rgb(out.scene_ambient);
            out.direct_share = total_luma > 1e-4f ? std::clamp(sun_luma / total_luma, 0.15f, 0.95f) : 0.72f;
            finalize_local_lights(out, total_luma);

            // Continuous daylight strength from linear un-premultiplied stage radiance.
            // Sunny day ~1.0, golden sunset ~0.70-0.85, overcast ~0.25-0.35, night ~0.015-0.05.
            // Night courses without headlights (e.g. Course 25) still keep Bank 1 brighter for car
            // visibility while Bank 0 scenery diffuse stays very dark (~0.18 sRGB / ~0.03 linear).
            const float sun_lin_luma = luma_rgb(out.sun_diffuse_linear);
            const float scenery_lin_luma = luma_rgb(out.scenery_diffuse_linear);
            const float energy = 0.45f * sun_lin_luma + 0.55f * scenery_lin_luma;
            out.is_night = out.has_headlights || (scenery_luma < 0.32f && spec_luma < 0.28f) || ((std::max)(sun_luma, scenery_luma) < 0.38f && spec_luma < 0.28f);
            float strength = std::clamp((energy - 0.025f) / 0.55f, 0.0f, 1.0f);
            float scen_strength = std::clamp((scenery_lin_luma - 0.030f) / 0.52f, 0.0f, 1.0f);
            if (out.has_headlights)
            {
                strength *= 0.15f;
                scen_strength *= 0.10f;
            }
            else if (out.is_night)
            {
                strength *= 0.20f;
                scen_strength *= 0.12f;
            }
            out.sun_strength = std::clamp(strength, 0.0f, 1.0f);
            out.scenery_strength = std::clamp(scen_strength, 0.0f, 1.0f);

            // Seed fallback sky/ground IBL from authored stage fog & ambient until live GPU sky sampling runs.
            if (out.fog_valid && luma_rgb(out.fog_color_linear) > 0.003f)
            {
                const float fog_l = luma_rgb(out.fog_color_linear);
                const float cap = out.is_night ? 0.08f : 0.65f;
                const float scale = fog_l > cap ? (cap / fog_l) : 1.0f;
                for (unsigned c = 0; c < 3; ++c)
                    out.fallback_sky_linear[c] = out.fog_color_linear[c] * scale * 0.78f + out.sun_ambient_linear[c] * 0.45f;
            }
            else
            {
                for (unsigned c = 0; c < 3; ++c)
                    out.fallback_sky_linear[c] = out.sun_ambient_linear[c] * 1.4f + out.sun_diffuse_linear[c] * (out.is_night ? 0.08f : 0.22f);
            }
            for (unsigned c = 0; c < 3; ++c)
                out.fallback_ground_linear[c] = out.fallback_sky_linear[c] * 0.32f + out.sun_ambient_linear[c] * 0.35f;
            if (out.is_night)
            {
                constexpr float kNightSkyFloor[3]{0.030f, 0.038f, 0.056f};
                constexpr float kNightGroundFloor[3]{0.012f, 0.016f, 0.024f};
                for (unsigned c = 0; c < 3; ++c)
                {
                    out.fallback_sky_linear[c] = (std::max)(out.fallback_sky_linear[c], kNightSkyFloor[c]);
                    out.fallback_ground_linear[c] = (std::max)(out.fallback_ground_linear[c], kNightGroundFloor[c]);
                }
            }
            return out;
        }
    }

    // Non-course scenes (My Garage, Career Garage, Showroom, Garage Sale, Menus):
    // First read BOTH Bank 0 (room/floor) and Bank 1 (car) from the live light manager 0x523960
    // so overhead point lights (e.g. Garage/Showroom (0, 2.0, 0)) and directional lights are ALL captured.
    float best_luma = 0.0f, total_luma = 0.0f;
    std::array<float, 3> best_dir{0.0f, 1.0f, 0.0f};
    std::array<float, 3> best_diff{0.0f, 0.0f, 0.0f};
    std::array<float, 3> best_spec{0.0f, 0.0f, 0.0f};
    std::array<float, 3> best_amb{0.0f, 0.0f, 0.0f};

    out.scene_ambient = unpack_argb_rgb(cpu.rd32(0x523960 + 0x510));
    float mgr_amb_luma = luma_rgb(out.scene_ambient);
    float bank_dir_luma[2]{0.0f, 0.0f};
    for (unsigned b = 0; b < 2; ++b)
    {
        for (unsigned s = 0; s < 4; ++s)
        {
            const auto rec = read_light_record(cpu, 0x523960 + (b * 4u + s) * 0x50u, true);
            if (!rec.enabled) continue;
            const float dl = luma_rgb(rec.diffuse);
            if (dl <= 0.001f) continue;
            if (rec.type == 3)
            {
                // Ignore downward-facing inverted floor-reflection lights (e.g. Showroom Bank 1b).
                if (rec.toward_dir[1] < 0.02f) continue;
                bank_dir_luma[b] += dl + luma_rgb(rec.ambient);
                if (dl > best_luma)
                {
                    best_luma = dl;
                    best_dir = rec.toward_dir;
                    best_diff = rec.diffuse;
                    best_spec = rec.specular;
                    best_amb = rec.ambient;
                }
            }
            else if (rec.type == 1 || rec.type == 2)
            {
                StageLocalLight loc{};
                loc.type = uint32_t(rec.type);
                loc.world_pos = rec.world_pos;
                loc.world_dir = {-rec.toward_dir[0], -rec.toward_dir[1], -rec.toward_dir[2]};
                loc.diffuse = rec.diffuse;
                loc.diffuse_linear = srgb_to_linear_rgb(rec.diffuse);
                loc.specular = rec.specular;
                loc.range = rec.range;
                loc.attenuation = rec.attenuation;
                loc.luma = dl;
                add_or_merge_local_light(out, loc);
            }
        }
    }
    total_luma = (std::max)(bank_dir_luma[0], bank_dir_luma[1]) + mgr_amb_luma;
    for (unsigned i = 0; i < out.local_light_count; ++i) total_luma += out.local_lights[i].luma;

    // Supplement / fallback from live D3DLIGHT8 slots at device + 0x7ac.
    const uint32_t device = cpu.rd32(0x214f88);
    if (valid_guest_ptr(device, 0x1000))
    {
        const uint32_t enable_mask = cpu.rd32(device + 0x7cc);
        float dev_total_luma = 0.0f;
        for (unsigned bank = 0; bank < 8; ++bank)
        {
            if (((enable_mask >> (2 * bank)) & 3u) == 0u) continue;
            const uint32_t light_addr = cpu.rd32(device + 0x7ac + bank * 4u);
            if (!valid_guest_ptr(light_addr, 0x78)) continue;
            const uint32_t type = cpu.rd32(light_addr);
            const std::array<float, 3> diff{(std::max)(0.0f, cpu.rdf32(light_addr + 0x04)), (std::max)(0.0f, cpu.rdf32(light_addr + 0x08)), (std::max)(0.0f, cpu.rdf32(light_addr + 0x0c))};
            const std::array<float, 3> spec{(std::max)(0.0f, cpu.rdf32(light_addr + 0x14)), (std::max)(0.0f, cpu.rdf32(light_addr + 0x18)), (std::max)(0.0f, cpu.rdf32(light_addr + 0x1c))};
            const std::array<float, 3> amb{(std::max)(0.0f, cpu.rdf32(light_addr + 0x24)), (std::max)(0.0f, cpu.rdf32(light_addr + 0x28)), (std::max)(0.0f, cpu.rdf32(light_addr + 0x2c))};
            const float dl = luma_rgb(diff);
            dev_total_luma += dl + luma_rgb(amb);
            if (type == 3 && dl > best_luma)
            {
                const auto dir = normalize3({cpu.rdf32(light_addr + 0x6c), cpu.rdf32(light_addr + 0x70), cpu.rdf32(light_addr + 0x74)}, {0.0f, 1.0f, 0.0f});
                if (dir[1] >= 0.02f)
                {
                    best_luma = dl;
                    best_dir = dir;
                    best_diff = diff;
                    best_spec = spec;
                    best_amb = amb;
                }
            }
            else if ((type == 1 || type == 2) && dl > 0.001f)
            {
                StageLocalLight loc{};
                loc.type = type;
                loc.world_pos = {cpu.rdf32(light_addr + 0x34), cpu.rdf32(light_addr + 0x38), cpu.rdf32(light_addr + 0x3c)};
                const auto toward = normalize3({cpu.rdf32(light_addr + 0x6c), cpu.rdf32(light_addr + 0x70), cpu.rdf32(light_addr + 0x74)}, {0.0f, 1.0f, 0.0f});
                loc.world_dir = {-toward[0], -toward[1], -toward[2]};
                loc.diffuse = diff;
                loc.diffuse_linear = srgb_to_linear_rgb(diff);
                loc.specular = spec;
                const float rng = cpu.rdf32(light_addr + 0x4c);
                if (std::isfinite(rng) && rng > 0.1f && rng < 10000.0f) loc.range = rng;
                const std::array<float, 3> att{cpu.rdf32(light_addr + 0x54), cpu.rdf32(light_addr + 0x58), cpu.rdf32(light_addr + 0x5c)};
                if (std::isfinite(att[0]) && std::isfinite(att[1]) && std::isfinite(att[2]) &&
                    (att[0] > 0.0f || att[1] > 0.0f || att[2] > 0.0f))
                    loc.attenuation = {(std::max)(0.0f, att[0]), (std::max)(0.0f, att[1]), (std::max)(0.0f, att[2])};
                loc.luma = dl;
                add_or_merge_local_light(out, loc);
            }
        }
        if (dev_total_luma > total_luma) total_luma = dev_total_luma;
    }

    if (best_luma > 0.001f || out.local_light_count > 0)
    {
        out.valid = true;
        out.from_course_table = false;
        out.sun_world_dir = best_dir;
        out.sun_elevation = best_dir[1];
        out.sun_diffuse = best_diff;
        out.sun_specular = best_spec;
        out.sun_ambient = best_amb;
        out.scenery_diffuse = best_diff;
        out.sun_diffuse_linear = srgb_to_linear_rgb(best_diff);
        out.sun_specular_linear = srgb_to_linear_rgb(best_spec);
        out.sun_ambient_linear = srgb_to_linear_rgb(best_amb);
        out.scenery_diffuse_linear = out.sun_diffuse_linear;
        if (camera_view) out.sun_eye_dir = transform_world_dir_to_eye(out.sun_world_dir, *camera_view);
        else out.sun_eye_dir = out.sun_world_dir;
        const auto scene_amb_lin = srgb_to_linear_rgb(out.scene_ambient);
        std::array<float, 3> local_fill_lin{0.0f, 0.0f, 0.0f};
        for (uint32_t li = 0; li < out.local_light_count; ++li)
        {
            for (unsigned c = 0; c < 3; ++c)
                local_fill_lin[c] = (std::max)(local_fill_lin[c], out.local_lights[li].diffuse_linear[c]);
        }
        const float dir_strength = luma_rgb(out.sun_diffuse_linear) * 1.15f;
        const float indoor_strength = luma_rgb(local_fill_lin) * 0.75f + luma_rgb(scene_amb_lin) * 0.65f;
        out.direct_share = (best_luma > 0.001f && total_luma > 1e-4f) ? std::clamp(best_luma / total_luma, 0.12f, 0.90f) : 0.0f;
        out.sun_strength = std::clamp((std::max)(dir_strength, indoor_strength), 0.12f, 1.0f);
        out.scenery_strength = out.sun_strength;
        finalize_local_lights(out, total_luma);
        // Only tag genuinely dark non-course stages as night; bright point-lit showrooms/garages are indoor lit studios.
        if (out.local_light_count > 0 && best_luma < 0.25f && indoor_strength < 0.22f && out.local_lights[0].luma > best_luma * 1.3f)
            out.is_night = true;
        for (unsigned c = 0; c < 3; ++c)
        {
            const float dir_sky = out.sun_ambient_linear[c] * 1.2f + out.sun_diffuse_linear[c] * 0.25f;
            const float indoor_sky = scene_amb_lin[c] * 0.95f + local_fill_lin[c] * 0.45f;
            out.fallback_sky_linear[c] = (std::max)(dir_sky, indoor_sky);
            out.fallback_ground_linear[c] = out.fallback_sky_linear[c] * 0.40f;
        }
    }
    return out;
}
