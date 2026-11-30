#include "qol/xbox_qol.h"
#include "input/game_input.h"
#include "app/graphics_settings.h"
#include "app/package_paths.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <numeric>
#include <ostream>
#include <sstream>
#include <unordered_set>
#include <windows.h>

namespace host = sgt::host;
namespace fs = std::filesystem;

namespace
{
constexpr float k_tau = 6.28318530718f;
constexpr float k_idle_threshold_s = 10.f;
constexpr float k_idle_fade_out_s = 1.2f;
constexpr float k_idle_fade_in_s = 0.25f;
constexpr float k_turntable_rad_per_s = k_tau / 60.f;
constexpr float k_manual_rotate_rad_per_s = 1.35f;
constexpr float k_zoom_speed_per_s = 0.75f;
constexpr float k_zoom_min = 0.76f;
constexpr float k_zoom_max = 1.48f;
constexpr float k_showroom_open_angle = -0.5235987756f; // -30 degrees (matches original 0xeaa9)
constexpr float k_showroom_base_radius = 5.2f;
constexpr float k_showroom_base_y = 0.8f;
constexpr uint64_t k_active_window_ms = 500;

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

bool report_has_activity(const std::array<uint8_t, 18>& r)
{
    if (r[0] != 0) return true;
    for (unsigned i = 2; i < 10; ++i)
        if (r[i] > 32) return true;
    for (unsigned i = 0; i < 4; ++i)
    {
        int16_t axis = 0;
        std::memcpy(&axis, r.data() + 10 + i * 2, 2);
        if (std::abs(int(axis)) > 7000) return true;
    }
    return false;
}

bool report_has_wake_button(const std::array<uint8_t, 18>& r)
{
    if (r[0] != 0) return true;
    for (unsigned i = 2; i < 8; ++i)
        if (r[i] > 32) return true;
    return false;
}

float smoothstep(float t)
{
    t = std::clamp(t, 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

int16_t read_axis(const std::array<uint8_t, 18>& r, unsigned idx)
{
    int16_t v = 0;
    std::memcpy(&v, r.data() + 10 + idx * 2, 2);
    return v;
}
}

void XboxQol::Preferences::load()
{
    if (loaded) return;
    loaded = true;
    file = host::cache_directory() / "userdata" / "quality-of-life.ini";
    std::ifstream in(file);
    if (!in) return;
    std::string header;
    if (!std::getline(in, header) || header != "SGTQOL1") return;
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty()) continue;
        std::istringstream ss(line);
        std::string key;
        ss >> key;
        if (key == "brand")
        {
            uint32_t v = 0;
            if (ss >> v) shop_brand = v;
        }
        else if (key == "garage")
        {
            uint32_t v = 0;
            if (ss >> v) garage_menu = v;
        }
        else if (key == "shop")
        {
            uint32_t maker = 0, model = 0, paint = 0;
            if (ss >> maker >> model >> paint)
                shop_cars[maker] = {uint16_t(model), uint8_t(paint)};
        }
        else if (key == "favourite")
        {
            uint32_t model = 0;
            if (ss >> model && model < 0xffff)
                favourites.insert(uint16_t(model));
        }
        else if (key == "recent")
        {
            uint32_t model = 0;
            if (ss >> model && model < 0xffff &&
                std::find(recent.begin(), recent.end(), uint16_t(model)) == recent.end())
                recent.push_back(uint16_t(model));
        }
    }
}

