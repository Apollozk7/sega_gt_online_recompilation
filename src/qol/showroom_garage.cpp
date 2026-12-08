#include "qol/xbox_qol.h"
#include "xbox/career_state.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <sstream>

namespace
{
constexpr float k_showroom_open_angle = -0.5235987756f; // -30 degrees (matches original 0xeaa9)
constexpr float k_showroom_base_radius = 5.2f;
constexpr float k_showroom_base_y = 0.8f;
constexpr uint64_t k_turntable_window_ms = 3000;

const char* sort_mode_name(XboxQol::SortMode mode)
{
    switch (mode)
    {
    case XboxQol::SortMode::inventory: return "Inventory";
    case XboxQol::SortMode::manufacturer: return "Manufacturer";
    case XboxQol::SortMode::power: return "Power";
    case XboxQol::SortMode::weight: return "Weight";
    case XboxQol::SortMode::recent: return "Recent";
    case XboxQol::SortMode::favourites: return "Favourites";
    default: return "Inventory";
    }
}
} // namespace

void XboxQol::ensure_maker_table(Cpu& c)
{
    if (maker_table_built) return;
    // Original manufacturer catalog array at 0x416920 (per 0xbd3e0):
    // 29 inline 0x584-byte entries, each holding uint16_t model IDs starting at +6, terminated by 0xffff.
    for (unsigned maker = 0; maker < 29; ++maker)
    {
        const uint32_t models_addr = 0x416926u + maker * 0x584u;
        for (unsigned i = 0; i < 0x15fu; ++i)
        {
            const uint16_t model = c.rd16(models_addr + i * 2u);
            if (model == 0xffffu) break;
            if (model < model_makers.size() && model_makers[model] == 0xff)
                model_makers[model] = uint8_t(maker);
        }
    }
    // Restored Opel dealership models (Astra Coupe Turbo = 91, Speedster = 92).
    model_makers[91] = 29u;
    model_makers[92] = 29u;
    maker_table_built = true;
}

XboxQol::CarSpecs XboxQol::read_car_specs(Cpu& c, uint16_t model)
{
    CarSpecs s{};
    if (model >= 200) return s;
    ensure_maker_table(c);
    s.maker = model_makers[model];
    const uint32_t spec_base = c.rd32(0x42ede0);
    if (spec_base)
    {
        const uint32_t row = spec_base + uint32_t(model) * 0x18u;
        const int16_t torque_raw = int16_t(c.rd16(row + 0x10u));
        const float torque_scale = c.rdf32(0x2b2788);
        s.torque_tenths = int(float(torque_raw) * (torque_scale > 0.f ? torque_scale : 1.f));
        s.drive = c.rd8(row + 0x12u);
        s.price = uint32_t(c.rd16(row + 0x14u)) * 1000u;
    }
    const uint32_t car_ptr = c.rd32(0x2adc50u + uint32_t(model) * 4u);
    if (car_ptr)
    {
        s.power_raw = int(c.rd16(car_ptr + 2u));
        const float power_scale = c.rdf32(0x2b2790);
        s.power_disp = int(float(s.power_raw) * (power_scale > 0.f ? power_scale : 1.f));
        s.mass_kg = int(c.rd16(car_ptr + 0x38u));
    }
    return s;
}

