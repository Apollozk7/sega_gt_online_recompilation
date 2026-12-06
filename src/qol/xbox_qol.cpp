#include "qol/xbox_qol.h"
#include "qol/paint_studio.h"
#include "input/game_input.h"
#include "app/graphics_settings.h"
#include "app/package_paths.h"
#include "xbox/career_state.h"
#include "xbox/memory.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <numeric>
#include <ostream>
#include <random>
#include <sstream>
#include <string_view>
#ifdef _WIN32
#include <windows.h>
#endif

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
#ifdef _WIN32
    MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
    fs::rename(temp, file, ec);
#endif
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
    if (renderer)
    {
        settings.custom_single_race_opponents = host::renderer_qol(renderer, "custom_single_race_opponents");
        settings.enable_online_upgrade_parts = host::renderer_enable_online_upgrade_parts(renderer);
        settings.unrestricted_upgrades = host::renderer_unrestricted_upgrades(renderer);
        settings.custom_paint_studio = host::renderer_custom_paint_studio(renderer);
        settings.randomize_car_prices = host::renderer_randomize_car_prices(renderer);
        settings.randomize_prize_cars = host::renderer_randomize_prize_cars(renderer);
        settings.randomize_career_rivals = host::renderer_randomize_career_rivals(renderer);
        settings.random_starter_car = host::renderer_random_starter_car(renderer);
        settings.starting_cash = host::renderer_starting_cash(renderer);
        settings.career_grid_size = host::renderer_career_grid_size(renderer);
        settings.career_prize_multiplier = host::renderer_career_prize_multiplier(renderer);
        settings.randomizer_seed = host::renderer_randomizer_seed(renderer);
    }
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
        settings.custom_single_race_opponents = host::renderer_qol(renderer, "custom_single_race_opponents");
        settings.enable_online_upgrade_parts = host::renderer_enable_online_upgrade_parts(renderer);
        settings.unrestricted_upgrades = host::renderer_unrestricted_upgrades(renderer);
        settings.custom_paint_studio = host::renderer_custom_paint_studio(renderer);
        settings.randomize_car_prices = host::renderer_randomize_car_prices(renderer);
        settings.randomize_prize_cars = host::renderer_randomize_prize_cars(renderer);
        settings.randomize_career_rivals = host::renderer_randomize_career_rivals(renderer);
        settings.random_starter_car = host::renderer_random_starter_car(renderer);
        settings.starting_cash = host::renderer_starting_cash(renderer);
        settings.career_grid_size = host::renderer_career_grid_size(renderer);
        settings.career_prize_multiplier = host::renderer_career_prize_multiplier(renderer);
        settings.randomizer_seed = host::renderer_randomizer_seed(renderer);
        if (paint_studio)
        {
            paint_studio->set_enabled(settings.custom_paint_studio);
        }
    }

    const bool active_input = report_has_activity(port0_report);
    const bool wake_btn = report_has_wake_button(port0_report);
    if (active_input || (paint_studio && paint_studio->is_open())) last_activity_ms = now;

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
    const bool in_showroom = showroom_active_ms && (now - showroom_active_ms <= k_turntable_window_ms);
    const bool in_showroom_room = showroom_room_ms && (now - showroom_room_ms <= k_turntable_window_ms);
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
    if (paint_studio && paint_studio->is_open())
    {
        overlay.garage_bar.clear();
        overlay.garage_favourite = false;
        overlay.comparison.visible = false;
        return;
    }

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

    if (paint_studio && settings.custom_paint_studio && !in_showroom_controls && !in_sell)
    {
        const std::string paint_hint = paint_studio->garage_hint();
        if (!paint_hint.empty())
        {
            if (!overlay.hint.empty())
            {
                overlay.hint += "   ";
            }
            overlay.hint += paint_hint;
        }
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

void XboxQol::observe(Cpu& c, bool unused_selected, uint32_t unused_showroom, std::ostream& log)
{
    const uint64_t now = SDL_GetTicks();

    // 1. Goods 360-degree continuous preview rotation.
    if (c.eip == 0x97ca0)
    {
        goods_deferred_material_count = 0;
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
    if (c.eip == 0x97fc0)
    {
        bool enabled = false;
        {
            std::lock_guard guard(lock);
            enabled = settings.goods_360;
        }
        if (enabled)
        {
            const uint32_t flags = c.rd32(0x5ee23cu);
            goods_cull_saved_flags = flags;
            goods_cull_override_active = true;
            c.wr32(0x5ee23cu, (flags & ~6u) | 2u);
        }
        return;
    }
    if (c.eip == 0x98552)
    {
        if (goods_cull_override_active)
        {
            const uint32_t flags = c.rd32(0x5ee23cu);
            c.wr32(0x5ee23cu, (flags & ~6u) | (goods_cull_saved_flags & 6u));
            goods_cull_override_active = false;
        }
        return;
    }

    // 2. Showroom & Dealer Sell camera hook (0x2fa90).
    if (c.eip == 0x2fa90)
    {
        if (paint_studio)
        {
            const uint32_t debit = paint_studio->consume_pending_debit_units();
            if (debit > 0u)
            {
                const uint32_t cur = c.rd32(0x4e4328u);
                c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
            }
            if (c.rd32(0x51fc60u) >= 3u)
            {
                const uint16_t count = c.rd16(0x4e4488u);
                const uint16_t slot = c.rd16(0x4e448au);
                bool matches = false;
                uint16_t model = 0xffffu;
                if (count > 0u && count <= 351u && slot < count)
                {
                    model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                    if (model < 175u && c.rd32(0x523338u) == uint32_t(model))
                    {
                        matches = std::memcmp(c.host(0x51fc68u), c.host(0x4e448cu + uint32_t(slot) * 0x2a0u), 0x200u) == 0;
                    }
                }
                paint_studio->update_race_player_car(matches, slot, model);
            }
        }
        update_showroom_camera(c);
        return;
    }

    // 2b. Online upgrade parts campaign rebalance & Parts Shop retroactive unlock sync.
    if (c.eip == 0x1151b0 || c.eip == 0x116ba0 || c.eip == 0x117e66 || c.eip == 0x128e40)
    {
        observe_online_upgrade_parts(c, log);
        if (c.eip == 0x128e40)
        {
            sync_career_prize_multiplier(c, log);
        }
        return;
    }

    // 2c. Unrestricted upgrades mod: mask per-car Parts Shop restriction flags (bits 0..2 at slot+0x0b)
    // across parts_shop_category_catalog (0x1149d0) and restore cleanly on return.
    if (c.eip == 0x1149d0 || c.eip == 0x114c90 || c.eip == 0x114cf9 ||
        c.eip == 0x1192a1 || c.eip == 0x1195bf)
    {
        observe_unrestricted_upgrades(c);
        return;
    }

    // 2d. Career expanded grid size (0x128004 Official non-license; Event circuit races at the
    // non-rival_mode==2 ijmp switch targets of 0x133c00), DirectSound voice pool cap (0x1563a0),
    // and non-crowded car LOD budget widening (0x416ba) for >6-car Career grids.
    if (c.eip == 0x416ba)
    {
        if (c.r[7] == 0u && (c.r[0] & 0xffu) == 0u && c.rd32(0x523274u) > 6u)
        {
            const uint32_t esp = c.r[4];
            c.wr32(esp + 0x54u, 16u);
            c.wr32(esp + 0x58u, 16u);
            c.wr32(esp + 0x5cu, 16u);
            c.wr32(esp + 0x60u, 16u);
        }
        return;
    }
    if (c.eip == 0x128004 || c.eip == 0x133dac || c.eip == 0x133dd6 || c.eip == 0x133e23 ||
        c.eip == 0x133e35 || c.eip == 0x133e40 || c.eip == 0x133e4b)
    {
        sync_career_prize_multiplier(c, log);
        apply_career_grid_size(c, log);
        return;
    }
    if (c.eip == 0x1563a0)
    {
        cap_career_race_audio_voices(c, log);
        return;
    }
    if (c.eip == 0x135230)
    {
        sync_career_prize_multiplier(c, log);
        return;
    }

    // 2e. Career Randomizer: sync car prices (0x42ede0), prize cars (0x43adf4) and prize multiplier
    // on shop/garage/prize screens, and randomize Career Official/Event AI rivals right after 0x127f10 / 0x133c00.
    if (c.eip == 0x136eab || c.eip == 0x137e18)
    {
        observe_career_rivals(c, log);
        return;
    }
    if (c.eip == 0x112ee0 || c.eip == 0x1284f0 || c.eip == 0x1354a0)
    {
        sync_career_randomizer(c, log);
        sync_career_prize_multiplier(c, log);
        return;
    }
    if (c.eip == 0x4bf80 || c.eip == 0x4c7c0 || c.eip == 0x4dd80 || c.eip == 0x50650 || c.eip == 0xc40f0)
    {
        sync_career_randomizer(c, log);
        sync_career_prize_multiplier(c, log);
    }

    // 3. Track recent driven car when starting a race (0x1252b0 phase 0) and reset cached expanded grid state.
    if (c.eip == 0x1252b0)
    {
        const uint32_t task = c.r[1];
        if (c.rd32(task + 4u) == 0)
        {
            sync_career_prize_multiplier(c, log);
            expanded_grid_course = UINT32_MAX;
            expanded_grid_cars = 0;
            if (c.rd16(0x4e4488) > 0)
            {
                const uint16_t slot = c.rd16(0x4e448a);
                if (slot < c.rd16(0x4e4488))
                {
                    const uint16_t model = c.rd16(0x4e4712u + uint32_t(slot) * 0x2a0u);
                    std::lock_guard guard(lock);
                    if (settings.garage_sort) prefs.mark_recent(model);
                }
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
            {
                std::lock_guard guard(lock);
                turntable_world_active = false;
                turntable_world_yaw = 0.f;
                showroom_active_ms = 0;
                showroom_room_ms = 0;
            }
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
        if (paint_studio)
        {
            paint_studio->update_shop_suppression(now);
        }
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
        if (paint_studio)
        {
            paint_studio->update_shop_suppression(now);
        }
        const uint32_t shop = c.r[1];
        const uint32_t phase = c.rd32(shop + 0x498u);
        if (phase >= 1 && phase <= 7)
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
                    turntable_world_yaw = 0.f;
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
            if (paint_studio)
            {
                const uint16_t count = c.rd16(0x4e4488u);
                if (count > 0u)
                {
                    const uint32_t row = (std::min)(c.rd32(row_addr), uint32_t(count - 1u));
                    const uint16_t hl_slot = c.rd16(order_addr + row * 2u);
                    if (hl_slot < count)
                    {
                        const uint16_t model = c.rd16(0x4e4712u + uint32_t(hl_slot) * 0x2a0u);
                        paint_studio->update_garage_context(false, hl_slot, model, c.rd32(0x4e4328u), now);
                    }
                }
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
            if (paint_studio && count > 0u && active_slot < count)
            {
                const uint32_t debit = paint_studio->consume_pending_debit_units();
                if (debit > 0u)
                {
                    const uint32_t cur = c.rd32(0x4e4328u);
                    c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
                }
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(active_slot) * 0x2a0u);
                paint_studio->update_garage_context(true, active_slot, model, c.rd32(0x4e4328u), now);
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
            if (paint_studio && count > 0u)
            {
                const uint32_t debit = paint_studio->consume_pending_debit_units();
                if (debit > 0u)
                {
                    const uint32_t cur = c.rd32(0x4e4328u);
                    c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
                }
                const uint32_t row = (std::min)(c.rd32(row_addr), uint32_t(count - 1u));
                const uint16_t hl_slot = c.rd16(order_addr + row * 2u);
                const uint16_t use_slot = (hl_slot < count) ? hl_slot : active_slot;
                if (use_slot < count)
                {
                    const uint16_t model = c.rd16(0x4e4712u + uint32_t(use_slot) * 0x2a0u);
                    paint_studio->update_garage_context(true, use_slot, model, c.rd32(0x4e4328u), now);
                }
            }
        }
        return;
    }

    // 8b. My Garage Change Car class badge (0xc62d8): original Xbox code reads [esi + 0x130]
    // (list row) directly into career_cars[row * 0x2a0] without resolving order[row] via 0xbd4b0,
    // which mixes up the Class badge whenever Garage Sorting reorders the list at garage + 0x14c.
    if (c.eip == 0xc62d8u)
    {
        const uint32_t garage = c.r[6];
        const uint32_t count = c.rd16(0x4e4488u);
        const uint32_t row = c.rd32(garage + 0x130u);
        uint32_t slot = row;
        if (count > 0u && count <= 351u && row < count)
        {
            const uint16_t mapped = c.rd16(garage + 0x14cu + row * 2u);
            slot = (mapped < count) ? uint32_t(mapped) : 0u;
        }
        c.r[6] = slot;
        c.eip = 0xc62deu;
        return;
    }

    // 9. Career Garage hub (0xc40f0): idle UI (car parked in 3D garage).
    if (c.eip == 0xc40f0)
    {
        const uint32_t hub = c.r[1];
        const bool hub_ready = (c.rd32(hub + 0x20u) == 17 && !c.rd8(hub + 0x12u));
        if (hub_ready)
        {
            std::lock_guard guard(lock);
            idle_eligible_ms = now;
        }
        if (paint_studio)
        {
            const uint32_t debit = paint_studio->consume_pending_debit_units();
            if (debit > 0u)
            {
                const uint32_t cur = c.rd32(0x4e4328u);
                c.wr32(0x4e4328u, cur >= debit ? (cur - debit) : 0u);
            }
            const uint16_t count = c.rd16(0x4e4488u);
            const uint16_t active_slot = c.rd16(0x4e448au);
            if (count > 0u && active_slot < count)
            {
                const uint16_t model = c.rd16(0x4e4712u + uint32_t(active_slot) * 0x2a0u);
                paint_studio->update_garage_context(hub_ready, active_slot, model, c.rd32(0x4e4328u), now);
            }
        }
        return;
    }

    // 10. Quick Battle Single Race custom opponents handpicker (Issue #18).
    if (c.eip == 0x376c0 || c.eip == 0x880b8 || c.eip == 0x895dd || c.eip == 0x8b5d1 ||
        c.eip == 0x8b631 || c.eip == 0x8b6c6 || c.eip == 0x8cd60 || c.eip == 0x8d120 ||
        c.eip == 0x8d4c5 || c.eip == 0x8d6eb || c.eip == 0x8e6fa)
    {
        observe_custom_single_race(c, log);
        return;
    }
}

void XboxQol::observe_custom_single_race(Cpu& c, std::ostream& log)
{
    bool enabled = false;
    {
        std::lock_guard guard(lock);
        enabled = settings.custom_single_race_opponents;
    }

    // Unload the companion 6-car picker UI pack (0xfc) whenever Quick Battle unloads Single Race's 0xfb pack.
    if (c.eip == 0x8d4c5 || c.eip == 0x8e6fa)
    {
        if (custom_single_race_fc_loaded)
        {
            custom_single_race_fc_loaded = false;
            c.r[1] = 0x5241c0u;
            c.push32(0xfcu);
            c.push32(c.eip);
            c.eip = 0x9b0d0u;
        }
        return;
    }

    // Only active inside Quick Battle (top-level mode 6).
    if (c.rd32(0x5235bcu) != 6u)
    {
        custom_single_race_active = false;
        custom_single_race_slot1_car_sel = 0;
        return;
    }

    // Right after Single Race loads its own UI pack (0xfb, needed for the Difficulty selector text),
    // also load the 6-car picker pack (0xfc) so both screens have all of their sprites.
    if (c.eip == 0x8d6eb)
    {
        if (enabled && !custom_single_race_fc_loaded)
        {
            custom_single_race_fc_loaded = true;
            c.r[1] = 0x5241c0u;
            c.push32(0xfcu);
            c.push32(0x8d6ebu);
            c.eip = 0x9b0b0u;
        }
        return;
    }

    // Quick Battle controller (0x8d120): route Single Race into the 6-car picker (0x8cf00).
    if (c.eip == 0x8d120)
    {
        const uint32_t ctrl = c.r[1];
        const uint32_t state = c.rd32(ctrl + 8u);
        const uint32_t next_state = c.rd32(ctrl + 0xcu);
        if (state <= 2u)
        {
            custom_single_race_active = false;
            custom_single_race_slot1_car_sel = 0;
            return;
        }
        if (c.rd32(0x52326cu) == 0u && c.rd32(0x523270u) == 1u)
        {
            if (state == 0xeu && next_state == 5u)
            {
                const uint32_t prev_step = c.rd32(ctrl + 0x10u);
                if (prev_step == 7u && custom_single_race_active)
                {
                    // Returning from Course Select: reopen the 6-car picker preserving previous choices.
                    c.wr32(ctrl + 0x30u, 6u);
                    c.wr32(0x523274u, 6u);
                    c.wr32(0x4e42e8u, 1u);
                    c.wr32(ctrl + 0xcu, 7u);
                }
                else if (enabled && prev_step == 0u)
                {
                    custom_single_race_active = true;
                    custom_single_race_slot1_car_sel = 0;
                    custom_single_race_slots = {};
                    c.wr32(ctrl + 0x30u, 6u);
                    c.wr32(ctrl + 0x34u, 0u);
                    c.wr32(0x523274u, 6u);
                    c.wr32(0x4e42e8u, 1u);
                    c.wr32(ctrl + 0xcu, 6u);
                    log << "Quick Battle Single Race handpick opponents enabled (6-car picker).\n" << std::flush;
                }
            }
            else if (custom_single_race_active && state == 9u)
            {
                // Clear stale 1P maker slot so state 9 never dereferences an outdated garage pointer.
                c.wr32(ctrl + 0x34u, 0u);
            }
        }
        return;
    }

    if (!custom_single_race_active)
        return;

    // Right after 0x8adb0 constructs the bottom-half Car Select screen (0x8b5d1): remember Car 1's instance.
    if (c.eip == 0x8b5d1)
    {
        const uint32_t picker = c.r[6];
        const int slot_1based = int(int8_t(c.rd8(picker + 0x19u)));
        custom_single_race_slot1_car_sel = (slot_1based == 1) ? c.r[0] : 0u;
        return;
    }

    // Model confirm in Car Select (0x880b8): keep Car 1 in the bottom-half 3D showroom AND enter AT/MT selection (state 4 at 0x881f7).
    if (c.eip == 0x880b8)
    {
        if (custom_single_race_slot1_car_sel != 0u && c.r[6] == custom_single_race_slot1_car_sel)
        {
            c.r[4] += 0xcu;
            c.eip = 0x881f7u;
        }
        return;
    }

    // Back from Normal/Light Tuned (0x895dd): return Car 1 cleanly to AT/MT selection (state 4) instead of skipping back to model select.
    if (c.eip == 0x895dd)
    {
        if (custom_single_race_slot1_car_sel != 0u && c.r[6] == custom_single_race_slot1_car_sel)
        {
            c.r[4] += 0xcu;
            c.wr32(c.r[6] + 0x4dcu, c.r[5]);
            c.eip = 0x895f7u;
        }
        return;
    }

    // Car confirmed in 6-car picker (0x8b631, right after call 0x78bd0): capture model, paint, AT/MT, Light Tuned and Career Garage struct.
    if (c.eip == 0x8b631)
    {
        const uint32_t picker = c.r[6];
        const int slot0 = int(int8_t(c.rd8(picker + 0x19u))) - 1;
        const uint32_t car_sel = c.rd32(picker + 0x14u);
        if (slot0 >= 0 && slot0 < 6 && car_sel != 0u)
        {
            auto& s = custom_single_race_slots[size_t(slot0)];
            s = {};
            s.picked = true;
            s.car_id = c.r[0];
            s.color = c.rd32(car_sel + 0x4e8u);
            s.is_mt = (slot0 == 0) && (c.rd32(car_sel + 0x4ecu) != 0u);
            s.light_tuned = (c.rd32(car_sel + 0x4f0u) != 0u);
            const uint8_t mfr = c.rd8(picker + 0x1au);
            if (mfr == 0x62u)
            {
                const uint32_t save_slot = c.rd32(car_sel + 0x30u);
                const uint32_t save_obj = (save_slot < 4u) ? c.rd32(0x55c5c8u + save_slot * 4u) : 0u;
                const uint32_t garage_base = save_obj ? c.rd32(save_obj + 0x76f4u) : 0u;
                if (garage_base != 0u)
                {
                    const uint32_t list_idx = c.rd32(car_sel + 0x4e4u);
                    uint16_t garage_idx = c.rd16(car_sel + 0x1ecu + list_idx * 2u);
                    const uint16_t garage_count = c.rd16(garage_base + 0x160u);
                    if (garage_count > 0u)
                    {
                        if (garage_idx >= garage_count) garage_idx = 0u;
                        const uint32_t car_addr = garage_base + uint32_t(garage_idx) * 0x2a0u + 0x164u;
                        std::memcpy(s.garage_data.data(), c.host(car_addr), 0x284u);
                        s.is_garage = true;
                        s.light_tuned = false;
                        std::memcpy(c.host(0x51fc68u + uint32_t(slot0) * 0x284u), s.garage_data.data(), 0x284u);
                    }
                }
            }
            log << "Custom Single Race slot " << (slot0 + 1) << ": model " << s.car_id
                << ", color " << s.color << ", mt " << (s.is_mt ? 1 : 0)
                << ", light_tuned " << (s.light_tuned ? 1 : 0)
                << ", garage " << (s.is_garage ? 1 : 0) << ".\n" << std::flush;
        }
        return;
    }

    // After 0x78e70 preview load (0x8b6c6): fix original game's +0x4c Light Tuned offset bug on current slot.
    if (c.eip == 0x8b6c6)
    {
        const uint32_t picker = c.r[6];
        const int slot_1based = int(int8_t(c.rd8(picker + 0x19u)));
        const int slot0 = slot_1based - 1;
        if (slot0 >= 0 && slot0 < 6 && custom_single_race_slots[size_t(slot0)].picked)
        {
            const auto& s = custom_single_race_slots[size_t(slot0)];
            const uint32_t flags = (s.is_mt ? 1u : 0u) | (s.light_tuned ? 2u : 0u);
            c.wr32(picker + uint32_t(slot_1based) * 4u + 0x48u, flags);
            c.wr32(0x5233b4u + uint32_t(slot_1based) * 4u, flags);
            if (slot_1based < 6)
                c.wr32(picker + uint32_t(slot_1based + 1) * 4u + 0x48u, 0u);
        }
        return;
    }

    // Race launch grid finalizer (0x8cd60): keep handpicked slots and skip random opponent generator (0x8aa50 / 0x797e0).
    if (c.eip == 0x8cd60)
    {
        if (c.rd32(0x52326cu) == 0u && c.rd32(0x523270u) == 1u)
        {
            uint32_t picked_count = 0;
            for (const auto& s : custom_single_race_slots)
            {
                if (!s.picked) break;
                ++picked_count;
            }
            if (picked_count >= 2u)
            {
                const uint32_t course_cars = c.rd32(0x523274u);
                const uint32_t race_cars = std::clamp(course_cars, 2u, picked_count);
                c.wr32(0x523274u, race_cars);
                c.wr32(0x4e42e8u, 0u);
                for (uint32_t i = 0; i < race_cars; ++i)
                {
                    const auto& s = custom_single_race_slots[i];
                    c.wr32(0x523338u + i * 4u, s.car_id);
                    c.wr32(0x523378u + i * 4u, s.color);
                    c.wr32(0x5233b8u + i * 4u, (s.is_mt ? 1u : 0u) | (s.light_tuned ? 2u : 0u));
                    if (s.is_garage)
                        std::memcpy(c.host(0x51fc68u + i * 0x284u), s.garage_data.data(), 0x284u);
                }
                log << "Custom Single Race grid finalized: " << race_cars << " cars (skipped random opponents).\n" << std::flush;
                c.eip = 0x0008ce9au;
            }
        }
        return;
    }

    // Car slot setup (0x376c0): preserve Career Garage tuning/cosmetics and Light Tuned flags for both Player 1 and AI opponents.
    if (c.eip == 0x376c0)
    {
        if (c.rd32(0x52326cu) == 0u && c.rd32(0x523270u) == 1u)
        {
            const uint32_t slot = c.rd32(c.r[4] + 4u);
            if (slot < 6u && custom_single_race_slots[slot].picked)
            {
                const auto& s = custom_single_race_slots[slot];
                if (s.is_garage)
                {
                    std::memcpy(c.host(0x51fc68u + slot * 0x284u), s.garage_data.data(), 0x284u);
                    c.eip = c.pop32();
                    return;
                }
                c.wr32(c.r[4] + 0xcu, s.light_tuned ? 1u : 0u);
            }
        }
        return;
    }
}

namespace
{
struct PartMessageOverride
{
    uint32_t id;
    const char16_t* text;
};

constexpr PartMessageOverride k_english_part_messages[] = {
    // Garage & setup labels
    {629, u"Transmission"},
    {630, u"Tires"},
    {633, u"Semi-Racing"},
    {635, u"Racing"},
    {636, u"Circuit Spec"},
    {637, u"Sport"},
    {639, u"Street"},
    {640, u"Sport"},
    {641, u"Long-Ratio"},
    {642, u"Close-Ratio"},
    {643, u"Standard"},
    {645, u"Semi-Hard"},
    {646, u"GT Spec"},
    {647, u"Works Spec"},

    // Online prize / unlock notification labels
    {654, u"Suspension (Works Spec)"},
    {655, u"Tires (Works Spec)"},
    {656, u"Brakes (Works Spec)"},
    {657, u"Turbine (Works Spec)"},
    {658, u"Tuned ROM (Works Spec)"},
    {659, u"Stabilizer (Hard)"},
    {660, u"Flywheel (Racing)"},

    // Parts Shop / Garage category headings
    {734, u"Transmission"},
    {735, u"Brakes"},
    {737, u"Muffler / Intake"},
    {744, u"Tires"},
    {745, u"Transmission"},
    {754, u"Ride Height"},
    {758, u"Brakes"},
    {759, u"Weight Reduction"},
    {760, u"Muffler / Intake"},
    {761, u"NA Tune"},
    {767, u"Tires"},
    {768, u"Transmission"},
    {771, u"Stabilizer"},
    {772, u"Flywheel"},

    // Parts Shop & Tuning descriptions
    {773, u"Tune spring stiffness for sharper turn-in and chassis stability."},
    {774, u"Increase camber for higher cornering grip at the cost of tire wear."},
    {775, u"Raise turbo boost pressure for extra power with higher engine wear."},
    {776, u"Close-ratio gears sharpen acceleration, long-ratio raises top speed."},
    {777, u"Higher-flow intake and exhaust cut backpressure to boost power."},
    {778, u"Strip chassis weight to sharpen acceleration, braking, and handling."},
    {779, u"Remap fuel, ignition, and boost curves for stronger all-round output."},
    {780, u"Upgrade cams and internals for high-revving naturally aspirated power."},
    {781, u"Add a turbocharger kit to convert a naturally aspirated engine."},
    {782, u"Upgrade springs and dampers for flatter body control and corner grip."},
    {783, u"Upgrade calipers and rotors for shorter stops and finer control."},
    {784, u"Higher-grip compounds raise cornering speed, launch traction, and braking."},
    {785, u"Cool charged intake air to increase density and sustain turbo power."},
    {786, u"Install higher-flow turbochargers for major torque and peak power."},
    {787, u"Restore worn engine and chassis parts back to factory performance."},
    {788, u"Smooth intake and exhaust ports to boost airflow and high-RPM power."},
    {789, u"Control wheel slip to put power down cleanly exiting corners."},
    {790, u"Stiffer anti-roll bars cut body roll for crisper direction changes."},
    {791, u"A lighter flywheel lowers inertia for snappier throttle response."},

    // Parts Shop tier labels
    {799, u"Semi-Racing"},
    {801, u"Racing"},
    {802, u"Circuit Spec"},
    {803, u"Sport"},
    {805, u"Stage 1"},
    {806, u"Stage 2"},
    {807, u"Stage 3"},
    {808, u"Stage 4"},
    {809, u"Street"},
    {810, u"Sport"},
    {811, u"Long-Ratio"},
    {812, u"Close-Ratio"},
    {813, u"Standard"},
    {814, u"Stage 1"},
    {819, u"1-Way"},
    {820, u"2-Way"},
    {821, u"1.5-Way"},
    {823, u"Semi-Hard"},
    {824, u"GT Spec"},
    {825, u"Works Spec"},
    {826, u"Adjust engine torque delivery."},
    {827, u"Adjust chassis ride height."},
    {828, u"Adjust chassis ride height."},
    {829, u"Ride Height"},
    {830, u"GT Spec"},
    {831, u"Works Spec"},

    // Post-race unlock popup categories & tiers
    {841, u"Transmission"},
    {842, u"Brakes"},
    {844, u"Muffler / Intake"},
    {851, u"Tires"},
    {852, u"Transmission"},
    {855, u"Flywheel"},
    {858, u"Semi-Racing"},
    {860, u"Racing"},
    {861, u"Circuit Spec"},
    {862, u"Sport"},
    {864, u"Stage 1"},
    {865, u"Stage 2"},
    {866, u"Stage 3"},
    {867, u"Stage 4"},
    {868, u"Street"},
    {869, u"Sport"},
    {870, u"Long-Ratio"},
    {871, u"Close-Ratio"},
    {872, u"Standard"},
    {873, u"Stage 1"},
    {875, u"GT Spec"},
    {876, u"Works Spec"},
};

constexpr std::array<uint32_t, 13> k_custom_tier_message_ids = {
    646, 647, 654, 655, 656, 657, 658, 824, 825, 830, 831, 875, 876,
};

constexpr std::array<int16_t, 19> k_stock_first_season_parts = {
    -1, -1, -1, -1, 0, -1, -1, 2, -1, -1, -1, -1, 11, 8, -1, -1, -1, -1, -1,
};

constexpr std::array<int16_t, 19> k_stock_second_season_parts = {
    -1, 12, -1, 5, -1, 9, -1, 1, -1, 3, -1, -1, -1, -1, -1, -1, -1, -1, -1,
};

// Rebalanced 19-part campaign curve (12 Career + 7 Xbox Live Online parts in strict strength order):
// First Season (0x43ae5c, 10 unlocks across Seasons 1..6):
//   S1 [2]  Stabilizer (Hard)        [bit 18]  S2 [4]  Suspension (Racing)      [bit 0]
//   S2 [5]  Flywheel (Racing)        [bit 19]  S3 [7]  Brakes (Racing)          [bit 2]
//   S3 [9]  Tuned ECU (Works Spec)   [bit 17]  S4 [12] Tires (Racing)           [bit 11]
//   S5 [13] Exhaust & Intake (Racing)[bit 8]   S5 [15] Suspension (Circuit Spec)[bit 1]
//   S5 [17] Brakes (Super Racing)    [bit 3]   S6 [18] Tires (Super Racing)     [bit 12]
constexpr std::array<int16_t, 19> k_rebalanced_first_season_parts = {
    -1, -1, 18, -1, 0, 19, -1, 2, -1, 17, -1, -1, 11, 8, -1, 1, -1, 3, 12,
};

// Second Season (0x43ae84, 6 unlocks across Stages 1..5; Event Races 0x2b/0x2c/0x2e keep bits 6/10/7):
//   St1 [1]  Weight Reduction (Stage 4) [bit 5]   St2 [3]  Exhaust & Intake (Super Racing)[bit 9]
//   St2 [6]  Brakes (Works Spec)        [bit 15]  St3 [9]  Suspension (Works Spec)        [bit 13]
//   St4 [13] Tires (Works Spec)         [bit 14]  St5 [17] Turbine (Works Spec)           [bit 16]
constexpr std::array<int16_t, 19> k_rebalanced_second_season_parts = {
    -1, 5, -1, 9, -1, -1, 15, -1, -1, 13, -1, -1, -1, 14, -1, -1, -1, 16, -1,
};

std::u16string read_guest_u16(Cpu& c, uint32_t addr)
{
    std::u16string out;
    if (!addr) return out;
    for (uint32_t i = 0; i < 512u; ++i)
    {
        const uint16_t ch = c.rd16(addr + i * 2u);
        if (ch == 0) break;
        out.push_back(static_cast<char16_t>(ch));
    }
    return out;
}

void replace_all_u16(std::u16string& s, const std::u16string& from, const std::u16string& to)
{
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::u16string::npos)
    {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}
} // namespace

void XboxQol::apply_online_upgrade_parts_message_pointers(Cpu& c, bool enable)
{
    if (!online_parts_msg_table || online_parts_msg_slots.empty())
        return;
    const uint32_t current_table = c.rd32(0x0045b6a8u);
    if (current_table != online_parts_msg_table)
        return;
    for (const auto& slot : online_parts_msg_slots)
    {
        c.wr32(online_parts_msg_table + slot.id * 4u, enable ? slot.patched_ptr : slot.orig_ptr);
    }
    online_parts_msg_applied = enable;
}

void XboxQol::sync_online_upgrade_parts_messages(Cpu& c, XboxVirtualMemory& memory, unsigned console_language, std::ostream& log)
{
    const uint32_t table = c.rd32(0x0045b6a8u);
    if (!table)
        return;

    bool enable = true;
    {
        std::lock_guard guard(lock);
        enable = settings.enable_online_upgrade_parts;
    }

    if (table != online_parts_msg_table || console_language != online_parts_msg_lang || online_parts_msg_slots.empty())
    {
        std::vector<std::pair<uint32_t, std::u16string>> strings;
        if (console_language == 1u)
        {
            strings.reserve(std::size(k_english_part_messages));
            for (const auto& entry : k_english_part_messages)
            {
                strings.emplace_back(entry.id, std::u16string(entry.text));
            }
        }
        else
        {
            strings.reserve(k_custom_tier_message_ids.size());
            for (uint32_t id : k_custom_tier_message_ids)
            {
                const uint32_t ptr = c.rd32(table + id * 4u);
                std::u16string text = read_guest_u16(c, ptr);
                if (text.empty()) continue;
                const std::u16string before = text;
                replace_all_u16(text, u"(Custom1)", u" (GT Spec)");
                replace_all_u16(text, u"(Custom2)", u" (Works Spec)");
                replace_all_u16(text, u"Custom1", u"GT Spec");
                replace_all_u16(text, u"Custom2", u"Works Spec");
                if (text != before)
                    strings.emplace_back(id, std::move(text));
            }
        }

        uint32_t total_bytes = 0;
        for (const auto& [id, text] : strings)
        {
            total_bytes += uint32_t(((text.size() + 1u) * 2u + 3u) & ~size_t(3));
        }

        if (total_bytes > 0)
        {
            if (online_parts_msg_pool)
            {
                memory.free_pool(c, online_parts_msg_pool);
                online_parts_msg_pool = 0;
            }
            online_parts_msg_pool = memory.allocate_pool(c, total_bytes);
            online_parts_msg_slots.clear();
            if (online_parts_msg_pool)
            {
                uint32_t cursor = online_parts_msg_pool;
                for (const auto& [id, text] : strings)
                {
                    const size_t bytes = (text.size() + 1u) * 2u;
                    std::memcpy(c.host(cursor), text.c_str(), bytes);
                    PatchedMessageSlot slot;
                    slot.id = id;
                    slot.orig_ptr = c.rd32(table + id * 4u);
                    slot.patched_ptr = cursor;
                    online_parts_msg_slots.push_back(slot);
                    cursor += uint32_t((bytes + 3u) & ~size_t(3));
                }
            }
        }
        online_parts_msg_table = table;
        online_parts_msg_lang = console_language;
    }

    apply_online_upgrade_parts_message_pointers(c, enable);
    if (enable && !online_parts_msg_slots.empty())
    {
        log << "Applied " << online_parts_msg_slots.size()
            << " upgraded part names and descriptions at 0x"
            << std::hex << table << std::dec << ".\n" << std::flush;
    }
}

void XboxQol::observe_online_upgrade_parts(Cpu& c, std::ostream& log)
{
    bool enabled = true;
    {
        std::lock_guard guard(lock);
        enabled = settings.enable_online_upgrade_parts;
    }

    // Keep message table synced if the user toggled the setting live.
    if (online_parts_msg_table && online_parts_msg_applied != enabled)
    {
        apply_online_upgrade_parts_message_pointers(c, enabled);
    }

    // 1. Official Race completion handler (0x128e40): patch unlock tables in RAM before lookup.
    if (c.eip == 0x128e40)
    {
        const auto& first_table = enabled ? k_rebalanced_first_season_parts : k_stock_first_season_parts;
        const auto& second_table = enabled ? k_rebalanced_second_season_parts : k_stock_second_season_parts;
        for (uint32_t i = 0; i < 19u; ++i)
        {
            c.wr16(0x0043ae5cu + i * 2u, static_cast<uint16_t>(first_table[i]));
            c.wr16(0x0043ae84u + i * 2u, static_cast<uint16_t>(second_table[i]));
        }
        return;
    }

    // 2. Parts Shop availability builder (0x1151b0): retroactively grant bits for already-cleared Official Races.
    if (c.eip == 0x1151b0)
    {
        if (!enabled)
            return;

        uint32_t earned_mask = 0;
        for (uint32_t i = 0; i < 19u; ++i)
        {
            const uint8_t first_place = c.rd8(0x004e4333u + i);
            if (first_place >= 1u && first_place <= 3u && k_rebalanced_first_season_parts[i] >= 0)
            {
                earned_mask |= (1u << static_cast<unsigned>(k_rebalanced_first_season_parts[i]));
            }
            const uint8_t second_place = c.rd8(0x004e4373u + i);
            if (second_place >= 1u && second_place <= 3u && k_rebalanced_second_season_parts[i] >= 0)
            {
                earned_mask |= (1u << static_cast<unsigned>(k_rebalanced_second_season_parts[i]));
            }
        }

        if (earned_mask)
        {
            online_parts_saved_mask = c.rd32(0x004e4464u);
            online_parts_mask_overridden = true;
            c.wr32(0x004e4464u, online_parts_saved_mask | earned_mask);
        }
        return;
    }

    // 3. Return from 0x1151b0 (0x116ba0 / 0x117e66): restore original save bitmask cleanly.
    if (c.eip == 0x116ba0 || c.eip == 0x117e66)
    {
        if (online_parts_mask_overridden)
        {
            c.wr32(0x004e4464u, online_parts_saved_mask);
            online_parts_mask_overridden = false;
        }
        (void)log;
        return;
    }
}

void XboxQol::observe_unrestricted_upgrades(Cpu& c)
{
    // Restore original per-car restriction flags on any return from parts_shop_category_catalog (0x1149d0).
    if (c.eip == 0x114cf9 || c.eip == 0x1192a1 || c.eip == 0x1195bf)
    {
        if (unrestricted_upgrades_overridden)
        {
            c.wr8(unrestricted_upgrades_flags_addr, unrestricted_upgrades_saved_flags);
            unrestricted_upgrades_overridden = false;
        }
        return;
    }

    // 0x114c90 calls 0x1149d0 via an in-page jump when dialog state is 0xf and shop mode != 3.
    if (c.eip == 0x114c90)
    {
        if (c.rd32(c.r[1] - 0x204u) == 3u || c.rd32(c.r[1] - 0x20cu) != 0xfu)
            return;
    }

    bool enabled = false;
    {
        std::lock_guard guard(lock);
        enabled = settings.unrestricted_upgrades;
    }
    if (!enabled || unrestricted_upgrades_overridden)
        return;

    // Active garage slot flags byte (0x004e448c + slot * 0x2a0 + 0x0b):
    // bit 0 = Parts Shop locked to Overhaul/Goods (Bugatti Veyron),
    // bit 1 = Bolt-on Turbo blocked for NA car, bit 2 = Weight Reduction blocked.
    // Factory turbo / NA Tune exclusivity (+0xf2 & 0x10, +0x231, +0x237) stays untouched.
    const uint16_t slot = c.rd16(0x004e448au);
    if (slot >= 351u)
        return;

    const uint32_t flags_addr = 0x004e448cu + uint32_t(slot) * 0x2a0u + 0x0bu;
    const uint8_t orig_flags = c.rd8(flags_addr);
    if ((orig_flags & 0x07u) != 0)
    {
        unrestricted_upgrades_flags_addr = flags_addr;
        unrestricted_upgrades_saved_flags = orig_flags;
        unrestricted_upgrades_overridden = true;
        c.wr8(flags_addr, static_cast<uint8_t>(orig_flags & ~0x07u));
    }
}

namespace
{
uint64_t hash_randomizer_seed(const std::string& seed_text)
{
    const std::string_view key = seed_text.empty()
                                     ? std::string_view("SEGA_GT_ONLINE_RANDO_V1")
                                     : std::string_view(seed_text);
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char ch : key)
    {
        h ^= uint64_t(ch);
        h *= 1099511628211ull;
    }
    return h;
}

struct SplitMix64
{
    uint64_t state;

    explicit SplitMix64(uint64_t seed)
        : state(seed)
    {
    }

    uint64_t next()
    {
        uint64_t z = (state += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }

    uint32_t next_bound(uint32_t n)
    {
        return n > 1u ? uint32_t(next() % uint64_t(n)) : 0u;
    }
};

template <typename Container>
void deterministic_shuffle(Container& items, SplitMix64& rng)
{
    if (items.size() < 2u)
        return;
    for (size_t i = items.size() - 1u; i > 0u; --i)
    {
        const size_t j = size_t(rng.next_bound(uint32_t(i + 1u)));
        std::swap(items[i], items[j]);
    }
}
} // namespace

void XboxQol::ensure_randomizer_catalog(Cpu& c)
{
    if (randomizer_catalog_built)
        return;

    std::array<bool, 175> seen{};
    randomizer_starter_buyable.fill(false);
    randomizer_retail_models.clear();
    randomizer_retail_models.reserve(164);

    // Original 29-manufacturer catalog at 0x416920 (stride 0x584):
    // models at +6, lock/visibility flags at +0x2c4.
    for (unsigned maker = 0; maker < 29u; ++maker)
    {
        const uint32_t base = 0x416920u + maker * 0x584u;
        for (unsigned i = 0; i < 351u; ++i)
        {
            const uint16_t model = c.rd16(base + 6u + i * 2u);
            if (model == 0xffffu)
                break;
            if (model >= 175u)
                continue;
            const uint16_t flags = c.rd16(base + 0x2c4u + i * 2u);
            if ((flags & 0x01f0u) == 0u)
                randomizer_starter_buyable[model] = true;
            if (!seen[model])
            {
                seen[model] = true;
                randomizer_retail_models.push_back(model);
            }
        }
    }
    std::sort(randomizer_retail_models.begin(), randomizer_retail_models.end());
    randomizer_catalog_built = true;
}

void XboxQol::sync_career_randomizer(Cpu& c, std::ostream& log)
{
    bool want_prices = false;
    std::string want_prizes;
    std::string want_seed;
    {
        std::lock_guard guard(lock);
        want_prices = settings.randomize_car_prices;
        want_prizes = settings.randomize_prize_cars;
        want_seed = settings.randomizer_seed;
    }

    const bool prices_dirty = (want_prices != randomizer_prices_patched) ||
                              (want_prices && want_seed != randomizer_prices_applied_seed);
    const bool prizes_dirty = (want_prizes != randomizer_prizes_applied_mode) ||
                              (want_prizes != "off" && want_seed != randomizer_prizes_applied_seed);
    if (!prices_dirty && !prizes_dirty)
        return;

    ensure_randomizer_catalog(c);
    const uint64_t base_seed = hash_randomizer_seed(want_seed);
    const std::string display_seed = want_seed.empty() ? std::string("default") : want_seed;

    // 1. Car price randomizer (spec table 0x42ede0 -> 0x42dd78, +0x14 uint16_t in $10 displayed units / 1000 internal).
    if (prices_dirty)
    {
        const uint32_t spec_base = c.rd32(0x42ede0u);
        if (spec_base != 0u)
        {
            if (!randomizer_prices_backed_up)
            {
                for (unsigned m = 0; m < 175u; ++m)
                    randomizer_orig_prices[m] = c.rd16(spec_base + m * 0x18u + 0x14u);
                randomizer_prices_backed_up = true;
            }
            if (!want_prices)
            {
                for (unsigned m = 0; m < 175u; ++m)
                    c.wr16(spec_base + m * 0x18u + 0x14u, randomizer_orig_prices[m]);
                randomizer_prices_patched = false;
                randomizer_prices_applied_seed.clear();
                log << "Restored original car prices.\n" << std::flush;
            }
            else
            {
                auto shuffled = randomizer_orig_prices;
                SplitMix64 rng(base_seed ^ 0x50524943455331ull);
                deterministic_shuffle(shuffled, rng);

                // Guarantee at least 6 always-buyable retail cars stay <= $13,000 (price_k <= 1300)
                // so a new career save can never soft-lock on Day 1.
                constexpr uint16_t k_starter_budget = 1300u;
                constexpr unsigned k_min_starters = 6u;
                auto count_starters = [&]()
                {
                    unsigned count = 0;
                    for (unsigned m = 0; m < 175u; ++m)
                        if (randomizer_starter_buyable[m] && shuffled[m] <= k_starter_budget)
                            ++count;
                    return count;
                };
                while (count_starters() < k_min_starters)
                {
                    std::vector<unsigned> cheap_other;
                    std::vector<unsigned> pricey_starter;
                    for (unsigned m = 0; m < 175u; ++m)
                    {
                        if (!randomizer_starter_buyable[m] && shuffled[m] <= k_starter_budget)
                            cheap_other.push_back(m);
                        else if (randomizer_starter_buyable[m] && shuffled[m] > k_starter_budget)
                            pricey_starter.push_back(m);
                    }
                    if (cheap_other.empty() || pricey_starter.empty())
                        break;
                    const unsigned a = cheap_other[rng.next_bound(uint32_t(cheap_other.size()))];
                    const unsigned b = pricey_starter[rng.next_bound(uint32_t(pricey_starter.size()))];
                    std::swap(shuffled[a], shuffled[b]);
                }

                for (unsigned m = 0; m < 175u; ++m)
                    c.wr16(spec_base + m * 0x18u + 0x14u, shuffled[m]);
                randomizer_prices_patched = true;
                randomizer_prices_applied_seed = want_seed;
                log << "Randomized 175 car prices (seed=\"" << display_seed << "\", "
                    << count_starters() << " starter cars <= $13,000).\n" << std::flush;
            }
        }
    }

    // 2. Career prize car randomizer (31-entry int16_t table at 0x43adf4 used by 0x1284f0 preview & 0x1354a0 award).
    if (prizes_dirty)
    {
        if (!randomizer_prizes_backed_up)
        {
            for (unsigned i = 0; i < 31u; ++i)
                randomizer_orig_prizes[i] = int16_t(c.rd16(0x43adf4u + i * 2u));
            randomizer_prizes_backed_up = true;
        }
        if (want_prizes == "off")
        {
            for (unsigned i = 0; i < 31u; ++i)
                c.wr16(0x43adf4u + i * 2u, uint16_t(randomizer_orig_prizes[i]));
            randomizer_prizes_patched = false;
            randomizer_prizes_applied_mode = "off";
            randomizer_prizes_applied_seed.clear();
            log << "Restored original Career prize cars.\n" << std::flush;
        }
        else if (want_prizes == "shuffle")
        {
            auto shuffled = randomizer_orig_prizes;
            SplitMix64 rng(base_seed ^ 0x5052495a455331ull);
            deterministic_shuffle(shuffled, rng);
            for (unsigned i = 0; i < 31u; ++i)
                c.wr16(0x43adf4u + i * 2u, uint16_t(shuffled[i]));
            randomizer_prizes_patched = true;
            randomizer_prizes_applied_mode = "shuffle";
            randomizer_prizes_applied_seed = want_seed;
            log << "Shuffled 31 Career prize cars (seed=\"" << display_seed << "\").\n" << std::flush;
        }
        else if (want_prizes == "any")
        {
            auto pool = randomizer_retail_models;
            SplitMix64 rng(base_seed ^ 0x5052495a45414e59ull);
            deterministic_shuffle(pool, rng);
            const unsigned count = (std::min)(31u, unsigned(pool.size()));
            for (unsigned i = 0; i < count; ++i)
                c.wr16(0x43adf4u + i * 2u, pool[i]);
            randomizer_prizes_patched = true;
            randomizer_prizes_applied_mode = "any";
            randomizer_prizes_applied_seed = want_seed;
            log << "Randomized 31 Career prize cars from full retail roster (seed=\"" << display_seed
                << "\").\n" << std::flush;
        }
    }
}

void XboxQol::observe_career_rivals(Cpu& c, std::ostream& log)
{
    std::string mode;
    std::string seed_text;
    {
        std::lock_guard guard(lock);
        mode = settings.randomize_career_rivals;
        seed_text = settings.randomizer_seed;
    }
    if (mode == "off")
        return;

    ensure_randomizer_catalog(c);
    if (randomizer_retail_models.empty())
        return;

    const uint32_t human_cars = c.rd32(0x523270u);
    const uint32_t total_cars = c.rd32(0x523274u);
    const uint32_t event_id = c.rd32(0x5236e4u);
    const uint32_t days = c.rd16(0x4e432cu);
    const uint32_t license = c.rd8(0x4e4332u);
    const uint32_t player_model = c.rd32(0x523338u);

    uint64_t race_seed = hash_randomizer_seed(seed_text) ^ 0x524956414c5331ull;
    race_seed ^= uint64_t(event_id + 1u) * 0x9e3779b97f4a7c15ull;
    race_seed ^= uint64_t(days + 1u) * 0xbf58476d1ce4e5b9ull;
    race_seed ^= uint64_t(license + 1u) * 0x94d049bb133111ebull;
    race_seed ^= uint64_t(player_model + 1u) * 0x517cc1b727220a95ull;
    SplitMix64 rng(race_seed);

    auto pick_rival = [&](uint32_t orig_model, std::set<uint16_t>& used) -> uint16_t
    {
        std::vector<uint16_t> candidates;
        if (mode == "class")
        {
            unsigned target_cls = sgt::stock_car_class(orig_model);
            if (target_cls == 0u)
                target_cls = sgt::stock_car_class(player_model);
            for (const uint16_t m : randomizer_retail_models)
                if (m != player_model && !used.count(m) && sgt::stock_car_class(m) == target_cls)
                    candidates.push_back(m);
            if (candidates.empty())
            {
                for (const uint16_t m : randomizer_retail_models)
                {
                    const unsigned cls = sgt::stock_car_class(m);
                    if (m != player_model && !used.count(m) && cls != 0u &&
                        std::abs(int(cls) - int(target_cls)) <= 1)
                        candidates.push_back(m);
                }
            }
        }
        if (candidates.empty())
        {
            for (const uint16_t m : randomizer_retail_models)
                if (m != player_model && !used.count(m))
                    candidates.push_back(m);
        }
        if (candidates.empty())
            return uint16_t(orig_model < 175u ? orig_model : 0u);
        const uint16_t chosen = candidates[rng.next_bound(uint32_t(candidates.size()))];
        used.insert(chosen);
        return chosen;
    };

    auto pick_paint = [&](uint16_t model) -> uint32_t
    {
        const uint32_t count = (std::max)(1u, uint32_t(c.rd8(0x40c648u + uint32_t(model))));
        return rng.next_bound(count);
    };

    // Standard multi-car Official or Event circuit race grid (DAT_00523338[1..N-1]).
    if (human_cars == 1u && total_cars >= 2u && total_cars <= 16u)
    {
        std::set<uint16_t> used;
        log << "Randomized Career rivals (" << mode << ", event=" << event_id << "):";
        for (uint32_t i = 1u; i < total_cars; ++i)
        {
            const uint32_t orig = c.rd32(0x523338u + i * 4u);
            const uint16_t chosen = pick_rival(orig, used);
            const uint32_t paint = pick_paint(chosen);
            c.wr32(0x523338u + i * 4u, uint32_t(chosen));
            c.wr32(0x523378u + i * 4u, paint);
            log << " " << chosen << "/" << paint;
        }
        log << ".\n" << std::flush;
        return;
    }

    // Event Drag / Zero-Yon ladder (0x133c00 case 2 -> 0x12bba0 populates DAT_0051fb90[0..count-1]).
    if (c.eip == 0x137e18u && total_cars == 1u)
    {
        const int ladder_count = int(int8_t(c.rd8(0x51fc54u)));
        if (ladder_count >= 1 && ladder_count <= 16)
        {
            std::set<uint16_t> used;
            struct LadderEntry
            {
                uint16_t model;
                uint32_t paint;
                uint16_t rating;
            };
            const uint32_t spec_base = c.rd32(0x42ede0u);
            std::vector<LadderEntry> entries;
            entries.reserve(size_t(ladder_count));
            for (int i = 0; i < ladder_count; ++i)
            {
                const uint32_t orig = c.rd32(0x51fb90u + uint32_t(i) * 4u);
                const uint16_t chosen = pick_rival(orig, used);
                const uint32_t paint = pick_paint(chosen);
                const uint16_t rating = spec_base ? c.rd16(spec_base + uint32_t(chosen) * 0x18u + 0x16u) : 0u;
                entries.push_back({chosen, paint, rating});
            }
            if (mode == "class" && spec_base != 0u)
            {
                // Lower benchmark rating = faster car; sort descending so ladder ramps up smoothly like 0x12bba0.
                std::sort(entries.begin(), entries.end(),
                          [](const LadderEntry& a, const LadderEntry& b)
                          {
                              return a.rating > b.rating;
                          });
            }
            log << "Randomized Career Event ladder rivals (" << mode << ", event=" << event_id << "):";
            for (int i = 0; i < ladder_count; ++i)
            {
                c.wr32(0x51fb90u + uint32_t(i) * 4u, uint32_t(entries[size_t(i)].model));
                c.wr32(0x51fbd0u + uint32_t(i) * 4u, entries[size_t(i)].paint);
                log << " " << entries[size_t(i)].model << "/" << entries[size_t(i)].paint;
            }
            log << ".\n" << std::flush;
        }
    }
}

void XboxQol::on_new_career_initialized(Cpu& c, const std::function<void(uint16_t)>& init_stock_car, std::ostream& log)
{
    std::string starter_mode;
    int starting_cash = 13000;
    std::string seed_text;
    {
        std::lock_guard guard(lock);
        starter_mode = settings.random_starter_car;
        starting_cash = settings.starting_cash;
        seed_text = settings.randomizer_seed;
    }

    // Apply custom starting cash (career money at 0x4e4328 is stored in 1/100 credit units).
    if (starting_cash != 13000 && starting_cash > 0)
    {
        const uint32_t units = uint32_t(starting_cash) * 100u;
        c.wr32(0x4e4328u, units);
        log << "New Career starting cash set to $" << starting_cash << ".\n" << std::flush;
    }

    if (starter_mode == "off")
    {
        return;
    }

    ensure_randomizer_catalog(c);
    if (!randomizer_prices_backed_up)
    {
        for (uint32_t i = 0; i < 175u; ++i)
        {
            randomizer_orig_prices[i] = c.rd16(0x40c808u + i * 2u);
        }
        randomizer_prices_backed_up = true;
    }

    std::vector<uint16_t> pool;
    pool.reserve(randomizer_retail_models.size());
    for (const uint16_t m : randomizer_retail_models)
    {
        if (m >= 175u)
        {
            continue;
        }
        if (starter_mode == "starter")
        {
            // Starter tier: retail cars with original dealer price <= $20,000 (units of $10 -> <= 2000).
            const uint16_t orig_price = randomizer_orig_prices[m];
            if (orig_price > 0u && orig_price <= 2000u)
            {
                pool.push_back(m);
            }
        }
        else
        {
            pool.push_back(m);
        }
    }
    if (pool.empty())
    {
        pool = randomizer_retail_models;
    }
    if (pool.empty())
    {
        return;
    }

    uint64_t state = 0;
    if (!seed_text.empty())
    {
        state = hash_randomizer_seed(seed_text) ^ 0x5354415254455231ull;
    }
    else
    {
        std::random_device rd;
        const uint64_t now_ns = uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
        state = (uint64_t(rd()) << 32) ^ uint64_t(rd()) ^ now_ns ^ 0x5354415254455231ull;
    }

    SplitMix64 rng(state);
    const uint16_t model = pool[size_t(rng.next_bound(uint32_t(pool.size())))];
    const uint32_t paint_count = (std::max)(1u, uint32_t(c.rd8(0x40c648u + uint32_t(model))));
    const uint16_t paint = uint16_t(rng.next_bound(paint_count));

    // Populate garage slot 0 (0x4e448c, stride 0x2a0) identically to 0x4c446..0x4c4f1.
    std::memset(c.host(0x4e448cu), 0, 0x2a0u);
    c.wr16(0x4e4710u, paint);
    c.wr16(0x4e4712u, model);
    c.wr16(0x4e4714u, 0u);
    if (init_stock_car)
    {
        init_stock_car(model);
    }
    std::memcpy(c.host(0x51fc68u), c.host(0x4e448cu), 0x284u);
    c.wr16(0x4e448au, 0u); // selected_slot = 0
    c.wr16(0x4e4488u, 1u); // car_count = 1
    log << "New Career random starter car (" << starter_mode << "): model " << model
        << ", paint " << paint << " (seed=" << (seed_text.empty() ? "random" : seed_text) << ").\n" << std::flush;
}

void XboxQol::sync_career_prize_multiplier(Cpu& c, std::ostream& log)
{
    std::string want_mult;
    {
        std::lock_guard guard(lock);
        want_mult = settings.career_prize_multiplier;
    }
    if (want_mult == prize_multiplier_applied)
    {
        return;
    }

    auto parse_pct = [](const std::string& s) -> uint32_t
    {
        if (s == "1.5x") return 150u;
        if (s == "2x") return 200u;
        if (s == "2.5x") return 250u;
        if (s == "3x") return 300u;
        return 100u;
    };
    const uint32_t pct = parse_pct(want_mult);

    // Back up columns 0..3 (1st..4th prize money) of Season 1 (0x43a068), Season 2 (0x43a1e8),
    // and Event Races (0x43a368). Column 4 is the per-hit damage penalty and is never scaled.
    if (!prize_tables_backed_up)
    {
        for (uint32_t r = 0; r < 19u; ++r)
        {
            for (uint32_t col = 0; col < 4u; ++col)
            {
                orig_s1_prizes[r * 4u + col] = c.rd32(0x43a068u + (r * 5u + col) * 4u);
                orig_s2_prizes[r * 4u + col] = c.rd32(0x43a1e8u + (r * 5u + col) * 4u);
            }
        }
        for (uint32_t ev = 0; ev < 16u; ++ev)
        {
            for (uint32_t col = 0; col < 4u; ++col)
            {
                for (uint32_t lic = 0; lic < 7u; ++lic)
                {
                    orig_event_prizes[(ev * 4u + col) * 7u + lic] = c.rd32(0x43a368u + ((ev * 5u + col) * 7u + lic) * 4u);
                }
            }
        }
        prize_tables_backed_up = true;
    }

    auto scale = [pct](uint32_t orig) -> uint32_t
    {
        return uint32_t((uint64_t(orig) * uint64_t(pct)) / 100ull);
    };

    for (uint32_t r = 0; r < 19u; ++r)
    {
        for (uint32_t col = 0; col < 4u; ++col)
        {
            c.wr32(0x43a068u + (r * 5u + col) * 4u, scale(orig_s1_prizes[r * 4u + col]));
            c.wr32(0x43a1e8u + (r * 5u + col) * 4u, scale(orig_s2_prizes[r * 4u + col]));
        }
    }
    for (uint32_t ev = 0; ev < 16u; ++ev)
    {
        for (uint32_t col = 0; col < 4u; ++col)
        {
            for (uint32_t lic = 0; lic < 7u; ++lic)
            {
                const uint32_t orig = orig_event_prizes[(ev * 4u + col) * 7u + lic];
                c.wr32(0x43a368u + ((ev * 5u + col) * 7u + lic) * 4u, scale(orig));
            }
        }
    }

    prize_multiplier_applied = want_mult;
    if (pct == 100u)
    {
        log << "Restored original Career race cash prizes (1x).\n" << std::flush;
    }
    else
    {
        log << "Applied Career race cash prize multiplier (" << want_mult << ").\n" << std::flush;
    }
}

void XboxQol::apply_career_grid_size(Cpu& c, std::ostream& log)
{
    int want_grid = 6;
    {
        std::lock_guard guard(lock);
        want_grid = settings.career_grid_size;
    }
    if (want_grid <= 6 || want_grid > 16)
    {
        return;
    }
    if (c.rd32(0x51fc60u) != 0u)
    {
        return;
    }
    const uint32_t current_cars = c.rd32(0x523274u);
    if (current_cars < 2u)
    {
        return;
    }

    c.wr32(0x523274u, uint32_t(want_grid));
    if (c.eip == 0x133dacu || c.eip == 0x133dd6u)
    {
        // Both Event Race cases still hold the clamped car count in edx right after the switch ijmp.
        c.r[2] = uint32_t(want_grid);
    }
    log << "Expanded Career race grid to " << want_grid << " cars (course " << c.rd32(0x5235ccu)
        << ", hook 0x" << std::hex << c.eip << std::dec << ").\n" << std::flush;
}

void XboxQol::cap_career_race_audio_voices(Cpu& c, std::ostream& log)
{
    const uint32_t requested = c.rd32(c.r[4] + 8u);
    if (requested > 6u)
    {
        // Keep the stock 6-car voice pool (126 voices) so Xbox DirectSound never exceeds its 256-voice hardware cap.
        // Online crowded races override param_2 to 1 inside 0x1563a0 anyway via 0x69c80; voice playback in 0x14e100
        // already bounds-checks slot index < allocated voices.
        c.wr32(c.r[4] + 8u, 6u);
        log << "Capped Career race audio voice pools from " << requested << " to 6 for DirectSound stability.\n" << std::flush;
    }
}

void XboxQol::prepare_course_starting_grid(Cpu& c, XboxVirtualMemory& memory, std::ostream& log)
{
    // Exact retail baked grid slot counts for all 48 courses (0x00410618 table in default.xbe).
    static constexpr std::array<uint8_t, 48> k_baked_grid_slots = {
        6, 6, 6, 6, 8, 8, 8, 8,
        8, 8, 8, 8, 8, 16, 8, 8,
        2, 2, 6, 16, 12, 8, 8, 8,
        8, 8, 8, 8, 8, 8, 6, 8,
        8, 12, 12, 1, 1, 1, 1, 1,
        6, 6, 6, 6, 6, 6, 6, 6
    };

    // Hooked at 0x10d578 (return site of cross-page call 0x1062d0 inside 0x10d570, right before 0x10d4c0).
    const uint32_t ai_obj = c.r[6];
    if (!ai_obj || c.rd8(ai_obj + 0x2du) == 1u)
    {
        return;
    }

    const uint32_t course_id = c.rd32(0x5235ccu);
    const uint32_t total_cars = c.rd32(0x523274u);
    if (course_id >= 48u)
    {
        return;
    }

    if (!grid_table_backed_up)
    {
        for (uint32_t i = 0; i < 48u; ++i)
        {
            orig_grid_ptrs[i] = c.rd32(0x410618u + i * 4u);
        }
        grid_table_backed_up = true;
    }

    const uint8_t baked = k_baked_grid_slots[course_id];
    if (total_cars <= baked || baked < 4u)
    {
        // Restore original retail table pointer if previously overridden.
        if (c.rd32(0x410618u + course_id * 4u) != orig_grid_ptrs[course_id])
        {
            c.wr32(0x410618u + course_id * 4u, orig_grid_ptrs[course_id]);
        }
        return;
    }

    if (expanded_grid_course == course_id && expanded_grid_cars == total_cars && expanded_grid_pool != 0u)
    {
        c.wr32(0x410618u + course_id * 4u, expanded_grid_pool);
        return;
    }

    if (!expanded_grid_pool)
    {
        expanded_grid_pool = memory.allocate_pool(c, 16u * 16u);
        if (!expanded_grid_pool)
        {
            return;
        }
    }

    auto read_f32 = [&](uint32_t addr) -> float
    {
        const uint32_t bits = c.rd32(addr);
        float v = 0.f;
        std::memcpy(&v, &bits, 4);
        return v;
    };
    auto write_f32 = [&](uint32_t addr, float v)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        c.wr32(addr, bits);
    };

    const uint32_t orig_ptr = orig_grid_ptrs[course_id];
    const float x0 = read_f32(orig_ptr + 0u), y0 = read_f32(orig_ptr + 4u), z0 = read_f32(orig_ptr + 8u), yaw0 = read_f32(orig_ptr + 12u);
    const float x1 = read_f32(orig_ptr + 16u), y1 = read_f32(orig_ptr + 20u), z1 = read_f32(orig_ptr + 24u);
    const float x2 = read_f32(orig_ptr + 32u), z2 = read_f32(orig_ptr + 40u);

    const uint32_t wp_ptr = c.rd32(0x523700u);
    const int wp_count = int(int16_t(c.rd16(ai_obj + 0x3eu)));

    static constexpr float k_pi = 3.14159265358979323846f;
    static constexpr float k_two_pi = 6.28318530717958647692f;
    auto wrap_pi = [](float a) -> float
    {
        while (a > k_pi) a -= k_two_pi;
        while (a < -k_pi) a += k_two_pi;
        return a;
    };
    auto wrap_2pi = [](float a) -> float
    {
        while (a < 0.f) a += k_two_pi;
        while (a >= k_two_pi) a -= k_two_pi;
        return a;
    };

    // Compact 6.0 units per staggered slot (12.0 per row in the same column), matching retail 16-car grids
    // on Desert Super Ring (5.77) and Buffalo Hill (6.00) so all 16 cars fit cleanly on every track.
    constexpr float k_step_s = 6.0f;

    bool used_spline = false;
    if (wp_ptr != 0u && wp_count >= 8 && wp_count <= 8192)
    {
        struct Waypoint
        {
            float x, y, z, s;
        };
        std::vector<Waypoint> wp;
        wp.reserve(size_t(wp_count));
        float total_len = 0.f;
        for (int i = 0; i < wp_count; ++i)
        {
            const uint32_t p = wp_ptr + uint32_t(i) * 0x14u;
            const float wx = read_f32(p), wy = read_f32(p + 4u), wz = read_f32(p + 8u);
            if (i > 0)
            {
                total_len += std::hypot(wx - wp.back().x, wz - wp.back().z);
            }
            wp.push_back({wx, wy, wz, total_len});
        }
        const float close_len = std::hypot(wp.front().x - wp.back().x, wp.front().z - wp.back().z);
        total_len += close_len;

        if (total_len > 200.f)
        {
            auto sample_pos = [&](float s, float& ox, float& oy, float& oz)
            {
                while (s < 0.f) s += total_len;
                while (s >= total_len) s -= total_len;
                int lo = 0, hi = wp_count - 1;
                while (lo < hi)
                {
                    const int mid = (lo + hi + 1) / 2;
                    if (wp[size_t(mid)].s <= s) lo = mid;
                    else hi = mid - 1;
                }
                const int nxt = (lo + 1) % wp_count;
                const float s_start = wp[size_t(lo)].s;
                const float s_end = (nxt == 0) ? total_len : wp[size_t(nxt)].s;
                const float seg = (std::max)(1e-4f, s_end - s_start);
                const float t = std::clamp((s - s_start) / seg, 0.f, 1.f);
                ox = wp[size_t(lo)].x + (wp[size_t(nxt)].x - wp[size_t(lo)].x) * t;
                oy = wp[size_t(lo)].y + (wp[size_t(nxt)].y - wp[size_t(lo)].y) * t;
                oz = wp[size_t(lo)].z + (wp[size_t(nxt)].z - wp[size_t(lo)].z) * t;
            };
            auto sample_tangent = [&](float s, float& tx, float& tz)
            {
                float ax = 0.f, ay = 0.f, az = 0.f;
                float bx = 0.f, by = 0.f, bz = 0.f;
                sample_pos(s - 2.0f, ax, ay, az);
                sample_pos(s + 2.0f, bx, by, bz);
                const float dx = bx - ax, dz = bz - az;
                const float len = std::hypot(dx, dz);
                if (len > 1e-4f)
                {
                    tx = dx / len;
                    tz = dz / len;
                }
                else
                {
                    tx = 1.f;
                    tz = 0.f;
                }
            };
            auto project_xz = [&](float px, float pz, float& out_s, float& out_lat, float& out_cy)
            {
                float best_d2 = 1e30f;
                out_s = 0.f;
                out_lat = 0.f;
                out_cy = 0.f;
                for (int i = 0; i < wp_count; ++i)
                {
                    const int j = (i + 1) % wp_count;
                    const float ax = wp[size_t(i)].x, az = wp[size_t(i)].z;
                    const float bx = wp[size_t(j)].x, bz = wp[size_t(j)].z;
                    const float dx = bx - ax, dz = bz - az;
                    const float len2 = dx * dx + dz * dz;
                    const float t = len2 > 1e-6f ? std::clamp(((px - ax) * dx + (pz - az) * dz) / len2, 0.f, 1.f) : 0.f;
                    const float cx = ax + dx * t, cz = az + dz * t;
                    const float d2 = (px - cx) * (px - cx) + (pz - cz) * (pz - cz);
                    if (d2 < best_d2)
                    {
                        best_d2 = d2;
                        const float seg_len = std::sqrt(len2);
                        out_s = wp[size_t(i)].s + seg_len * t;
                        out_cy = wp[size_t(i)].y + (wp[size_t(j)].y - wp[size_t(i)].y) * t;
                        const float inv = seg_len > 1e-4f ? 1.f / seg_len : 0.f;
                        const float rx = dz * inv, rz = -dx * inv;
                        out_lat = (px - cx) * rx + (pz - cz) * rz;
                    }
                }
            };

            float s0 = 0.f, lat0 = 0.f, cy0 = 0.f;
            float s1 = 0.f, lat1 = 0.f, cy1 = 0.f;
            project_xz(x0, z0, s0, lat0, cy0);
            project_xz(x1, z1, s1, lat1, cy1);
            const float dy0 = y0 - cy0;

            // Keep the retail two-column stagger centered cleanly within road width (avoid curb/wall clips on curves).
            const float mid_lat = 0.5f * (lat0 + lat1);
            float half_sep = 0.5f * std::abs(lat0 - lat1);
            half_sep = std::clamp(half_sep, 2.8f, 4.5f);
            const float sign0 = (lat0 >= lat1) ? 1.f : -1.f;
            const float eff_lat0 = std::clamp(mid_lat + sign0 * half_sep, -6.0f, 6.0f);
            const float eff_lat1 = std::clamp(mid_lat - sign0 * half_sep, -6.0f, 6.0f);

            float t0x = 1.f, t0z = 0.f;
            sample_tangent(s0, t0x, t0z);
            const float theta0 = std::atan2(t0x, t0z);

            for (uint32_t k = 0; k < 16u; ++k)
            {
                const uint32_t dst = expanded_grid_pool + k * 16u;
                if (k == 0u)
                {
                    write_f32(dst + 0u, x0);
                    write_f32(dst + 4u, y0);
                    write_f32(dst + 8u, z0);
                    write_f32(dst + 12u, yaw0);
                    continue;
                }
                const float sk = s0 - float(k) * k_step_s;
                float cx = 0.f, cy = 0.f, cz = 0.f;
                float tx = 1.f, tz = 0.f;
                sample_pos(sk, cx, cy, cz);
                sample_tangent(sk, tx, tz);
                const float rx = tz, rz = -tx;
                const float lat = (k % 2u == 0u) ? eff_lat0 : eff_lat1;
                const float dtheta = wrap_pi(std::atan2(tx, tz) - theta0);
                write_f32(dst + 0u, cx + rx * lat);
                write_f32(dst + 4u, cy + dy0);
                write_f32(dst + 8u, cz + rz * lat);
                write_f32(dst + 12u, wrap_2pi(yaw0 + dtheta));
            }
            used_spline = true;
        }
    }

    if (!used_spline)
    {
        float bx = x2 - x0, bz = z2 - z0;
        const float blen = std::hypot(bx, bz);
        if (blen > 1e-4f)
        {
            bx /= blen;
            bz /= blen;
        }
        else
        {
            bx = -std::sin(yaw0);
            bz = -std::cos(yaw0);
        }
        const float off_x = x1 - x0 - bx * ((x1 - x0) * bx + (z1 - z0) * bz);
        const float off_z = z1 - z0 - bz * ((x1 - x0) * bx + (z1 - z0) * bz);
        for (uint32_t k = 0; k < 16u; ++k)
        {
            const uint32_t dst = expanded_grid_pool + k * 16u;
            const float dist = float(k) * k_step_s;
            const float lx = (k % 2u == 0u) ? 0.f : off_x;
            const float lz = (k % 2u == 0u) ? 0.f : off_z;
            write_f32(dst + 0u, x0 + bx * dist + lx);
            write_f32(dst + 4u, (k % 2u == 0u) ? y0 : y1);
            write_f32(dst + 8u, z0 + bz * dist + lz);
            write_f32(dst + 12u, yaw0);
        }
    }

    c.wr32(0x410618u + course_id * 4u, expanded_grid_pool);
    expanded_grid_course = course_id;
    expanded_grid_cars = total_cars;
    log << "Synthesized 16-car starting grid for course " << course_id << " (baked " << int(baked)
        << " slots, total " << total_cars << ", " << (used_spline ? "spline" : "linear")
        << ", wp=" << wp_count << ").\n" << std::flush;
}