void XboxQol::Preferences::save() const
{
    if (file.empty()) return;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path temp = file.wstring() + L".writing";
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << "SGTQOL1\n";
    out << "brand " << shop_brand << "\n";
    out << "garage " << garage_menu << "\n";
    for (const auto& [maker, choice] : shop_cars)
        out << "shop " << maker << " " << choice.model << " " << unsigned(choice.paint) << "\n";
    for (uint16_t model : favourites)
        out << "favourite " << model << "\n";
    for (uint16_t model : recent)
        out << "recent " << model << "\n";
    out.close();
    if (!out) return;
    MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

bool XboxQol::Preferences::is_favourite(uint16_t model) const
{
    return favourites.find(model) != favourites.end();
}

bool XboxQol::Preferences::toggle_favourite(uint16_t model)
{
    auto it = favourites.find(model);
    if (it != favourites.end())
    {
        favourites.erase(it);
        save();
        return false;
    }
    favourites.insert(model);
    save();
    return true;
}

void XboxQol::Preferences::mark_recent(uint16_t model)
{
    if (model >= 0xffff) return;
    recent.erase(std::remove(recent.begin(), recent.end(), model), recent.end());
    recent.insert(recent.begin(), model);
    if (recent.size() > 64) recent.resize(64);
    save();
}

unsigned XboxQol::Preferences::recent_rank(uint16_t model) const
{
    const auto it = std::find(recent.begin(), recent.end(), model);
    return it == recent.end() ? 0xffffu : unsigned(it - recent.begin());
}

XboxQol::XboxQol(SDL_Renderer* renderer, bool automated)
    : renderer(renderer), automated(automated)
{
    model_makers.fill(0xff);
    prefs.load();
    last_activity_ms = SDL_GetTicks();
    last_sample_ms = last_activity_ms;
}

std::string XboxQol::prompt_label(const char* xbox, const char* ps, const char* kb) const
{
    if (host::active_prompt_style == host::PromptStyle::playstation) return ps;
    if (host::active_prompt_style == host::PromptStyle::xbox) return xbox;
    return kb;
}

void XboxQol::sample_host(const std::array<uint8_t, 18>& port0_report, bool window_focused)
{
    std::lock_guard guard(lock);
    const uint64_t now = SDL_GetTicks();
    const float dt = last_sample_ms ? std::clamp(float(now - last_sample_ms) / 1000.f, 0.f, 0.1f) : 0.f;
    last_sample_ms = now;
    focused = window_focused;
    prev_report = raw_report;
    raw_report = port0_report;

    if (renderer)
    {
        settings.hide_idle_ui = host::renderer_hide_car_scene_ui_on_idle(renderer);
        settings.showroom_inspect = host::renderer_qol(renderer, "showroom_inspection_controls");
        settings.car_shop_turntable = host::renderer_car_shop_turntable(renderer);
        settings.shop_comparison = host::renderer_qol(renderer, "shop_car_comparison");
        settings.goods_360 = host::renderer_goods_preview_360_rotation(renderer);
        settings.garage_sort = host::renderer_qol(renderer, "garage_sorting_favourites");
        settings.remember_menus = host::renderer_qol(renderer, "remember_menu_selections");
    }

    const bool active_input = report_has_activity(port0_report);
    const bool wake_btn = report_has_wake_button(port0_report);
    if (active_input) last_activity_ms = now;

    // 1. Car-scene Idle UI fade (Main Menu, Career Garage, My Garage, New Car Shop, Dealer Sell).
    const bool idle_screen = !automated && settings.hide_idle_ui && focused &&
                             idle_eligible_ms && (now - idle_eligible_ms <= k_active_window_ms);
    if (!idle_screen)
    {
        idle_alpha = 1.f;
        idle_wake_latch = false;
        idle_was_active = false;
        last_activity_ms = now;
    }
    else
    {
        if (!idle_was_active)
        {
            idle_was_active = true;
            last_activity_ms = now;
        }
        const float idle_s = float(now - last_activity_ms) / 1000.f;
        if (idle_s >= k_idle_threshold_s)
        {
            const float target = 1.f - smoothstep((idle_s - k_idle_threshold_s) / k_idle_fade_out_s);
            idle_alpha = (std::min)(idle_alpha, target);
        }
        else
        {
            if (idle_alpha < 0.99f)
            {
                if (active_input) idle_wake_latch = true;
                idle_alpha = (std::min)(1.f, idle_alpha + dt / k_idle_fade_in_s);
            }
        }
        if (idle_wake_latch && !active_input && idle_alpha >= 0.99f)
            idle_wake_latch = false;
    }

    // 2. Showroom inspection / turntable controls (circular turntable showroom scenes only;
    // My Garage stays on its native fixed interior cameras so it never clips through garage walls).
    const bool in_showroom = showroom_active_ms && (now - showroom_active_ms <= k_active_window_ms);
    const bool in_showroom_room = showroom_room_ms && (now - showroom_room_ms <= k_active_window_ms);
    const bool in_turntable_scene = in_showroom || in_showroom_room;
    const bool in_sell = sell_active_ms && (now - sell_active_ms <= k_active_window_ms);
    const bool in_change_car = change_car_active_ms && (now - change_car_active_ms <= k_active_window_ms);
    const bool in_showroom_controls =
        !in_sell &&
        ((showroom_controls_ms && (now - showroom_controls_ms <= k_active_window_ms)) ||
         (in_showroom_room && !in_showroom));
    const bool in_sell_turntable = in_sell && in_showroom_room;
    const bool inspect_active =
        in_turntable_scene && (settings.showroom_inspect || settings.car_shop_turntable);

    const bool x_down = port0_report[4] > 32;
    const bool y_down = port0_report[5] > 32;
    const bool lb_down = port0_report[7] > 32;
    const bool rb_down = port0_report[6] > 32;

    if (!inspect_active)
    {
        showroom_ui_hidden = false;
        showroom_wake_latch = false;
        turntable_world_active = false;
        turntable_world_yaw = 0.f;
    }
    else
    {
        const bool interactive_controls = settings.showroom_inspect && (in_showroom_controls || in_sell_turntable);
        if (interactive_controls)
        {
            if (x_down && !prev_x_down)
                turntable_paused = !turntable_paused;

            if (in_showroom_controls)
            {
                const int16_t lsx = read_axis(port0_report, 0);
                const int16_t lsy = read_axis(port0_report, 1);
                const bool lstick_active = std::abs(int(lsx)) > 7000 || std::abs(int(lsy)) > 7000;
                if (y_down && !prev_y_down)
                {
                    showroom_ui_hidden = !showroom_ui_hidden;
                    if (!showroom_ui_hidden) showroom_wake_latch = true;
                }
                else if (showroom_ui_hidden &&
                         (port0_report[0] || port0_report[2] > 32 || port0_report[3] > 32 || lstick_active))
                {
                    showroom_ui_hidden = false;
                    showroom_wake_latch = true;
                }
            }
            else
            {
                showroom_ui_hidden = false;
            }
            if (showroom_wake_latch && !wake_btn && !active_input)
                showroom_wake_latch = false;

            // Rotation: Right Stick X (always) + LB/RB where garage sort does not claim LB/RB.
            float rot_input = 0.f;
            const float rsx = float(read_axis(port0_report, 2)) / 32767.f;
            if (std::abs(rsx) > 0.18f) rot_input += (rsx - std::copysign(0.18f, rsx)) / 0.82f;
            const bool sort_claims_shoulders = in_sell && settings.garage_sort;
            if (!sort_claims_shoulders)
            {
                if (lb_down) rot_input -= 1.f;
                if (rb_down) rot_input += 1.f;
            }
            if (std::abs(rot_input) > 0.01f)
            {
                const float delta = rot_input * k_manual_rotate_rad_per_s * dt;
                turntable_phase = std::remainder(turntable_phase + delta, k_tau);
            }
            else if (!turntable_paused)
            {
                turntable_phase = std::remainder(turntable_phase + k_turntable_rad_per_s * dt, k_tau);
            }

            // Zoom: LT zooms out, RT zooms in.
            const float lt = float(port0_report[8]) / 255.f;
            const float rt = float(port0_report[9]) / 255.f;
            const float zoom_delta = (lt > 0.12f ? lt : 0.f) - (rt > 0.12f ? rt : 0.f);
            if (std::abs(zoom_delta) > 0.01f)
                showroom_zoom = std::clamp(showroom_zoom + zoom_delta * k_zoom_speed_per_s * dt, k_zoom_min, k_zoom_max);
        }
        else if (in_turntable_scene && (settings.car_shop_turntable || settings.showroom_inspect))
        {
            // Keep turntable rotating smoothly behind confirmation/info dialogs (or when inspect is off).
            showroom_ui_hidden = false;
            if (!turntable_paused || !settings.showroom_inspect)
                turntable_phase = std::remainder(turntable_phase + k_turntable_rad_per_s * dt, k_tau);
            if (!settings.showroom_inspect)
                showroom_zoom = 1.f;
        }
    }

    // 3. Queue rising edges for garage sort & favourite (consumed race-free on guest thread).
    if ((in_change_car || in_sell) && settings.garage_sort)
    {
        if (lb_down && !prev_lb_down) --pending_sort_delta;
        if (rb_down && !prev_rb_down) ++pending_sort_delta;
        if (y_down && !prev_y_down) pending_toggle_fav = true;
    }
    else
    {
        pending_sort_delta = 0;
        pending_toggle_fav = false;
    }

    prev_x_down = x_down;
    prev_y_down = y_down;
    prev_lb_down = lb_down;
    prev_rb_down = rb_down;

    refresh_overlay_locked(now);
}

void XboxQol::mask_guest_input(unsigned port, std::array<uint8_t, 18>& report)
{
    if (port != 0) return;
    std::lock_guard guard(lock);
    const uint64_t now = SDL_GetTicks();

    // Swallow inputs that wake hidden/idle UI so they never trigger confirm/buy/back or move cursors.
    if (idle_alpha < 0.99f || idle_wake_latch || showroom_ui_hidden || showroom_wake_latch)
    {
        report[0] = 0;
        for (unsigned i = 2; i < 18; ++i)
            report[i] = 0;
        return;
    }

    const bool in_showroom = showroom_active_ms && (now - showroom_active_ms <= k_active_window_ms);
    const bool in_showroom_room = showroom_room_ms && (now - showroom_room_ms <= k_active_window_ms);
    const bool in_sell = sell_active_ms && (now - sell_active_ms <= k_active_window_ms);
    const bool in_change_car = change_car_active_ms && (now - change_car_active_ms <= k_active_window_ms);
    const bool in_showroom_controls =
        !in_sell &&
        ((showroom_controls_ms && (now - showroom_controls_ms <= k_active_window_ms)) ||
         (in_showroom_room && !in_showroom));
    const bool in_sell_turntable = in_sell && in_showroom_room;

    if (in_showroom_controls && settings.showroom_inspect)
    {
        report[4] = 0; // X (pause turntable)
        report[5] = 0; // Y (hide UI)
        report[6] = 0; // RB (rotate)
        report[7] = 0; // LB (rotate)
        report[8] = 0; // LT (zoom out — prevents opening original detail sheet at 0x4e4e7)
        report[9] = 0; // RT (zoom in)
    }

    if ((in_change_car || in_sell) && settings.garage_sort)
    {
        report[5] = 0; // Y (toggle favourite)
        report[6] = 0; // RB (cycle sort mode)
        report[7] = 0; // LB (cycle sort mode)
    }

    if (in_sell_turntable && settings.showroom_inspect)
    {
        report[4] = 0; // X (pause turntable)
        report[8] = 0; // LT (zoom out)
        report[9] = 0; // RT (zoom in)
        if (!settings.garage_sort)
        {
            report[6] = 0; // RB (rotate)
            report[7] = 0; // LB (rotate)
        }
    }
}

void XboxQol::set_action_prompt(const char* action_tag, bool active, uint64_t now_ms)
{
    std::lock_guard guard(lock);
    if (std::strcmp(action_tag, "unused_cars") == 0)
        unused_prompt_ms = active ? now_ms : 0;
    else if (std::strcmp(action_tag, "quick_retry") == 0)
        retry_prompt_ms = active ? now_ms : 0;
    refresh_overlay_locked(now_ms);
}

float XboxQol::ui_alpha() const
{
    std::lock_guard guard(lock);
    return overlay.ui_alpha;
}

XboxQolOverlay XboxQol::overlay_snapshot() const
{
    std::lock_guard guard(lock);
    return overlay;
}

void XboxQol::refresh_overlay_locked(uint64_t now)
{
    const bool in_showroom = showroom_active_ms && (now - showroom_active_ms <= k_active_window_ms);
    const bool in_showroom_room = showroom_room_ms && (now - showroom_room_ms <= k_active_window_ms);
    const bool in_sell = sell_active_ms && (now - sell_active_ms <= k_active_window_ms);
    const bool in_change_car = change_car_active_ms && (now - change_car_active_ms <= k_active_window_ms);
    const bool in_showroom_controls =
        !in_sell &&
        ((showroom_controls_ms && (now - showroom_controls_ms <= k_active_window_ms)) ||
         (in_showroom_room && !in_showroom));
    const bool in_sell_turntable = in_sell && in_showroom_room;
    const bool in_unused_prompt = unused_prompt_ms && (now - unused_prompt_ms <= k_active_window_ms);
    const bool in_retry_prompt = retry_prompt_ms && (now - retry_prompt_ms <= k_active_window_ms);

    const float manual_alpha = (in_showroom_controls && showroom_ui_hidden) ? 0.f : 1.f;
    overlay.ui_alpha = (std::min)(idle_alpha, manual_alpha);

    if (!in_showroom || !settings.shop_comparison || overlay.ui_alpha <= 0.01f)
        overlay.comparison.visible = false;

    if (!in_change_car && !in_sell)
    {
        overlay.garage_bar.clear();
        overlay.garage_favourite = false;
    }

    overlay.hint.clear();
    if (overlay.ui_alpha <= 0.01f) return;

    const std::string btn_x = prompt_label("X", "Square", "U");
    const std::string btn_y = prompt_label("Y", "Triangle", "I");
    const std::string btn_lbrb = prompt_label("LB/RB", "L1/R1", "Q/E");
    const std::string btn_ltrt = prompt_label("LT/RT", "L2/R2", "Z/C");

    if (in_showroom_controls && settings.showroom_inspect)
    {
        overlay.hint = "[" + btn_x + "] " + (turntable_paused ? "Resume" : "Pause") +
                       "   [" + btn_y + "] Hide UI   [" + btn_lbrb + "] Rotate   [" + btn_ltrt + "] Zoom";
    }
    else if (in_sell && (settings.garage_sort || (in_sell_turntable && settings.showroom_inspect)))
    {
        std::string h;
        if (settings.garage_sort)
            h += "[" + btn_lbrb + "] Sort   [" + btn_y + "] Favourite";
        if (in_sell_turntable && settings.showroom_inspect)
        {
            if (!h.empty()) h += "   ";
            h += "[" + btn_x + "] " + (turntable_paused ? "Resume" : "Pause");
            if (!settings.garage_sort) h += "   [" + btn_lbrb + "] Rotate";
            h += "   [" + btn_ltrt + "] Zoom";
        }
        overlay.hint = std::move(h);
    }
    else if (in_change_car && settings.garage_sort)
    {
        overlay.hint = "[" + btn_lbrb + "] Sort   [" + btn_y + "] Favourite";
    }
    else if (in_unused_prompt)
    {
        overlay.hint = "[" + btn_x + "] Unreleased & unfinished";
    }
    else if (in_retry_prompt)
    {
        overlay.hint = "[" + btn_x + "] Quick retry";
    }
}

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

void XboxQol::apply_turntable_world_transform(Cpu& c, uint32_t world_matrix_addr, uint32_t caller_16f8a0)
{
    const uint64_t now = SDL_GetTicks();
    static const bool trace_tt = std::getenv("SGT_TRACE_TURNTABLE") != nullptr;
    if (caller_16f8a0 == 0x5ddbau)
    {
        // 0x5dbe0 pass 3 draws the circular display floor (10516) and queues the safety railing/fence (10515).
        std::lock_guard guard(lock);
        showroom_room_ms = now;
        if (trace_tt)
        {
            static std::unordered_set<uint32_t> dumped_models;
            auto dump_model = [&](const char* tag, uint32_t slot_addr)
            {
                const uint32_t mptr = c.rd32(slot_addr);
                if (!mptr || !dumped_models.insert(mptr).second) return;
                const int32_t mcnt = int32_t(c.rd32(mptr + 0x24u));
                const uint32_t marr = c.rd32(mptr + 0x28u);
                std::fprintf(stderr, "[TT_MESH] %s (0x%x) ptr=0x%x mats=%d\n", tag, slot_addr, mptr, mcnt);
                for (int32_t i = 0; i < mcnt && i < 64; ++i)
                {
                    const uint32_t mat = marr + uint32_t(i) * 0xe8u;
                    const uint32_t fl = c.rd32(mat + 4u);
                    const float sx = c.rdf32(mat + 8u), sy = c.rdf32(mat + 12u), sz = c.rdf32(mat + 16u), sr = c.rdf32(mat + 20u);
                    const uint32_t tex0 = c.rd32(mat + 0x94u);
                    const int32_t rcnt = int32_t(c.rd32(mat + 0x78u));
                    const uint32_t rtab = c.rd32(mat + 0x7cu);
                    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f, minz = 1e9f, maxz = -1e9f, minr = 1e9f, maxr = 0.f;
                    int vseen = 0;
                    for (int32_t k = 0; k < rcnt && k < 32; ++k)
                    {
                        const uint32_t rec = rtab + uint32_t(k) * 0x48u;
                        const bool alt = c.rd32(rec + 0x14u) == 0xffffffffu;
                        const uint32_t vb_obj = c.rd32(rec + (alt ? 0x38u : 0x20u));
                        const uint32_t ib_obj = c.rd32(rec + (alt ? 0x3cu : 0x24u));
                        const uint32_t stride = c.rd32(rec + 0x2cu);
                        const uint32_t prims = c.rd32(rec + 0x34u);
                        const uint32_t istart = alt ? 0u : c.rd32(rec + 0x18u);
                        if (!vb_obj || !ib_obj || stride < 12 || stride > 128) continue;
                        const uint32_t vdata = c.rd32(vb_obj + 0xcu);
                        const uint32_t idata = c.rd32(ib_obj + 0xcu);
                        if (!vdata || !idata) continue;
                        const uint32_t icnt = prims + 2u;
                        for (uint32_t j = 0; j < icnt && j < 40000u; ++j)
                        {
                            const uint16_t vi = c.rd16(idata + (istart + j) * 2u);
                            const uint32_t va = vdata + uint32_t(vi) * stride;
                            const float x = c.rdf32(va) * 0.1f, y = c.rdf32(va + 4u) * 0.1f, z = c.rdf32(va + 8u) * 0.1f;
                            minx = (std::min)(minx, x); maxx = (std::max)(maxx, x);
                            miny = (std::min)(miny, y); maxy = (std::max)(maxy, y);
                            minz = (std::min)(minz, z); maxz = (std::max)(maxz, z);
                            const float rr = std::sqrt(x * x + z * z);
                            minr = (std::min)(minr, rr); maxr = (std::max)(maxr, rr);
                            ++vseen;
                        }
                    }
                    std::fprintf(stderr, "  mat[%02d] fl=0x%08x tex0=0x%x recs=%d v=%d sph=(%.2f,%.2f,%.2f r=%.2f) x=[%.2f..%.2f] y=[%.2f..%.2f] z=[%.2f..%.2f] R=[%.2f..%.2f]\n",
                                 i, fl, tex0, rcnt, vseen, sx * 0.1f, sy * 0.1f, sz * 0.1f, sr * 0.1f,
                                 minx, maxx, miny, maxy, minz, maxz, minr, maxr);
                }
                std::fflush(stderr);
            };
            dump_model("ROOM_A8", 0x5721a8u);
            dump_model("FLOOR_98", 0x572198u);
            dump_model("REFL_B0", 0x5721b0u);
            dump_model("SKY_C8", 0x5721c8u);
            dump_model("SIGN_90", 0x572190u);
            dump_model("SHAD_88", 0x572188u);
        }
    }

    bool active = false;
    float yaw = 0.f;
    {
        std::lock_guard guard(lock);
        const bool in_room = showroom_room_ms && (now - showroom_room_ms <= k_active_window_ms);
        const bool in_shop = showroom_active_ms && (now - showroom_active_ms <= k_active_window_ms);
        active = turntable_world_active && (in_room || in_shop);
        yaw = turntable_world_yaw;
        if (trace_tt && (in_room || in_shop))
        {
            static std::unordered_set<uint32_t> seen_callers;
            if (seen_callers.insert(caller_16f8a0).second)
            {
                std::fprintf(stderr, "[TT_WORLD] caller=0x%x active=%d yaw=%.4f in_room=%d in_shop=%d\n",
                             caller_16f8a0, int(active), yaw, int(in_room), int(in_shop));
                std::fflush(stderr);
            }
        }
    }
    if (!active || std::abs(yaw) < 1e-6f) return;

    // Exact fresh world-matrix submission sites for the showroom turntable assembly.
    // Surrounding showroom walls (0x5dd24), ceiling/sky (0x5dca1), and deferred replays
    // (0x3f204 sorted car queue, 0x172690 deferred railing) are intentionally excluded so
    // the room stays stationary and deferred draws never rotate twice.
    bool is_turntable_part = false;
    switch (caller_16f8a0)
    {
    case 0x5ddbau: // 0x5dbe0 pass 3: circular display floor (10516) + deferred railing/fence (10515)
    case 0x50493u: // 0x50420 pass 0x14: restricted-car signs (0x572190)
    case 0x7a4cau: // 0x7a2c0 pass 0x13: circular floor reflection mask (0x2914)
    case 0x7a5aau: // 0x7a2c0 pass 3: flat contact shadow (10514)
    case 0x7a417u: // 0x7a2c0 pass 0x13: mirrored car root
    case 0x3f8eau: // 0x3f850: mirrored car body
    case 0x3f993u: // 0x3f850: mirrored car wing
    case 0x3fad4u: // 0x3f850: mirrored car caliper
    case 0x3fb01u: // 0x3f850: mirrored car wheel
    case 0x329e2u: // 0x32910: live car body
    case 0x32a6au: // 0x32910: live car wing
    case 0x3fd49u: // 0x3fc90: live car caliper
    case 0x3fd6fu: // 0x3fc90: live car wheel
        is_turntable_part = true;
        break;
    default:
        break;
    }
    if (!is_turntable_part) return;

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

void XboxQol::update_showroom_camera(Cpu& c)
{
    static const bool trace_tt = std::getenv("SGT_TRACE_TURNTABLE") != nullptr;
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
        const bool in_shop = showroom_active_ms && (now - showroom_active_ms <= k_active_window_ms);
        const bool in_room = showroom_room_ms && (now - showroom_room_ms <= k_active_window_ms);
        in_turntable_scene = in_shop || in_room;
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

    if (trace_tt)
    {
        static uint64_t last_log_ms = 0;
        if (now - last_log_ms > 500)
        {
            last_log_ms = now;
            std::fprintf(stderr,
                         "[TT_CAM] caller=0x%x cam=0x%x mode=0x%x in_tt=%d use_tt=%d inspect=%d phase=%.3f yaw=%.3f r0=0x%x r1=0x%x r3=0x%x r5=0x%x r6=0x%x r7=0x%x\n",
                         caller, cam, c.rd32(cam + 0x720u), int(in_turntable_scene), int(use_turntable), int(inspect_on),
                         phase, turntable_world_yaw, c.r[0], c.r[1], c.r[3], c.r[5], c.r[6], c.r[7]);
            std::fflush(stderr);
        }
    }

    if (!in_turntable_scene || (!use_turntable && !inspect_on))
        return;

    const uint32_t mode = c.rd32(cam + 0x720u);

    // Showroom camera modes: 0x2d/0x2e (New Car Shop), 0x2f/0x30 (car select showroom), 0x27..0x2c (angles).
    if (mode < 0x27u || mode > 0x30u)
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

void XboxQol::observe(Cpu& c, bool unused_selected, uint32_t unused_showroom, std::ostream& log)
{
    const uint64_t now = SDL_GetTicks();

    // 1. Goods 360-degree continuous preview rotation.
    if (c.eip == 0x97ca0)
    {
        const uint32_t obj = c.r[1];
        const uint32_t item = c.rd32(obj + 0x14u);
        const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
        if (item != last_goods_item)
        {
            last_goods_item = item;
            goods_degrees = 0.f;
        }
        else
        {
            goods_degrees = std::fmod(goods_degrees + 360.f / (6.f * hz), 360.f);
        }
        last_goods_ms = now;
        return;
    }
    if (c.eip == 0x9852b)
    {
        bool enabled = false;
        {
            std::lock_guard guard(lock);
            enabled = settings.goods_360;
        }
        if (enabled)
        {
            const float scale = c.rdf32(0x29ac4c) * c.rdf32(0x29ac5c);
            if (std::abs(scale) > 0.001f)
                c.st(0) = double(goods_degrees / scale);
        }
        return;
    }

    // 2. Showroom & Dealer Sell camera hook (0x2fa90).
    if (c.eip == 0x2fa90)
    {
        update_showroom_camera(c);
        return;
    }

    // 3. Track recent driven car when starting a race (0x1252b0 phase 0).
    if (c.eip == 0x1252b0)
    {
        const uint32_t task = c.r[1];
        if (c.rd32(task + 4u) == 0 && c.rd16(0x4e4488) > 0)
        {
            const uint16_t slot = c.rd16(0x4e448a);
            if (slot < c.rd16(0x4e4488))
            {
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                std::lock_guard guard(lock);
                if (settings.garage_sort) prefs.mark_recent(model);
            }
        }
        return;
    }

    // 4. Car Shop Maker Grid (0x50650): remember brand selection.
    if (c.eip == 0x50650)
    {
        const uint32_t shop = c.r[1];
        const uint32_t state = c.rd32(shop + 4u);
        bool remember = false;
        uint32_t saved_brand = 0;
        {
            std::lock_guard guard(lock);
            remember = settings.remember_menus;
            saved_brand = prefs.shop_brand;
        }
        if (shop != last_shop_grid_obj)
        {
            last_shop_grid_obj = shop;
            shop_brand_saved_for_obj = false;
            shop_brand_restore_unused = remember && saved_brand == 29 && state <= 2;
            if (remember && saved_brand < 29 && state <= 2)
                c.wr32(shop + 0x1cu, saved_brand);
        }
        if (state == 3)
        {
            const uint32_t grid = c.rd32(shop + 0x24u);
            if (grid && shop_brand_restore_unused && c.rd32(grid + 0xccu) <= 2)
            {
                shop_brand_restore_unused = false;
                if (c.rd32(grid + 0xb8u) == 30u)
                {
                    c.wr32(grid + 0x38u, 29u);
                    c.wr32(grid + 0x3cu, 29u);
                    c.wr32(grid + 0x40u, 4u);
                }
            }
            if (grid && c.rd32(grid + 0xccu) == 4 && !shop_brand_saved_for_obj)
            {
                const uint32_t chosen = unused_selected ? 29u : c.rd32(grid + 0xd0u);
                shop_brand_saved_for_obj = true;
                if (remember && chosen < 30u)
                {
                    std::lock_guard guard(lock);
                    if (prefs.shop_brand != chosen)
                    {
                        prefs.shop_brand = chosen;
                        prefs.save();
                    }
                }
            }
        }
        else if (state == 4)
        {
            shop_brand_saved_for_obj = false;
        }
        return;
    }

    // 5. New Car Shop initial load (0x4bf80 called from 0x5038c): restore per-maker model & paint.
    if (c.eip == 0x4bf80 && c.rd32(c.r[4]) == 0x5038cu)
    {
        const uint32_t shop = c.r[1];
        if (unused_showroom == shop) return;
        bool remember = false;
        ShopCarChoice saved{};
        bool found = false;
        const uint32_t maker = c.rd32(shop + 0x2e0u);
        {
            std::lock_guard guard(lock);
            remember = settings.remember_menus;
            auto it = prefs.shop_cars.find(maker);
            if (it != prefs.shop_cars.end())
            {
                saved = it->second;
                found = true;
            }
        }
        if (!remember || !found) return;
        const uint32_t catalog = c.rd32(shop + 0x324u);
        if (!catalog) return;
        for (uint32_t i = 0; i < 351; ++i)
        {
            const uint16_t model = c.rd16(catalog + 6u + i * 2u);
            if (model == 0xffffu) break;
            if (model == saved.model)
            {
                c.wr32(shop + 0x2e4u, i);
                c.wr32(shop + 0x2ecu, i);
                const uint32_t vis = (std::min)(i, 2u);
                c.wr32(shop + 0x2e8u, vis);
                c.wr32(shop + 0x2f0u, vis);
                uint32_t paint = saved.paint;
                const uint32_t paint_count = c.rd8(0x40c648u + uint32_t(model));
                if (paint_count > 0 && paint >= paint_count) paint = 0;
                c.wr32(shop + 0x2f4u, paint);
                c.wr32(shop + 0x2f8u, paint);
                log << "Restored Car Shop selection for maker " << maker << ": model " << model << ", paint " << paint << ".\n" << std::flush;
                break;
            }
        }
        return;
    }

    // 6. New Car Shop interactive showroom (0x4dd80).
    if (c.eip == 0x4dd80)
    {
        const uint32_t shop = c.r[1];
        const uint32_t phase = c.rd32(shop + 0x498u);
        if (phase == 2 || phase == 3 || phase == 4 || phase == 5 || phase == 7)
        {
            const uint32_t maker = c.rd32(shop + 0x2e0u);
            const uint32_t catalog = c.rd32(shop + 0x324u);
            const uint32_t idx = c.rd32(shop + 0x2e4u);
            const uint16_t model = (catalog && idx < 351) ? c.rd16(catalog + 6u + idx * 2u) : 0xffffu;
            const uint8_t paint = uint8_t(c.rd32(shop + 0x2f4u) & 0xffu);
            bool remember = false, do_compare = false;
            {
                std::lock_guard guard(lock);
                showroom_active_ms = now;
                if (phase == 2)
                {
                    idle_eligible_ms = now;
                    showroom_controls_ms = now;
                }
                showroom_is_unused = (unused_showroom == shop);
                if (shop != last_showroom_obj)
                {
                    last_showroom_obj = shop;
                    turntable_phase = 0.f;
                    showroom_zoom = 1.f;
                    turntable_paused = false;
                    showroom_ui_hidden = false;
                }
                if (model != last_showroom_model)
                {
                    last_showroom_model = model;
                    showroom_zoom = 1.f;
                }
                remember = settings.remember_menus;
                do_compare = (phase == 2) && settings.shop_comparison;
                if (phase == 2 && remember && !showroom_is_unused && model != 0xffffu &&
                    (maker != last_saved_shop_maker || model != last_saved_shop_model || paint != last_saved_shop_paint))
                {
                    last_saved_shop_maker = maker;
                    last_saved_shop_model = model;
                    last_saved_shop_paint = paint;
                    prefs.shop_cars[maker] = {model, paint};
                    prefs.save();
                }
            }
            if (do_compare) update_showroom_comparison(c, shop);
        }
        return;
    }

    // 7. Dealer Sell showroom (0x4c7c0): idle UI + inspection + garage sort & favourites.
    if (c.eip == 0x4c7c0)
    {
        const uint32_t sell = c.r[1];
        const uint32_t phase = c.rd32(sell + 0x304u);
        if (phase == 2)
        {
            const uint32_t order_addr = sell + 0x3au;
            const uint32_t row_addr = sell + 0x24u;
            bool sort_on = false;
            int sort_delta = 0;
            bool toggle_fav = false;
            {
                std::lock_guard guard(lock);
                idle_eligible_ms = now;
                sell_active_ms = now;
                sort_on = settings.garage_sort;
                if (sort_on)
                {
                    sort_delta = pending_sort_delta;
                    pending_sort_delta = 0;
                    toggle_fav = pending_toggle_fav;
                    pending_toggle_fav = false;
                }
            }
            if (sort_on)
            {
                if (sort_delta != 0)
                {
                    const int n = int(SortMode::count);
                    const int next = ((int(sort_mode) + sort_delta) % n + n) % n;
                    sort_mode = SortMode(next);
                }
                if (toggle_fav)
                {
                    const uint32_t count = c.rd16(0x4e4488);
                    const uint32_t row = count ? (std::min)(c.rd32(row_addr), count - 1u) : 0;
                    const uint16_t slot = count ? c.rd16(order_addr + row * 2u) : 0xffffu;
                    if (slot < count)
                    {
                        const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                        std::lock_guard guard(lock);
                        prefs.toggle_favourite(model);
                        ++favourites_version;
                    }
                }
                const uint32_t count = c.rd16(0x4e4488);
                if (sell != last_sorted_obj || count != last_sorted_count ||
                    sort_mode != last_sorted_mode || favourites_version != last_sorted_fav_version)
                    apply_garage_sort(c, order_addr, row_addr, sell);
                update_garage_hud(c, order_addr, row_addr, true);
            }
        }
        return;
    }

    // 8. My Garage (0xc0fc0): hub idle UI + remembered row + Change Car sorting & favourites.
    if (c.eip == 0xc0fc0)
    {
        const uint32_t garage = c.r[1];
        const uint32_t phase = c.rd32(garage + 0x10u);

        // Track active car slot changes to update Recent list.
        const uint16_t count = c.rd16(0x4e4488);
        const uint16_t active_slot = c.rd16(0x4e448a);
        if (count > 0 && active_slot < count)
        {
            if (last_active_slot != UINT16_MAX && active_slot != last_active_slot)
            {
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(active_slot) * 0x2a0u);
                std::lock_guard guard(lock);
                if (settings.garage_sort) prefs.mark_recent(model);
            }
            last_active_slot = active_slot;
        }

        if (phase == 3)
        {
            bool remember = false;
            uint32_t saved_row = 0;
            {
                std::lock_guard guard(lock);
                idle_eligible_ms = now;
                remember = settings.remember_menus;
                saved_row = prefs.garage_menu;
            }
            if (garage != last_garage_hub_obj)
            {
                last_garage_hub_obj = garage;
                last_garage_hub_row = UINT32_MAX;
                if (remember && saved_row < 5)
                    c.wr32(garage + 0x14u, saved_row);
            }
            const uint32_t row = c.rd32(garage + 0x14u);
            if (remember && row < 5 && row != last_garage_hub_row)
            {
                last_garage_hub_row = row;
                std::lock_guard guard(lock);
                if (prefs.garage_menu != row)
                {
                    prefs.garage_menu = row;
                    prefs.save();
                }
            }
        }
        else if (phase == 6)
        {
            const uint32_t order_addr = garage + 0x14cu;
            const uint32_t row_addr = garage + 0x130u;
            bool sort_on = false;
            int sort_delta = 0;
            bool toggle_fav = false;
            {
                std::lock_guard guard(lock);
                idle_eligible_ms = now;
                change_car_active_ms = now;
                sort_on = settings.garage_sort;
                if (sort_on)
                {
                    sort_delta = pending_sort_delta;
                    pending_sort_delta = 0;
                    toggle_fav = pending_toggle_fav;
                    pending_toggle_fav = false;
                }
            }
            if (sort_on)
            {
                if (sort_delta != 0)
                {
                    const int n = int(SortMode::count);
                    const int next = ((int(sort_mode) + sort_delta) % n + n) % n;
                    sort_mode = SortMode(next);
                }
                if (toggle_fav)
                {
                    const uint32_t row = count ? (std::min)(c.rd32(row_addr), uint32_t(count - 1u)) : 0;
                    const uint16_t slot = count ? c.rd16(order_addr + row * 2u) : 0xffffu;
                    if (slot < count)
                    {
                        const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                        std::lock_guard guard(lock);
                        prefs.toggle_favourite(model);
                        ++favourites_version;
                    }
                }
                if (garage != last_sorted_obj || count != last_sorted_count ||
                    sort_mode != last_sorted_mode || favourites_version != last_sorted_fav_version)
                    apply_garage_sort(c, order_addr, row_addr, garage);
                update_garage_hud(c, order_addr, row_addr, false);
            }
        }
        return;
    }

    // 9. Career Garage hub (0xc40f0): idle UI (car parked in 3D garage).
    if (c.eip == 0xc40f0)
    {
        const uint32_t hub = c.r[1];
        if (c.rd32(hub + 0x20u) == 17 && !c.rd8(hub + 0x12u))
        {
            std::lock_guard guard(lock);
            idle_eligible_ms = now;
        }
        return;
    }
}