void XboxQol::apply_garage_sort(Cpu& c, uint32_t order_addr, uint32_t row_addr, uint32_t obj_id)
{
    const uint32_t count = c.rd16(0x4e4488);
    if (count == 0 || count > 351) return;

    // Remember which career slot is currently highlighted before re-sorting.
    uint32_t current_row = c.rd32(row_addr);
    if (current_row >= count) current_row = 0;
    uint16_t highlighted_slot = c.rd16(order_addr + current_row * 2u);
    if (highlighted_slot >= count) highlighted_slot = uint16_t(current_row);

    struct Entry
    {
        uint16_t slot;
        uint16_t model;
        CarSpecs specs;
        bool fav;
        unsigned recent;
    };
    std::vector<Entry> entries;
    entries.reserve(count);
    for (uint16_t slot = 0; slot < count; ++slot)
    {
        const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
        entries.push_back({slot, model, read_car_specs(c, model), prefs.is_favourite(model), prefs.recent_rank(model)});
    }

    std::stable_sort(entries.begin(), entries.end(), [&](const Entry& a, const Entry& b) {
        switch (sort_mode)
        {
        case SortMode::inventory:
            return a.slot < b.slot;
        case SortMode::manufacturer:
            if (a.specs.maker != b.specs.maker) return a.specs.maker < b.specs.maker;
            if (a.model != b.model) return a.model < b.model;
            return a.slot < b.slot;
        case SortMode::power:
            if (a.specs.power_disp != b.specs.power_disp) return a.specs.power_disp > b.specs.power_disp;
            return a.slot < b.slot;
        case SortMode::weight:
            if (a.specs.mass_kg != b.specs.mass_kg) return a.specs.mass_kg < b.specs.mass_kg;
            return a.slot < b.slot;
        case SortMode::recent:
            if (a.recent != b.recent) return a.recent < b.recent;
            return a.slot < b.slot;
        case SortMode::favourites:
            if (a.fav != b.fav) return a.fav > b.fav;
            if (a.specs.maker != b.specs.maker) return a.specs.maker < b.specs.maker;
            return a.slot < b.slot;
        default:
            return a.slot < b.slot;
        }
    });

    uint32_t new_row = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        c.wr16(order_addr + i * 2u, entries[i].slot);
        if (entries[i].slot == highlighted_slot) new_row = i;
    }
    c.wr32(row_addr, new_row);

    last_sorted_obj = obj_id;
    last_sorted_count = count;
    last_sorted_mode = sort_mode;
    last_sorted_fav_version = favourites_version;
}

void XboxQol::update_garage_hud(Cpu& c, uint32_t order_addr, uint32_t row_addr, bool is_dealer_sell)
{
    const uint32_t count = c.rd16(0x4e4488);
    if (count == 0 || count > 351) return;
    const uint32_t row = (std::min)(c.rd32(row_addr), count - 1u);
    const uint16_t slot = c.rd16(order_addr + row * 2u);
    const uint16_t model = slot < count ? c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u) : 0xffffu;
    const bool fav = model < 0xffffu && prefs.is_favourite(model);

    std::ostringstream ss;
    ss << (is_dealer_sell ? "Sell Sort: " : "Garage Sort: ")
       << sort_mode_name(sort_mode) << " (" << (unsigned(sort_mode) + 1) << "/6)";
    if (fav) ss << "  |  * FAVOURITE";

    std::lock_guard guard(lock);
    overlay.garage_bar = ss.str();
    overlay.garage_favourite = fav;
}

void XboxQol::update_showroom_comparison(Cpu& c, uint32_t shop_obj)
{
    const uint16_t owned = c.rd16(0x4e4488);
    const uint32_t catalog = c.rd32(shop_obj + 0x324u);
    const uint32_t idx = c.rd32(shop_obj + 0x2e4u);
    if (!owned || !catalog || idx >= 351)
    {
        std::lock_guard guard(lock);
        overlay.comparison.visible = false;
        return;
    }
    const uint16_t shop_model = c.rd16(catalog + 6u + idx * 2u);
    const uint16_t active_slot = c.rd16(0x4e448a);
    if (shop_model == 0xffffu || active_slot >= owned)
    {
        std::lock_guard guard(lock);
        overlay.comparison.visible = false;
        return;
    }
    const uint16_t active_model = c.rd16(0x4e4712u + uint32_t(active_slot) * 0x2a0u);
    const auto shop_specs = read_car_specs(c, shop_model);
    const auto active_specs = read_car_specs(c, active_model);

    XboxQolComparison cmp{};
    cmp.visible = true;
    cmp.shop_power = shop_specs.power_disp;
    cmp.active_power = active_specs.power_disp;
    cmp.shop_torque_tenths = shop_specs.torque_tenths;
    cmp.active_torque_tenths = active_specs.torque_tenths;
    cmp.shop_weight = shop_specs.mass_kg;
    cmp.active_weight = active_specs.mass_kg;
    cmp.shop_drive = shop_specs.drive;
    cmp.active_drive = active_specs.drive;
    const bool jp_units = (c.rd32(0x523250) == 6);
    cmp.is_ps_unit = jp_units;
    cmp.is_lbft_unit = !jp_units;

    std::lock_guard guard(lock);
    overlay.comparison = cmp;
}

float XboxQol::active_turntable_yaw()
{
    // Return the single guest-frame-latched yaw set by update_showroom_camera() so every
    // draw in the frame (mirrored car, reflection mask, shadow, live car, railing, and
    // circular tiled floor) rotates in exact lockstep with zero wall-clock or thread races.
    std::lock_guard guard(lock);
    if (!turntable_world_active)
        return 0.f;
    return turntable_world_yaw;
}

void XboxQol::rotate_world_matrix_y(Cpu& c, uint32_t world_matrix_addr, float yaw)
{
    if (std::abs(yaw) < 1e-6f) return;
    // Post-multiply row-vector D3D8 world matrix M by Sega GT's Y-rotation matrix Ry(yaw)
    // matching 0x13810 so every part (including translated wheels) rotates in lockstep around world Y=0.
    auto* m = reinterpret_cast<float*>(c.host(world_matrix_addr));
    const float cy = std::cos(yaw);
    const float sy = std::sin(yaw);
    for (int r = 0; r < 4; ++r)
    {
        const float x = m[r * 4 + 0];
        const float z = m[r * 4 + 2];
        m[r * 4 + 0] = x * cy + z * sy;
        m[r * 4 + 2] = -x * sy + z * cy;
    }
}

void XboxQol::apply_turntable_world_transform(Cpu& c, uint32_t world_matrix_addr, uint32_t caller_16f8a0)
{
    if (c.rd32(0x51fc60u) >= 3u)
    {
        std::lock_guard guard(lock);
        turntable_world_active = false;
        turntable_world_yaw = 0.f;
        showroom_active_ms = 0;
        showroom_room_ms = 0;
        return;
    }
    const uint64_t now = SDL_GetTicks();
    if (caller_16f8a0 == 0x5ddbau)
    {
        // 0x5dbe0 pass 3 draws the stationary showroom building (0x5721a8: walls, pillars,
        // ceiling, outer floor) and queues the tiled floor (0x572198 via 0x5d070).
        // Refresh showroom activity here, but do NOT rotate 0x5ddba itself so the room stays stationary.
        std::lock_guard guard(lock);
        showroom_room_ms = now;
        return;
    }

    const float yaw = active_turntable_yaw();
    if (std::abs(yaw) < 1e-6f) return;

    // Exact fresh world-matrix submission sites for the showroom turntable assembly.
    // Surrounding showroom building (0x5ddba -> 0x5721a8), envmap walls/ceiling (0x5dd24, 0x5dca1),
    // and deferred replays (0x3f204 sorted car queue, 0x172690) are excluded so the room stays
    // stationary and deferred draws never rotate twice.
    // Showroom floor (0x572198 / asset 0x2914) and contact shadow (0x572188 / asset 0x2912) are
    // rotated per-material inside begin_material_draw / transparent_material_draw so pass 0x13
    // (0x7a4ca / 0x16262a) and pass 0x14 (0x5d070) apply the exact same 1x rotation even across
    // NV2A pushbuffer ring-wrap bailouts in sega_draw_material_list (0x172b50).
    bool is_turntable_part = false;
    switch (caller_16f8a0)
    {
    case 0x50493u: // 0x50420 pass 0x14: circular platform rim, railing/bars & restricted-car signs (0x572190)
    case 0x7a417u: // 0x7a2c0 pass 0x13: mirrored car root
    case 0x16259cu: // 0x162330 pass 0x13: mirrored car root
    case 0x3f8eau: // 0x3f850: mirrored car body
    case 0x3f993u: // 0x3f850: mirrored car wing
    case 0x3fad4u: // 0x3f850: mirrored car caliper
    case 0x3fb01u: // 0x3f850: mirrored car wheel
    case 0x329e2u: // 0x32910: live car body
    case 0x32a6au: // 0x32910: live car wing
    case 0x3fd49u: // 0x3fc90: live car caliper
    case 0x3fd6fu: // 0x3fc90: live car wheel
    case 0x40728u: // 0x40600 pass 0x14: live car underbody blob shadow (0x55e970)
    case 0x407b7u: // 0x40600 pass 0x14: live car projected shadow quad (0x4bba0c / 0x4bba10)
        is_turntable_part = true;
        break;
    default:
        break;
    }
    if (!is_turntable_part) return;

    rotate_world_matrix_y(c, world_matrix_addr, yaw);
}

void XboxQol::update_showroom_camera(Cpu& c)
{
    const uint32_t caller = c.rd32(c.r[4]);
    if (caller < 0x8ed50u || caller > 0x90290u) return;
    const uint32_t cam = c.r[6];
    if (!cam) return;

    const uint64_t now = SDL_GetTicks();
    bool in_turntable_scene = false;
    bool use_turntable = false;
    bool inspect_on = false;
    bool ui_hidden = false;
    float phase = 0.f;
    float zoom = 1.f;
    {
        std::lock_guard guard(lock);
        const bool in_shop = showroom_active_ms && (now - showroom_active_ms <= k_turntable_window_ms);
        const bool in_room = showroom_room_ms && (now - showroom_room_ms <= k_turntable_window_ms);
        in_turntable_scene = (c.rd32(0x51fc60u) < 3u) && (in_shop || in_room);
        use_turntable = in_turntable_scene && settings.car_shop_turntable;
        inspect_on = settings.showroom_inspect;
        ui_hidden = showroom_ui_hidden || idle_alpha < 0.5f;
        phase = turntable_phase;
        zoom = inspect_on ? showroom_zoom : 1.f;
        if (!in_turntable_scene || !use_turntable)
        {
            turntable_world_active = false;
            turntable_world_yaw = 0.f;
        }
    }

    if (!in_turntable_scene || (!use_turntable && !inspect_on))
        return;

    const uint32_t mode = c.rd32(cam + 0x720u);

    // Showroom camera modes: 0x23 (showroom orbit), 0x2d/0x2e (New Car Shop), 0x2f/0x30 (car select showroom), 0x27..0x2c (angles).
    if (mode != 0x23u && (mode < 0x27u || mode > 0x30u))
    {
        std::lock_guard guard(lock);
        turntable_world_active = false;
        turntable_world_yaw = 0.f;
        return;
    }

    // Fixed camera when turntable is enabled (the car, circular floor, railing/fence,
    // signs, reflection and shadow rotate together while the room walls stay stationary);
    // orbit camera when turntable is disabled and inspection controls are enabled.
    const float cam_angle = use_turntable ? k_showroom_open_angle : (k_showroom_open_angle + phase);
    {
        std::lock_guard guard(lock);
        turntable_world_active = use_turntable;
        turntable_world_yaw = use_turntable ? -phase : 0.f;
    }

    // Match original 0x8f1a0 case 0x2d/0x2e framing: native radius 0x2b43c8 (5.2),
    // eye height 0x29b1d0 (0.8), target Y from 0x423fa0 + mode*0x1c, and target XZ
    // offset 0x29ade0 (0.2) at angle - 90 deg (original 0x1aaa9 / 0x29b1b0 = 0.75)
    // so the car sits beside the left menu (centered when UI is hidden).
    const float native_r = c.rdf32(0x2b43c8u);
    const float native_y = c.rdf32(0x29b1d0u);
    const float native_ty = c.rdf32(0x423fa0u + mode * 0x1cu);
    const float offset_r = ui_hidden ? 0.f : c.rdf32(0x29ade0u);
    const float radius = (native_r > 1.f ? native_r : k_showroom_base_radius) * zoom;
    const float ty = native_ty;
    const float eye_y = ty + ((native_y > 0.1f ? native_y : k_showroom_base_y) - ty) * (0.55f + 0.45f * zoom);
    const float offset_angle = cam_angle - 1.570796327f; // -90 deg (matches 0x1aaa9 - 0xeaa9 = -0x4000)
    const float tx = offset_r * std::sin(offset_angle);
    const float tz = offset_r * std::cos(offset_angle);
    const float ex = tx + radius * std::sin(cam_angle);
    const float ez = tz + radius * std::cos(cam_angle);

    c.wrf32(cam + 0x10u, ex);
    c.wrf32(cam + 0x14u, eye_y);
    c.wrf32(cam + 0x18u, ez);
    c.wrf32(cam + 0x9acu, tx);
    c.wrf32(cam + 0x9b0u, ty);
    c.wrf32(cam + 0x9b4u, tz);
    // 0x2fa90 receives (eye - target) on stack: [esp+4]=dx, [esp+8]=dy, [esp+12]=dz.
    c.wrf32(c.r[4] + 4u, ex - tx);
    c.wrf32(c.r[4] + 8u, eye_y - ty);
    c.wrf32(c.r[4] + 12u, ez - tz);
}

void XboxQol::record_goods_deferred_material(uint32_t material)
{
    if (!goods_cull_override_active || !material) return;
    for (size_t i = 0; i < goods_deferred_material_count; ++i)
        if (goods_deferred_materials[i] == material) return;
    if (goods_deferred_material_count < goods_deferred_materials.size())
        goods_deferred_materials[goods_deferred_material_count++] = material;
}

bool XboxQol::should_disable_goods_culling(uint32_t caller, uint32_t material) const
{
    if (goods_cull_override_active) return true;
    if (caller != 0x1719a0u || !material) return false;
    for (size_t i = 0; i < goods_deferred_material_count; ++i)
        if (goods_deferred_materials[i] == material) return true;
    return false;
}

