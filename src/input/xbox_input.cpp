#include "input/xbox_input.h"
#include "input/game_input.h"
#include "input/driver_camera.h"
#include "render/xbox_graphics.h"
#include "xbox/memory.h"
#include "qol/paint_studio.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "qol/greek_localization.h"
#include "xbox/save.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>

bool XboxInput::port_uses_modern_gamepad_locked(unsigned port) const
{
    if (!modern_controls_enabled || port >= ports.size() || !ports[port].has_gamepad) return false;
    if (port == 0 && wheel_pedals) return false;
    if (port == 0 && sgt::host::active_prompt_style == sgt::host::PromptStyle::keyboard) return false;
    return true;
}

void XboxInput::driving_controls(Cpu& c)
{
    if (c.eip == 0x34140)
    {
        const uint32_t port = c.rd32(c.r[4] + 4);
        if (port >= ports.size()) return;
        bool use_modern = false;
        bool use_wheel = false;
        {
            std::lock_guard guard(lock);
            use_wheel = port == 0 && latest_wheel.any_bound;
            use_modern = !use_wheel && port_uses_modern_gamepad_locked(port);
        }
        // 0x5240d0 + 0x40 holds the live 8-byte per-port driving binding table (slots 0..7:
        // accelerate, reverse, brake, handbrake, rear view, camera, shift up, shift down).
        // Keep the saved Xbox profile table at 0x5231f4 intact so toggling is live and lossless.
        const uint32_t live = 0x5240d0u + 0x40u + port * 8u;
        if (use_wheel)
        {
            // Wheel table: RT gas (7), Y reverse (3), LT brake (6), X handbrake (2),
            // White rear view (5), Black camera (4), Y shift up (3), B shift down (1).
            // Precision axes, reverse routing and sequential paddles are finalized at 0x343ea.
            static constexpr uint8_t wheel_table[8]{7, 3, 6, 2, 5, 4, 3, 1};
            for (unsigned i = 0; i < 8; ++i) c.wr8(live + i, wheel_table[i]);
        }
        else if (use_modern)
        {
            // Gran Turismo 7 layout: RT gas, Y reverse (+ LT auto-reverse), LT brake,
            // B/Circle handbrake, LB/L1 rear view, RB/R1 camera, A/Cross shift up, X/Square shift down.
            static constexpr uint8_t gt7[8]{7, 3, 6, 1, 5, 4, 0, 2};
            for (unsigned i = 0; i < 8; ++i) c.wr8(live + i, gt7[i]);
        }
        else
        {
            const uint32_t saved = 0x5231f4u + port * 8u;
            for (unsigned i = 0; i < 8; ++i) c.wr8(live + i, c.rd8(saved + i));
        }
        return;
    }
    if (c.eip == 0x343ea)
    {
        const uint32_t body = c.r[6], port = c.r[7];
        if (!body || port >= ports.size()) return;
        bool use_modern = false;
        sgt::host::WheelInput::State wheel{};
        {
            std::lock_guard guard(lock);
            if (port == 0) wheel = latest_wheel;
            use_modern = !wheel.any_bound && port_uses_modern_gamepad_locked(port);
        }
        if (port == 0 && wheel.any_bound)
        {
            uint8_t flags = c.rd8(body + 0x84b);
            if (wheel.present[0])
            {
                const auto raw = static_cast<int16_t>(
                    std::lround(std::clamp(wheel.axes[0], -1.f, 1.f) * 32767.f));
                c.wr16(body + 0x844, static_cast<uint16_t>(raw));
                // Set native Xbox steering-wheel mode bit (0x40) so 0x39230 uses direct wheel filtering.
                flags |= 0x40u;
            }
            if (wheel.present[1])
            {
                const auto gas = static_cast<uint8_t>(
                    std::lround(std::clamp(wheel.axes[1], 0.f, 1.f) * 255.f));
                flags |= 1u;
                if (wheel.gear == -1)
                {
                    c.wr8(body + 0x846, 0);
                    c.wr8(body + 0x847, gas);
                    flags |= 4u;
                }
                else
                {
                    c.wr8(body + 0x846, gas);
                    if (wheel.gear != -2 || wheel.shift_up_bound)
                        c.wr8(body + 0x847, 0);
                }
            }
            else if (wheel.shift_up_bound || wheel.gear != -2)
            {
                c.wr8(body + 0x847, 0);
            }
            if (wheel.present[2])
            {
                const auto brk = static_cast<uint8_t>(
                    std::lround(std::clamp(wheel.axes[2], 0.f, 1.f) * 255.f));
                c.wr8(body + 0x848, brk);
                flags |= 2u;
                // Without an H-pattern shifter, brake-at-stop smoothly engages reverse.
                if (wheel.gear == -2 && (c.rd32(body + 0xf0) & 4u) && brk >= 15 &&
                    c.rd8(body + 0x846) == 0 && c.rd8(body + 0x847) == 0)
                {
                    const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
                    const float speed = std::abs(c.rdf32(body + 0x424)) * hz * (1.f / 60.f);
                    const float reverse_threshold = (60.f / hz) * 0.15f;
                    if (c.rd32(body + 0xa0) == 1u || speed < reverse_threshold)
                    {
                        c.wr8(body + 0x847, brk);
                        c.wr8(body + 0x848, 0);
                        flags |= 4u;
                    }
                }
            }
            if (wheel.present[4] || wheel.handbrake_button_bound)
            {
                uint8_t hb = 0;
                if (wheel.present[4])
                {
                    hb = static_cast<uint8_t>(
                        std::lround(std::clamp(wheel.axes[4], 0.f, 1.f) * 229.f));
                    flags |= 8u;
                }
                if (wheel.handbrake_button) hb = 229;
                c.wr8(body + 0x849, hb);
                if (hb) c.wr32(body + 0xf0, c.rd32(body + 0xf0) | 0x40u);
            }
            if (wheel.gear != -2)
            {
                c.wr8(body + 0x84a, 0);
                prev_wheel_shift_up = wheel.shift_up;
                prev_wheel_shift_down = wheel.shift_down;
            }
            else if (wheel.shift_up_bound || wheel.shift_down_bound)
            {
                const bool up_edge = wheel.shift_up && !prev_wheel_shift_up;
                const bool down_edge = wheel.shift_down && !prev_wheel_shift_down;
                prev_wheel_shift_up = wheel.shift_up;
                prev_wheel_shift_down = wheel.shift_down;
                c.wr8(body + 0x84a, up_edge ? 1u : down_edge ? 2u : 0u);
            }
            c.wr8(body + 0x84b, flags);
            return;
        }
        if (!use_modern) return;
        // After GO (flag 4), holding LT brakes while moving forward and smoothly shifts into
        // reverse once stopped (or while already in reverse), matching Gran Turismo 7.
        const uint8_t gas = c.rd8(body + 0x846);
        const uint8_t rev = c.rd8(body + 0x847);
        const uint8_t brk = c.rd8(body + 0x848);
        if ((c.rd32(body + 0xf0) & 4u) && brk >= 30 && gas == 0 && rev == 0)
        {
            const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
            const float speed = std::abs(c.rdf32(body + 0x424)) * hz * (1.f / 60.f);
            const float reverse_threshold = (60.f / hz) * 0.15f;
            if (c.rd32(body + 0xa0) == 1u || speed < reverse_threshold)
            {
                c.wr8(body + 0x847, brk);
                c.wr8(body + 0x848, 0);
                c.wr8(body + 0x84b, uint8_t(c.rd8(body + 0x84b) | 4u));
            }
        }
    }
}

void XboxInput::drivetrain(Cpu& c)
{
    const uint32_t body = c.eip == 0x35f00 ? c.r[1] : c.r[6];
    if (!body || body != c.rd32(0x4e3f38) || !(c.rd32(body + 0xf0) & 4u) ||
        !c.rd32(0x523270) || c.rd32(0x52326c) == 5)
        return;
    sgt::host::WheelInput::State wheel{};
    {
        std::lock_guard guard(lock);
        wheel = latest_wheel;
    }
    if (!wheel.present[3] && wheel.gear == -2)
        return;

    const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
    const float speed = std::abs(c.rdf32(body + 0x424)) * hz / 60.f;
    const bool rolling_back = c.rd32(body + 0x524) != 0;
    const bool unsafe_reverse = wheel.gear == -1 && !rolling_back && speed > 0.25f;
    const bool unsafe_forward = wheel.gear >= 1 && rolling_back && speed > 0.25f;

    if (c.eip == 0x35f00)
    {
        if (wheel.gear != -2)
        {
            const uint32_t profile = c.rd32(body + 0x6c);
            if (!profile) return;
            const int max_gears = int(std::clamp<uint16_t>(c.rd16(profile + 0xf0), 1u, 6u));
            // Keep transmission in manual mode while an H-pattern shifter is active.
            c.wr32(body + 0x68, 1u);
            if (wheel.gear >= 1 && !unsafe_forward)
            {
                const int target = (std::min)(wheel.gear, max_gears) - 1;
                const bool changed = c.rd32(body + 0xa0) != 0u || int(c.rd32(body + 0x9c)) != target;
                c.wr32(body + 0xa0, 0u);
                c.wr32(body + 0x9c, uint32_t(target));
                c.wr32(body + 0xa8, 0u);
                if (changed) c.wr32(body + 0xf0, c.rd32(body + 0xf0) | 0x80u);
            }
            else if (wheel.gear == -1 && !unsafe_reverse)
            {
                const bool changed = c.rd32(body + 0xa0) != 1u || c.rd32(body + 0x9c) != 7u;
                c.wr32(body + 0xa0, 1u);
                c.wr32(body + 0x9c, 7u);
                c.wr32(body + 0xa8, 0u);
                if (changed) c.wr32(body + 0xf0, c.rd32(body + 0xf0) | 0x80u);
            }
            else
            {
                // Neutral or rejected direction change: uncouple clutch so engine can rev freely.
                c.wr8(body + 0xa4, 0u);
            }
        }
        if (wheel.present[3] && wheel.axes[3] >= 0.85f)
            c.wr8(body + 0xa4, 0u);
        return;
    }

    if (c.eip == 0x39f8f)
    {
        float engage = 1.f;
        if (wheel.gear == 0 || unsafe_reverse || unsafe_forward)
            engage = 0.f;
        if (wheel.present[3])
            engage *= std::clamp((0.85f - wheel.axes[3]) / 0.70f, 0.f, 1.f);
        if (engage < 1.f)
        {
            c.wrf32(body + 0x5e0, c.rdf32(body + 0x5e0) * engage);
            if (engage <= 0.01f)
                c.wr8(body + 0xa4, 0u);
        }
    }
}

void XboxInput::player_feedback(Cpu& c)
{
    const auto body = c.r[1];
    if (!body || body != c.rd32(0x4e3f38) || !(c.rd32(body + 0xf0) & 4) ||
        !c.rd32(0x523270) || c.rd32(0x52326c) == 5) return;
    std::lock_guard guard(lock);
    if (!ps5_available && !wheel_ffb_available) return;
    const auto profile = c.rd32(body + 0x6c);
    if (!profile) return;
    const float hz = float((std::max)(1u, c.rd32(0x4e4320)));
    rpm_fraction = sgt::host::feedback_unit(c.rdf32(body + 0x7c) / (std::max)(1.f, c.rdf32(profile + 0x100)));
    wheel_speed_mps = std::abs(c.rdf32(body + 0x424)) * hz;
    speed_fraction = sgt::host::feedback_unit(wheel_speed_mps / 60.f);
    const float front_slip = std::abs(c.rdf32(body + 0x414));
    const float rear_slip = std::abs(c.rdf32(body + 0x418));
    const float flag_slip = (c.rd32(body + 0xf0) & 0x200) ? 1.f : 0.f;
    tire_slip = sgt::host::feedback_unit((std::max)(flag_slip, (std::max)(front_slip, rear_slip)));
    current_gear = c.rd32(body + 0x9c);
    const float vx = c.rdf32(body + 0x3c8), vz = c.rdf32(body + 0x3d0);
    if (feedback_body == body)
    {
        const float dv = std::hypot(vx - prev_vx, vz - prev_vz) * hz / 60.f;
        if (dv > 0.08f && dv < 4.f)
            impact_pulse = (std::max)(impact_pulse, sgt::host::feedback_unit((dv - 0.08f) * 2.5f));
    }
    feedback_body = body;
    prev_vx = vx;
    prev_vz = vz;
    vehicle_tick = SDL_GetTicks();
}

void XboxInput::sample()
{
    std::unique_lock guard(lock);
    if (renderer)
    {
        retry_enabled = sgt::host::renderer_qol(renderer, "quick_race_retry");
        backups_enabled = sgt::host::renderer_qol(renderer, "save_backup_rotation");
        unused_cars = sgt::host::renderer_enable_unused_cars(renderer);
        online_prize_cars = sgt::host::renderer_enable_online_prize_cars(renderer);
        all_cars_buyable = sgt::host::renderer_all_cars_buyable(renderer);
        hood_enabled = sgt::host::renderer_qol(renderer, "hood_camera");
        orbit_enabled = sgt::host::renderer_driving_camera_orbit(renderer);
        camera_fov = sgt::host::renderer_camera_fov(renderer);
        camera_speed_fov = sgt::host::renderer_camera_speed_fov(renderer);
        camera_chase_distance = sgt::host::renderer_camera_chase_distance(renderer);
        camera_chase_height = sgt::host::renderer_camera_chase_height(renderer);
        camera_chase_stiffness = sgt::host::renderer_camera_chase_stiffness(renderer);
        camera_look_to_apex = sgt::host::renderer_camera_look_to_apex(renderer);
        modern_controls_enabled = sgt::host::renderer_qol(renderer, "modern_controls");
    }
    input.wheel().refresh_xbox_motors();
    const auto wheel_state = input.wheel().state();
    latest_wheel = wheel_state;
    wheel_pedals = wheel_state.present[0] || wheel_state.present[1] || wheel_state.present[2];
    const auto& ws = sgt::host::wheel_settings();
    wheel_ffb_available = wheel_state.present[0] && ws.enabled && ws.force_feedback && ws.feedback_gain > 0.f;
    SDL_Window* win = renderer ? SDL_GetRenderWindow(renderer) : nullptr;
    const bool focused = !win || (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) != 0;
    for (unsigned i = 0; i < ports.size(); ++i)
    {
        auto& pad = ports[i];
        auto* gamepad = input.gamepad(i);
        pad.has_gamepad = gamepad != nullptr;
        const bool connected = i == 0 || gamepad; // Keyboard also owns port 1.
        const uint32_t bit = 1u << i;
        if (pad.connected != connected)
        {
            (connected ? inserted : removed) |= bit;
            if (connected) mask |= bit;
            else mask &= ~bit;
            pad.connected = connected;
            if (!connected)
                for (auto it = handles.begin(); it != handles.end();)
                    if (it->second == i) it = handles.erase(it); else ++it;
        }
        pad.vibration = (i == 0 && input.wheel().rumble_wheel()) || (gamepad && SDL_GetBooleanProperty(SDL_GetGamepadProperties(gamepad),
            SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false));
        const auto held = input.held(i);
        std::array<uint8_t, 18> report{};
        const unsigned digital[]{32768, 16384, 4096, 8192, 1024, 2048, 256, 512};
        for (unsigned j = 0; j < 8; ++j)
            if (held & digital[j]) report[0] |= uint8_t(1u << j);
        const unsigned analog[]{1, 2, 8, 16, 4, 32};
        for (unsigned j = 0; j < 6; ++j) report[2 + j] = held & analog[j] ? 255 : 0;
        auto axes = input.sticks[i];
        for (unsigned j = 0; j < 2; ++j)
        {
            report[8 + j] = input.triggers[i][j];
            if (!report[8 + j] && (held & (64u << j))) report[8 + j] = 255;
        }
        if (i == 0)
        {
            if (wheel_state.present[0]) axes[0] = static_cast<int16_t>(wheel_state.axes[0] * 32767);
            if (wheel_state.present[1]) report[9] = static_cast<uint8_t>(wheel_state.axes[1] * 255);
            if (wheel_state.present[2]) report[8] = static_cast<uint8_t>(wheel_state.axes[2] * 255);
            // Use the same Xbox X control as the wheel handbrake button.
            if (wheel_state.present[4])
                report[4] = (std::max)(report[4], static_cast<uint8_t>(wheel_state.axes[4] * 255));
        }
        for (unsigned j = 0; j < 4; ++j)
        {
            // SDL Y increases down; Xbox thumbstick Y increases up.
            int16_t axis = axes[j];
            if (j & 1) axis = static_cast<int16_t>((std::min)(32767, -int(axis)));
            std::memcpy(report.data() + 10 + j * 2, &axis, 2);
        }
        if (i == 0)
        {
            const auto now = SDL_GetTicks();
            const bool ps5_haptics = renderer && sgt::host::renderer_ps5_haptics(renderer);
            ps5_available = gamepad && SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_PS5 &&
                            ps5_haptics && !input.wheel().rumble_wheel();
            const bool photo_active = photo_mode && photo_mode->is_active();
            const bool active_drive = !photo_active && vehicle_tick && now - vehicle_tick < 120;
            if (ps5_available && (focused || verify_camera) && active_drive)
            {
                if (!ps5_driving || now - feedback_tick >= 16)
                {
                    input.gamepad_feedback(0, true, original_low / 65535.f, original_high / 65535.f,
                        report[9] / 255.f, report[8] / 255.f, rpm_fraction, speed_fraction, tire_slip,
                        impact_pulse, current_gear, ps5_driving ? (now - feedback_tick) * .001f : .016f);
                    impact_pulse = 0;
                    feedback_tick = now;
                    ps5_driving = true;
                }
            }
            else if (ps5_driving)
            {
                input.release_ps5_feedback(0);
                if (gamepad && SDL_GetGamepadType(gamepad) == SDL_GAMEPAD_TYPE_PS5)
                {
                    if ((focused || verify_camera) && !ps5_haptics && active_drive)
                        SDL_RumbleGamepad(gamepad, original_low, original_high, SDL_HAPTIC_INFINITY);
                    else
                        SDL_RumbleGamepad(gamepad, 0, 0, 0);
                }
                ps5_driving = false;
            }
            if (wheel_ffb_available && (focused || verify_camera) && active_drive)
            {
                input.wheel().feedback(wheel_state.axes[0], wheel_speed_mps, tire_slip, impact_pulse);
                if (!ps5_available) impact_pulse = 0;
                wheel_ffb_active = true;
            }
            else if (wheel_ffb_active)
            {
                input.wheel().stop_constant_feedback();
                wheel_ffb_active = false;
            }
        }
        if (i == 0 && photo_mode)
        {
            photo_mode->sample_gamepad(report, focused);
            photo_mode->mask_guest_input(report);
        }
        if (i == 0 && paint_studio)
        {
            const bool photo_active = photo_mode && photo_mode->is_active();
            paint_studio->sample_gamepad(report, focused, photo_active);
            paint_studio->mask_guest_input(report, photo_active);
        }
        if (report != pad.report) { pad.report = report; ++pad.packet; }
    }
    const auto port0_report = ports[0].report;
    auto* host_qol = qol;
    guard.unlock();
    if (host_qol) host_qol->sample_host(port0_report, focused);
}

uint32_t XboxInput::dispatch(Cpu& c, std::ostream& log)
{
    std::unique_lock guard(lock);
    const auto sp = c.r[4], first = c.rd32(sp + 4);
    unsigned cleanup = 0;
    constexpr uint32_t gamepad_type = 0x2915dc;
    switch (c.eip)
    {
    case 0x29273e: // XInitDevices
        log << "Xbox XInitDevices: SDL controller port mask " << mask << ".\n";
        cleanup = 8;
        break;
    case 0x292743: // XGetDevices
        c.r[0] = first == gamepad_type ? mask : 0;
        if (first == gamepad_type) inserted = removed = 0;
        cleanup = 4;
        break;
    case 0x292765: // XGetDeviceChanges
        c.wr32(c.rd32(sp + 8), first == gamepad_type ? inserted : 0);
        c.wr32(c.rd32(sp + 12), first == gamepad_type ? removed : 0);
        c.r[0] = first == gamepad_type && (inserted || removed);
        if (first == gamepad_type) inserted = removed = 0;
        cleanup = 12;
        break;
    case 0x2927d2: // XInputOpen
    {
        const auto port = c.rd32(sp + 8);
        if (c.rd32(sp + 16)) return c.stop(c.eip, "Custom Xbox input polling parameters");
        c.r[0] = 0;
        if (first == gamepad_type && port < ports.size() && c.rd32(sp + 12) == 0 && ports[port].connected)
        {
            handles.emplace(next_handle, port);
            c.r[0] = next_handle++;
        }
        cleanup = 16;
        break;
    }
    case 0x292828: // XInputClose
        handles.erase(first);
        cleanup = 4;
        break;
    default:
    {
        const auto found = handles.find(first);
        const auto out = c.rd32(sp + 8);
        cleanup = 8;
        c.r[0] = 1167; // ERROR_DEVICE_NOT_CONNECTED
        if (found == handles.end()) break;
        const auto port = found->second;
        const auto& pad = ports[port];
        c.r[0] = 0;
        if (c.eip == 0x292834) // XInputGetCapabilities, packed SDK 5659 layout
        {
            std::memset(c.host(out), 0, 25);
            c.wr8(out, 1); // standard gamepad
            c.wr16(out + 3, 0xff);
            std::memset(c.host(out + 5), 0xff, 16);
            if (pad.vibration) c.wr32(out + 21, UINT32_MAX);
        }
        else if (c.eip == 0x292a0c) // XInputGetState
        {
            uint32_t packet = pad.packet;
            auto report = pad.report;
            auto* host_qol = qol;
            guard.unlock();
            if (host_qol) host_qol->mask_guest_input(port, report);
            c.wr32(out, packet);
            std::memcpy(c.host(out + 4), report.data(), report.size());
        }
        else // XInputSetState
        {
            if (c.rd32(out + 4)) return c.stop(c.eip, "Xbox feedback completion event");
            struct Motors { sgt::host::GameInput& input; unsigned port; uint16_t low, high; bool ok; };
            Motors motors{input, port, c.rd16(out + 66), c.rd16(out + 68), false};
            if (port == 0)
            {
                original_low = motors.low;
                original_high = motors.high;
                if (ps5_driving) { c.wr32(out, 0); break; }
            }
            const auto rumble = [](void* data) {
                auto& m = *static_cast<Motors*>(data);
                if (!m.port && m.input.wheel().set_xbox_motors(m.low, m.high))
                    m.ok = true;
                else if (auto* pad = m.input.gamepad(m.port))
                    m.ok = SDL_RumbleGamepad(pad, m.low, m.high, SDL_HAPTIC_INFINITY);
            };
            guard.unlock();
            if (!SDL_RunOnMainThread(rumble, &motors, true) || !motors.ok) c.r[0] = 50;
            c.wr32(out, c.r[0]);
        }
        break;
    }
    }
    const auto caller = c.pop32();
    c.r[4] += cleanup;
    return caller;
}

void XboxInput::race_results(Cpu& c, std::ostream& log)
{
    const auto task = c.r[1], phase = c.rd32(task + 4);
    if (phase == 0)
    {
        retry_task = 0;
        retry_button_down = false;
        if ((c.rd32(0x4e4300) & 0x200) || c.rd32(0x52326c) == 5 || !c.rd32(0x523270)) return;
        retry_task = task;
        const auto* career = c.host(0x4e4328);
        career_before_race.assign(career, career + sgt::host::xbox_career_payload_size);
        return;
    }
    if (task != retry_task || phase != 9) return;
    const auto reason = c.rd32(task + 0x1c), remaining = c.rd32(task + 8), hz = c.rd32(0x4e4320);
    if ((reason != 1 && reason != 7 && reason != 11) || remaining > 30 * hz || remaining <= hz) return;
    bool enabled, pressed;
    {
        std::lock_guard guard(lock);
        enabled = retry_enabled;
        pressed = enabled && ports[0].report[4];
    }
    if (qol && enabled) qol->set_action_prompt("quick_retry", true, SDL_GetTicks());
    if (pressed && !retry_button_down)
    {
        std::memcpy(c.host(0x4e4328), career_before_race.data(), career_before_race.size());
        // 0x1252b0 handles reason 4 by tearing down the race and returning
        // this same coordinator to phase zero, before its parent pays prizes.
        c.wr32(task + 0x1c, 4);
        c.wr32(task + 8, hz + 1);
        retried_results = true;
        log << "Results retry discarded the attempt and requested the original race restart.\n" << std::flush;
    }
    retry_button_down = pressed;
}

std::pair<bool, bool> XboxInput::backup_controls()
{
    std::lock_guard guard(lock);
    return {backups_enabled, ports[0].report[5] != 0};
}

namespace
{
uint32_t f32_bits(float v)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

float rd_f32(const Cpu& c, uint32_t addr)
{
    const uint32_t bits = c.rd32(addr);
    float v = 0.f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

void enqueue_2d_sprite(Cpu& c, uint32_t tex_handle, float x, float y, float z,
                       float sx, float sy, float alpha, uint32_t flags, uint32_t rgb = 0xffffffffu)
{
    if (!tex_handle || c.rd32(0x498c30u) == 0)
        return;
    const uint32_t slot = c.rd32(0x6206f8u);
    if (slot > 0x5dbu)
        return;
    const uint32_t words[15]{
        tex_handle, f32_bits(x), f32_bits(y), f32_bits(z),
        f32_bits(sx), f32_bits(sy), 0u, 0u,
        f32_bits(1.f), f32_bits(1.f), 0u, f32_bits(alpha),
        flags, rgb, 0u
    };
    c.wr32(0x6206f8u, slot + 1u);
    const uint32_t off = slot * 0x74u;
    c.wr32(0x5f5f4cu + off, 0x5ee200u + c.rd32(0x5f5f44u) * 0x40u);
    c.wr32(0x5f5f50u + off, 0x5ee240u + c.rd32(0x620700u) * 0x40u);
    c.wr32(0x5f5f54u + off, 0x5ee240u + c.rd32(0x6206fcu) * 0x40u);
    c.wr32(0x5f5fb4u + off, 0u);
    std::memcpy(c.host(0x5f5f78u + off), words, sizeof(words));
    c.wr32(0x5f5f68u + off, 1u);
    const uint32_t zbits = words[3];
    c.wr32(0x5f5f48u + off, zbits);
    const uint32_t bucket = zbits & 0xffu;
    const uint32_t table = c.rd32(0x6288f8u);
    if (table)
    {
        c.wr32(0x5f5fb8u + off, c.rd32(table + bucket * 4u));
        c.wr32(table + bucket * 4u, 0x5f5f48u + off);
    }
}

void blend_pixel_bgra(std::vector<uint8_t>& canvas, unsigned w, unsigned h, int x, int y,
                      float r, float g, float b, float a)
{
    if (x < 0 || y < 0 || x >= int(w) || y >= int(h) || a <= 0.001f)
        return;
    a = std::clamp(a, 0.f, 1.f);
    uint8_t* dst = canvas.data() + (size_t(y) * w + size_t(x)) * 4u;
    const float da = float(dst[3]) / 255.f;
    const float out_a = a + da * (1.f - a);
    if (out_a <= 0.001f)
        return;
    const float inv = 1.f / out_a;
    const float ob = (b * a + float(dst[0]) * da * (1.f - a)) * inv;
    const float og = (g * a + float(dst[1]) * da * (1.f - a)) * inv;
    const float or_ = (r * a + float(dst[2]) * da * (1.f - a)) * inv;
    dst[0] = uint8_t(std::clamp(int(std::lround(ob)), 0, 255));
    dst[1] = uint8_t(std::clamp(int(std::lround(og)), 0, 255));
    dst[2] = uint8_t(std::clamp(int(std::lround(or_)), 0, 255));
    dst[3] = uint8_t(std::clamp(int(std::lround(out_a * 255.f)), 0, 255));
}

// Crisp razor-edged motorsport "X" emblem used for both the white maker tile badge and dark hero card.
void draw_racing_x_emblem(std::vector<uint8_t>& canvas, unsigned w, unsigned h,
                          float cx, float cy, float half_w, float half_h, bool on_white)
{
    const float thick1 = (std::max)(2.4f, half_h * 0.27f);
    const float thick2 = (std::max)(2.2f, half_h * 0.24f);
    const float gap = (std::max)(2.0f, half_h * 0.15f);
    // Sharp parallelogram blades cropped cleanly at top/bottom y = cy +/- half_h.
    const float slope1 = (half_w * 0.92f) / (std::max)(1.f, half_h);
    const float slope2 = -(half_w * 1.00f) / (std::max)(1.f, half_h);
    const float inv_n1 = 1.f / std::sqrt(1.f + slope1 * slope1);
    const float inv_n2 = 1.f / std::sqrt(1.f + slope2 * slope2);

    const auto blade_sd = [&](float px, float py, float slope, float inv_n, float thick) -> float
    {
        const float dx = px - cx;
        const float dy = py - cy;
        const float d_perp = std::abs(dx - dy * slope) * inv_n - thick;
        const float d_cap = std::abs(dy) - half_h;
        return (std::max)(d_perp, d_cap);
    };

    const int x0 = (std::max)(0, int(std::floor(cx - half_w * 1.5f)));
    const int x1 = (std::min)(int(w) - 1, int(std::ceil(cx + half_w * 1.5f)));
    const int y0 = (std::max)(0, int(std::floor(cy - half_h * 1.35f)));
    const int y1 = (std::min)(int(h) - 1, int(std::ceil(cy + half_h * 1.35f)));

    for (int y = y0; y <= y1; ++y)
    {
        for (int x = x0; x <= x1; ++x)
        {
            const float px = float(x) + 0.5f;
            const float py = float(y) + 0.5f;
            const float v = std::clamp((py - (cy - half_h)) / (2.f * half_h), 0.f, 1.f);

            // Soft studio drop shadow under emblem on the dark hero card.
            if (!on_white)
            {
                const float s1 = blade_sd(px - 5.f, py - 7.f, slope1, inv_n1, thick1);
                const float s2 = blade_sd(px - 5.f, py - 7.f, slope2, inv_n2, thick2);
                const float sh_d = (std::min)(s1, s2);
                if (sh_d < 12.f)
                {
                    const float sh = std::clamp((12.f - sh_d) / 16.f, 0.f, 1.f);
                    blend_pixel_bgra(canvas, w, h, x, y, 0.f, 0.f, 0.f, sh * 0.48f);
                }
            }

            // Primary diagonal blade (top-left -> bottom-right), clipped cleanly across the crimson slash.
            const float sd1 = blade_sd(px, py, slope1, inv_n1, thick1);
            const float d2_perp = std::abs((px - cx) - (py - cy) * slope2) * inv_n2;
            const float a1 = std::clamp((0.75f - sd1) / 1.5f, 0.f, 1.f);
            const float cut = std::clamp((d2_perp - (thick2 + gap - 0.75f)) / 1.5f, 0.f, 1.f);
            const float stroke1 = a1 * cut;
            if (stroke1 > 0.001f)
            {
                if (on_white)
                {
                    const float sheen = 1.f - v * 0.22f;
                    blend_pixel_bgra(canvas, w, h, x, y, 26.f * sheen, 32.f * sheen, 44.f * sheen, stroke1);
                }
                else
                {
                    // Brushed metallic vertical sheen with subtle specular ridge.
                    const float metal = 0.68f + 0.32f * (1.f - v) + 0.10f * std::exp(-std::pow((v - 0.25f) * 5.f, 2.f));
                    blend_pixel_bgra(canvas, w, h, x, y, 218.f * metal, 228.f * metal, 242.f * metal, stroke1);
                }
            }

            // Secondary high-speed crimson racing slash (bottom-left -> top-right).
            const float sd2 = blade_sd(px, py, slope2, inv_n2, thick2);
            const float stroke2 = std::clamp((0.75f - sd2) / 1.5f, 0.f, 1.f);
            if (stroke2 > 0.001f)
            {
                const float hi = std::exp(-std::pow((v - 0.22f) * 4.5f, 2.f)) * 24.f;
                const float r = 232.f - v * 32.f + hi;
                const float g = 62.f - v * 28.f + hi * 0.6f;
                const float b = 34.f - v * 6.f + hi * 0.3f;
                blend_pixel_bgra(canvas, w, h, x, y, r, g, b, stroke2);
            }
        }
    }
}

void blit_centered_text(std::vector<uint8_t>& canvas, unsigned w, unsigned h,
                        const char16_t* text, float cx, float cy, float max_w, float max_h,
                        uint8_t cr, uint8_t cg, uint8_t cb, float alpha,
                        bool extra_bold, bool drop_shadow)
{
    int mw = 0, mh = 0;
    std::vector<uint8_t> mask;
    if (!sgt::greek::rasterize_text_mask(text, (std::max)(24.f, max_h * 1.35f), extra_bold, mw, mh, mask))
        return;
    int mx0 = mw, my0 = mh, mx1 = -1, my1 = -1;
    for (int y = 0; y < mh; ++y)
    {
        for (int x = 0; x < mw; ++x)
        {
            if (mask[size_t(y) * mw + size_t(x)] >= 8u)
            {
                if (x < mx0) mx0 = x;
                if (y < my0) my0 = y;
                if (x > mx1) mx1 = x;
                if (y > my1) my1 = y;
            }
        }
    }
    if (mx0 > mx1 || my0 > my1)
        return;
    const float tw = float(mx1 - mx0 + 1);
    const float th = float(my1 - my0 + 1);
    const float scale = (std::min)(max_w / tw, max_h / th);
    const float dw = tw * scale;
    const float dh = th * scale;
    const float dst_x0 = cx - dw * 0.5f;
    const float dst_y0 = cy - dh * 0.5f;

    auto sample_mask = [&](float sx, float sy) -> float
    {
        if (sx < 0.f || sy < 0.f || sx > float(mw - 1) || sy > float(mh - 1))
            return 0.f;
        const int x0 = int(sx), y0 = int(sy);
        const int x1 = (std::min)(x0 + 1, mw - 1);
        const int y1 = (std::min)(y0 + 1, mh - 1);
        const float fx = sx - float(x0), fy = sy - float(y0);
        const float v00 = float(mask[size_t(y0) * mw + size_t(x0)]);
        const float v10 = float(mask[size_t(y0) * mw + size_t(x1)]);
        const float v01 = float(mask[size_t(y1) * mw + size_t(x0)]);
        const float v11 = float(mask[size_t(y1) * mw + size_t(x1)]);
        return ((v00 * (1.f - fx) + v10 * fx) * (1.f - fy) + (v01 * (1.f - fx) + v11 * fx) * fy) / 255.f;
    };

    const float sh_dx = (std::max)(1.5f, dh * 0.06f);
    const float sh_dy = (std::max)(1.5f, dh * 0.07f);
    const int ix0 = (std::max)(0, int(std::floor(dst_x0 - 2.f)));
    const int iy0 = (std::max)(0, int(std::floor(dst_y0 - 2.f)));
    const int ix1 = (std::min)(int(w) - 1, int(std::ceil(dst_x0 + dw + sh_dx + 2.f)));
    const int iy1 = (std::min)(int(h) - 1, int(std::ceil(dst_y0 + dh + sh_dy + 2.f)));

    for (int y = iy0; y <= iy1; ++y)
    {
        for (int x = ix0; x <= ix1; ++x)
        {
            if (drop_shadow)
            {
                const float ssx = float(mx0) + (float(x) - sh_dx - dst_x0) / scale;
                const float ssy = float(my0) + (float(y) - sh_dy - dst_y0) / scale;
                const float sa = sample_mask(ssx, ssy);
                if (sa > 0.005f)
                    blend_pixel_bgra(canvas, w, h, x, y, 8.f, 12.f, 18.f, sa * alpha * 0.45f);
            }
            const float sx = float(mx0) + (float(x) - dst_x0) / scale;
            const float sy = float(my0) + (float(y) - dst_y0) / scale;
            const float fa = sample_mask(sx, sy);
            if (fa > 0.005f)
                blend_pixel_bgra(canvas, w, h, x, y, float(cr), float(cg), float(cb), fa * alpha);
        }
    }
}

std::vector<uint8_t> flip_vertical_bgra(const std::vector<uint8_t>& top_down, unsigned w, unsigned h)
{
    std::vector<uint8_t> out(top_down.size());
    const size_t row_bytes = size_t(w) * 4u;
    for (unsigned y = 0; y < h; ++y)
        std::memcpy(out.data() + size_t(h - 1u - y) * row_bytes, top_down.data() + size_t(y) * row_bytes, row_bytes);
    return out;
}

std::vector<uint8_t> build_unused_badge_bgra(unsigned w, unsigned h)
{
    // Retail maker tile textures (64x32) have transparent horizontal padding outside
    // the ~45x32 white card so the red cursor bracket and drop shadow align cleanly.
    std::vector<uint8_t> canvas(size_t(w) * h * 4u, 0u);
    const unsigned x0 = (w * 15u + 50u) / 100u;
    const unsigned x1 = w - x0;
    const unsigned y0 = 0u;
    const unsigned y1 = h;
    for (unsigned y = y0; y < y1; ++y)
    {
        for (unsigned x = x0; x < x1; ++x)
        {
            uint8_t* p = canvas.data() + (size_t(y) * w + size_t(x)) * 4u;
            const bool edge = x < x0 + 2u || x + 2u >= x1 || y < y0 + 2u || y + 2u >= y1;
            const uint8_t shade = edge ? 236u : 255u;
            p[0] = shade;
            p[1] = shade;
            p[2] = shade;
            p[3] = 255u;
        }
    }
    const float card_w = float(x1 - x0);
    const float card_h = float(y1 - y0);
    draw_racing_x_emblem(canvas, w, h, float(w) * 0.5f, float(h) * 0.5f, card_w * 0.28f, card_h * 0.34f, true);
    return flip_vertical_bgra(canvas, w, h);
}

std::vector<uint8_t> build_unused_banner_bgra(unsigned w, unsigned h, bool greek)
{
    std::vector<uint8_t> canvas(size_t(w) * h * 4u, 0u);
    const char16_t* title = greek ? u"Α Κ Υ Κ Λ Ο Φ Ο Ρ Η Τ Α" : u"U N R E L E A S E D";
    blit_centered_text(canvas, w, h, title, float(w) * 0.5f, float(h) * 0.5f,
                       float(w) * 0.78f, float(h) * 0.58f, 255, 255, 255, 1.f, false, true);
    return flip_vertical_bgra(canvas, w, h);
}

std::vector<uint8_t> build_unused_hero_bgra(unsigned w, unsigned h, bool greek)
{
    std::vector<uint8_t> canvas(size_t(w) * h * 4u, 0u);
    // Hero quad is centered at x=460 (extending past x=640 on the right and tucked behind
    // the slanted metal panel on the left); u=0.525 sits dead-center in the visible right half.
    const float cx = float(w) * 0.525f;
    const float cy = float(h) * 0.44f;
    for (unsigned y = 0; y < h; ++y)
    {
        for (unsigned x = 0; x < w; ++x)
        {
            const float nx = (float(x) - cx) / float(w);
            const float ny = (float(y) - cy) / float(h);
            const float radial = std::clamp(1.f - std::sqrt(nx * nx * 1.6f + ny * ny * 1.7f), 0.f, 1.f);
            float r = 14.f + radial * 28.f;
            float g = 19.f + radial * 36.f;
            float b = 29.f + radial * 50.f;

            // Subtle diagonal studio spotlight band.
            const float diag = std::abs((float(x) / float(w)) * 0.75f + (float(y) / float(h)) * 0.65f - 0.76f);
            const float sheen = std::clamp(1.f - diag * 3.8f, 0.f, 1.f);
            r += sheen * 18.f;
            g += sheen * 24.f;
            b += sheen * 32.f;

            // Faint brushed scanlines and blueprint grid.
            if ((y % 4u) == 0u)
            {
                r += 4.f;
                g += 5.f;
                b += 6.f;
            }
            if ((x % 36u) == 0u || (y % 36u) == 0u)
            {
                r += 10.f;
                g += 15.f;
                b += 22.f;
            }

            uint8_t* p = canvas.data() + (size_t(y) * w + size_t(x)) * 4u;
            p[0] = uint8_t(std::clamp(int(std::lround(b)), 0, 255));
            p[1] = uint8_t(std::clamp(int(std::lround(g)), 0, 255));
            p[2] = uint8_t(std::clamp(int(std::lround(r)), 0, 255));
            p[3] = 255u;
        }
    }

    draw_racing_x_emblem(canvas, w, h, cx, cy, float(w) * 0.145f, float(h) * 0.145f, false);

    // Subtle crimson-silver accent divider bar below the title.
    const int bar_y0 = int(std::lround(float(h) * 0.715f));
    const int bar_y1 = (std::min)(int(h) - 1, bar_y0 + (std::max)(2, int(h / 160u)));
    const int bar_x0 = int(std::lround(cx - float(w) * 0.21f));
    const int bar_x1 = int(std::lround(cx + float(w) * 0.21f));
    for (int y = bar_y0; y <= bar_y1; ++y)
    {
        for (int x = bar_x0; x <= bar_x1; ++x)
        {
            const float t = float(x - bar_x0) / float((std::max)(1, bar_x1 - bar_x0));
            const float fade = std::sin(t * 3.14159265f);
            blend_pixel_bgra(canvas, w, h, x, y, 232.f, 70.f, 44.f, fade * 0.9f);
        }
    }

    const char16_t* heading = greek ? u"ΑΚΥΚΛΟΦΟΡΗΤΑ & ΗΜΙΤΕΛΗ" : u"UNRELEASED & UNFINISHED";
    const char16_t* subhead = greek ? u"11 ΚΟΜΜΕΝΑ ΑΥΘΕΝΤΙΚΑ ΜΟΝΤΕΛΑ" : u"11 CUT ORIGINAL MODELS";
    blit_centered_text(canvas, w, h, heading, cx, float(h) * 0.665f,
                       float(w) * 0.50f, float(h) * 0.056f, 244, 248, 255, 0.98f, true, true);
    blit_centered_text(canvas, w, h, subhead, cx, float(h) * 0.770f,
                       float(w) * 0.46f, float(h) * 0.040f, 174, 192, 218, 0.95f, false, true);
    return flip_vertical_bgra(canvas, w, h);
}
} // namespace

// The translated shop owns loading, paint selection, price, payment and ownership.
void XboxInput::car_shop(Cpu& c, std::ostream& log)
{
    if (c.eip == 0x50650)
    {
        const auto shop = c.r[1];
        const auto state = c.rd32(shop + 4u);
        const auto grid = c.rd32(shop + 0x24u);
        if (state == 0)
            unused_return_pending = false;
        if (!grid)
        {
            car_shop_grid = 0;
            shop_shortcut_down = false;
            return;
        }
        const bool new_grid = (grid != car_shop_grid);
        car_shop_grid = grid;
        if (state != 3)
        {
            shop_shortcut_down = false;
            return;
        }
        bool enabled = false;
        {
            std::lock_guard guard(lock);
            enabled = unused_cars;
        }
        const uint32_t grid_state = c.rd32(grid + 0xccu);
        if (enabled)
        {
            // Expose the 30th maker tile (index 29, Row 7 Col 1 right beside VEMAC).
            // Because maker_ids[29] overlaps count at grid + 0xb8, confirming slot 29
            // naturally sets confirmed_maker_id (grid + 0xd0) to 30.
            if (grid_state >= 1u && grid_state <= 3u)
            {
                if (c.rd32(grid + 0xb8u) != 30u)
                    c.wr32(grid + 0xb8u, 30u);
                if (new_grid && unused_return_pending && grid_state <= 2u)
                {
                    c.wr32(grid + 0x38u, 29u);
                    c.wr32(grid + 0x3cu, 29u);
                    c.wr32(grid + 0x40u, 4u);
                    unused_return_pending = false;
                }
            }
            if (grid_state == 4u && (c.rd32(grid + 0xd0u) == 30u || c.rd32(grid + 0x38u) == 29u))
            {
                // Maker zero supplies the ordinary showroom and purchase interface;
                // 0x4bf80 replaces its private catalog with the 11 unused models.
                c.wr32(grid + 0xd0u, 0u);
                unused_selected = true;
                unused_return_pending = true;
            }
        }
        else
        {
            unused_return_pending = false;
            if (c.rd32(grid + 0xb8u) > 29u)
                c.wr32(grid + 0xb8u, 29u);
            if (c.rd32(grid + 0x38u) == 29u)
            {
                c.wr32(grid + 0x38u, 28u);
                c.wr32(grid + 0x3cu, 28u);
            }
            if (c.rd32(grid + 0x3cu) == 29u)
                c.wr32(grid + 0x3cu, 28u);
            if (c.rd32(grid + 0xd4u) == 29u)
                c.wr32(grid + 0xd4u, 28u);
        }
        shop_shortcut_down = false;
    }
    else if (c.rd32(c.r[4]) == 0x5038c)
    {
        unused_showroom = unused_selected ? c.r[1] : 0;
        if (!unused_selected)
        {
            bool unlock_online = true;
            bool unlock_all = false;
            {
                std::lock_guard guard(lock);
                unlock_online = online_prize_cars;
                unlock_all = all_cars_buyable;
            }
            if (unlock_all)
            {
                // Rebuild the private showroom catalog copy from the full retail manufacturer table
                // (0x416920) so prize-only (0x0020), hidden prize (0x0040), stage-locked (0x0010),
                // Chronicle (0x0080) and Xbox Live (0x0100) cars are all buyable without mutating
                // retail tables or save data.
                const auto shop = c.r[1], list = c.rd32(shop + 0x324u);
                const uint32_t maker = c.rd32(shop + 0x2e0u);
                if (list && maker < 29u)
                {
                    const uint32_t src_base = 0x416920u + maker * 0x584u;
                    const uint16_t owned_total = c.rd16(0x4e4488u);
                    unsigned out = 0;
                    unsigned unlocked = 0;
                    for (unsigned i = 0; i < 351u; ++i)
                    {
                        const uint16_t model = c.rd16(src_base + 6u + 2u * i);
                        if (model == 0xffffu)
                            break;
                        const uint16_t orig_flags = c.rd16(src_base + 0x2c4u + 2u * i);
                        if (orig_flags & 0x01f0u)
                            ++unlocked;
                        const uint16_t buyable_flags = uint16_t((orig_flags & ~0x01f0u) | 0x0001u);
                        c.wr16(list + 6u + 2u * out, model);
                        c.wr16(list + 0x2c4u + 2u * out, buyable_flags);
                        unsigned count = 0;
                        for (unsigned j = 0; j < owned_total; ++j)
                            count += c.rd16(0x4e4712u + 0x2a0u * j) == model;
                        c.wr8(shop + 0x328u + out, uint8_t(count));
                        ++out;
                    }
                    for (unsigned i = out; i < 351u; ++i)
                    {
                        c.wr16(list + 6u + 2u * i, 0xffffu);
                        c.wr16(list + 0x2c4u + 2u * i, 0u);
                        c.wr8(shop + 0x328u + i, 0u);
                    }
                    if (unlocked)
                        log << "All cars buyable unlocked " << unlocked << " special/prize car(s) in maker " << maker << " showroom.\n" << std::flush;
                }
            }
            else if (unlock_online)
            {
                // Clear flag 0x0100 (Xbox Live competition download lock, 0x4c217/0x56d70) on the
                // private showroom catalog copy so the 9 Live prize cars are buyable inside their
                // original retail manufacturers without mutating retail tables or save data.
                const auto shop = c.r[1], list = c.rd32(shop + 0x324);
                unsigned unlocked = 0;
                if (list)
                {
                    for (unsigned i = 0; i < 351; ++i)
                    {
                        if (c.rd16(list + 6 + 2 * i) == 0xffffu)
                            break;
                        const uint16_t flags = c.rd16(list + 0x2c4 + 2 * i);
                        if (flags & 0x0100u)
                        {
                            c.wr16(list + 0x2c4 + 2 * i, uint16_t((flags & ~0x0100u) | 0x0001u));
                            ++unlocked;
                        }
                    }
                }
                if (unlocked)
                    log << "Unlocked " << unlocked << " Xbox Live prize car(s) in retail showroom.\n" << std::flush;
            }
            return;
        }
        // 0x4ffe0 built a private showroom catalog. Replace it before 0x4bf80
        // loads the first car, leaving every retail manufacturer table intact.
        constexpr uint16_t models[]{91,92,100,110,131,137,138,139,140,172,173};
        const auto shop = c.r[1], list = c.rd32(shop + 0x324);
        for (unsigned i = 0; i < 351; ++i)
        {
            const unsigned model = i < std::size(models) ? models[i] : 0xffff;
            c.wr16(list + 6 + 2*i, uint16_t(model));
            c.wr16(list + 0x2c4 + 2*i, i < std::size(models) ? 1 : 0);
            unsigned count = 0;
            if (i < std::size(models))
                for (unsigned j = 0; j < c.rd16(0x4e4488); ++j)
                    count += c.rd16(0x4e4712 + 0x2a0*j) == model;
            c.wr8(shop + 0x328 + i, uint8_t(count));
        }
        unused_selected = false;
        log << "Opened Unreleased & unfinished with 11 unused original models.\n" << std::flush;
    }
}

void XboxInput::car_shop_grid_draw(Cpu& c, XboxGraphics* graphics)
{
    if (c.eip == 0x7c6d0u)
    {
        if (car_shop_grid != 0 && c.r[1] == car_shop_grid && c.rd32(car_shop_grid + 0xb8u) == 30u)
        {
            // Keep 0x7c6d0 within the 29 retail manufacturer slots (no OOB read on slot 29).
            c.wr32(car_shop_grid + 0xb8u, 29u);
            unused_grid_clamped = true;
        }
        return;
    }
    if (c.eip != 0x86e43u || !unused_grid_clamped)
        return;
    unused_grid_clamped = false;
    const uint32_t grid = car_shop_grid;
    if (!grid)
        return;
    c.wr32(grid + 0xb8u, 30u);
    if (!graphics || !graphics->memory())
        return;

    // Allocate persistent guest space for our 3 cloned sprite objects + D3DTexture headers + unique DMA offsets.
    if (!unused_sprite_pool)
    {
        unused_sprite_pool = graphics->memory()->allocate_contiguous(c, 4096u, 0u, 0xffffffffu, 4096u);
        if (!unused_sprite_pool)
            return;
        std::memset(c.host(unused_sprite_pool), 0, 4096u);
    }

    const bool greek = graphics->is_greek_language();
    const uint32_t vemac_badge_id = uint16_t(c.rd16(0x416924u + 28u * 0x584u));
    const uint32_t template_ids[3]{vemac_badge_id, 0x3bafu, 0x3bd3u};
    uint32_t cloned_sprites[3]{};

    for (unsigned slot = 0; slot < 3u; ++slot)
    {
        const uint32_t id = template_ids[slot];
        if ((c.rd32(0x5c351cu + id * 8u) & 7u) != 2u)
            continue;
        const uint32_t orig_sprite = c.rd32(0x5c3518u + id * 8u);
        if (!orig_sprite)
            continue;
        const uint32_t hdr_off = ((c.rd32(orig_sprite + 12u) & 3u) == 1u) ? 0x114u : 0x38u;
        const uint32_t orig_hdr = c.rd32(orig_sprite + hdr_off);
        if (!orig_hdr)
            continue;

        const uint32_t clone_sprite = unused_sprite_pool + slot * 0x200u;
        const uint32_t clone_hdr = clone_sprite + 0x180u;
        const uint32_t sentinel_addr = unused_sprite_pool + 0x600u + slot * 0x40u;
        const uint32_t dma_offset = graphics->memory()->physical_address(c, sentinel_addr);

        if (unused_template_sprite[slot] != orig_sprite || unused_template_header[slot] != orig_hdr)
        {
            std::memcpy(c.host(clone_sprite), c.host(orig_sprite), 0x140u);
            std::memcpy(c.host(clone_hdr), c.host(orig_hdr), 0x20u);
            c.wr32(clone_hdr + 4u, dma_offset);
            c.wr32(clone_sprite + hdr_off, clone_hdr);
            unused_template_sprite[slot] = orig_sprite;
            unused_template_header[slot] = orig_hdr;
        }

        const uint32_t src_w = (std::max)(1u, c.rd32(orig_sprite + 0x24u));
        const uint32_t src_h = (std::max)(1u, c.rd32(orig_sprite + 0x28u));
        const int lang_key = greek ? 1 : 0;
        if (unused_art_w[slot] != src_w || unused_art_h[slot] != src_h || unused_art_lang[slot] != lang_key)
        {
            const uint32_t max_dim = slot == 2u ? 1024u : 512u;
            const uint32_t scale = (std::min)({4u, (std::max)(1u, max_dim / src_w), (std::max)(1u, max_dim / src_h)});
            const uint32_t out_w = src_w * scale;
            const uint32_t out_h = src_h * scale;
            std::vector<uint8_t> bgra = slot == 0u ? build_unused_badge_bgra(out_w, out_h)
                                      : slot == 1u ? build_unused_banner_bgra(out_w, out_h, greek)
                                                   : build_unused_hero_bgra(out_w, out_h, greek);
            graphics->register_custom_sprite_texture(dma_offset, out_w, out_h, std::move(bgra));
            unused_art_w[slot] = src_w;
            unused_art_h[slot] = src_h;
            unused_art_lang[slot] = lang_key;
        }
        cloned_sprites[slot] = clone_sprite;
    }

    const int32_t scroll_row = int32_t(c.rd32(grid + 0x40u));
    const int32_t selected = int32_t(c.rd32(grid + 0x38u));
    const int32_t prev_selected = int32_t(c.rd32(grid + 0x3cu));
    const int32_t grid_state = int32_t(c.rd32(grid + 0xccu));
    const int16_t anim = int16_t(c.rd16(grid + 0x12u));
    const int16_t pulse = int16_t(c.rd16(grid + 0x14u));
    const int32_t pulse_tri = pulse < 30 ? pulse : 60 - pulse;

    // 1. Draw tile 29 in the 4x4 maker grid (matches 0x7c6d0 coordinates, Z order, shadow, glow & cursor).
    if (29 >= scroll_row * 4 && 29 < scroll_row * 4 + 16)
    {
        float scale_unselected = 1.f;
        float scale_selected = 1.f;
        if (grid_state == 3)
        {
            scale_unselected = float(10 - anim) * 0.1f;
            scale_selected = float(anim) * 0.1f;
        }
        else if (grid_state == 4 || grid_state == 5)
        {
            scale_unselected = 0.f;
        }

        const int32_t local_slot = 29 - scroll_row * 4;
        const int32_t row = local_slot / 4;
        const int32_t col = local_slot % 4;
        const float tile_x = float((col * 5 - row) * 12 + 112);
        const float tile_y = float(row * 42 + 164);
        const float scale_x = rd_f32(c, 0x59cf7cu);
        const bool has_shadow = (c.rd32(0x5e10c4u) & 7u) == 2u;
        const bool has_glow = (c.rd32(0x5e10dcu) & 7u) == 2u;
        const bool has_cursor = (c.rd32(0x5e117cu) & 7u) == 2u;

        if (selected == 29)
        {
            if (cloned_sprites[0])
                enqueue_2d_sprite(c, cloned_sprites[0], tile_x - 1.f, tile_y - 1.f, 0.11f,
                                  scale_x, scale_selected, 1.f, 0x100au);
            if (has_shadow)
                enqueue_2d_sprite(c, c.rd32(0x5e10c0u), tile_x + 4.f, tile_y + 4.f, 0.12f,
                                  scale_x, scale_selected, 0.8f, 0x100au);
            if (has_glow)
                enqueue_2d_sprite(c, c.rd32(0x5e10d8u), tile_x, tile_y, 0.11f,
                                  scale_x, scale_selected, float(pulse_tri) * (1.f / 150.f), 0x100au);

            float cursor_x = tile_x;
            float cursor_y = tile_y;
            if (prev_selected != 0x62 && prev_selected != 99)
            {
                const int32_t prev_local = prev_selected - scroll_row * 4;
                const int32_t prow = prev_local >= 0 ? prev_local / 4 : (prev_local - 3) / 4;
                const int32_t pcol = prev_local - prow * 4;
                const float prev_x = float((pcol * 5 - prow) * 12 + 112);
                const float prev_y = float(prow * 42 + 164);
                const float lerp = std::clamp(rd_f32(c, grid + 0x28u), 0.f, 1.f);
                const float s = std::sin(lerp * 1.5707963268f);
                cursor_x = s * tile_x + (1.f - s) * prev_x;
                cursor_y = s * tile_y + (1.f - s) * prev_y;
            }
            if (has_cursor)
                enqueue_2d_sprite(c, c.rd32(0x5e1178u), cursor_x, cursor_y, 0.10f,
                                  scale_x, scale_selected, float(pulse_tri) * 0.01f + 0.7f, 0x100au);
        }
        else
        {
            if (has_shadow)
                enqueue_2d_sprite(c, c.rd32(0x5e10c0u), tile_x + 3.f, tile_y + 3.f, 0.12f,
                                  scale_x, scale_unselected, 0.8f, 0x100au);
            if (cloned_sprites[0])
                enqueue_2d_sprite(c, cloned_sprites[0], tile_x, tile_y, 0.11f,
                                  scale_x, scale_unselected, 1.f, 0x100au);
        }
    }

    const int32_t cur_maker = selected < 30 ? (selected == 29 ? 30 : int32_t(c.rd32(grid + 0x44u + uint32_t(selected) * 4u))) : selected;
    const int32_t prev_maker = prev_selected < 30 ? (prev_selected == 29 ? 30 : int32_t(c.rd32(grid + 0x44u + uint32_t(prev_selected) * 4u))) : prev_selected;

    // 2. Top brushed-metal banner title (matches 0x85ef0 case 2 at (320, 114), z = 0.19).
    if (cloned_sprites[1] && (cur_maker == 30 || prev_maker == 30))
    {
        const float cursor_lerp = rd_f32(c, grid + 0x28u);
        if (cursor_lerp == 0.f)
        {
            if (cur_maker == 30)
                enqueue_2d_sprite(c, cloned_sprites[1], 320.f, 114.f, 0.19f, 1.f, 1.f, 1.f, 10u);
        }
        else
        {
            if (cur_maker == 30)
                enqueue_2d_sprite(c, cloned_sprites[1], 320.f + (1.f - cursor_lerp) * 200.f, 114.f,
                                  0.19f, 1.f, 1.f, cursor_lerp, 10u);
            if (prev_maker == 30)
                enqueue_2d_sprite(c, cloned_sprites[1], 320.f - cursor_lerp * 200.f, 114.f,
                                  0.19f, 1.f, 1.f, 1.f - cursor_lerp, 10u);
        }
    }

    // 3. Right-side hero panel (matches 0x85ef0 case 0xfe at (460, 280), z = 0.25).
    if (cloned_sprites[2] && (cur_maker == 30 || prev_maker == 30))
    {
        const float t = rd_f32(c, grid + 0x24u);
        const int32_t dir = int32_t(c.rd32(grid + 0x34u));
        if (cur_maker == 30)
        {
            float hx = 460.f, hy = 280.f;
            bool valid_dir = true;
            if (dir == 0x2000)      hx = (460.f - 488.f) + t * 488.f;
            else if (dir == -1)     {}
            else if (dir == 0x1000) hx = (460.f + 488.f) - t * 488.f;
            else if (dir == 0x4000) hy = (280.f + 528.f) - t * 528.f;
            else if (dir == 0x8000) hy = (280.f - 528.f) + t * 528.f;
            else valid_dir = false;
            if (valid_dir && t > 0.f)
            {
                const float hscale = 5.f - t * 4.f;
                enqueue_2d_sprite(c, cloned_sprites[2], hx, hy, 0.25f, hscale, hscale, t, 10u);
            }
        }
        if (prev_maker == 30)
        {
            float alpha = 0.f;
            float streak_alpha = 0.f;
            float streak_x = 460.f, streak_y = 280.f;
            int streak_id = -1;
            if (dir == -1)
            {
                if (t == 0.f)
                    alpha = 1.f;
                if (selected == 0x62 || selected == 99)
                    alpha = 1.f - t;
            }
            else if (dir == 0x2000 || dir == 0x1000 || dir == 0x4000 || dir == 0x8000)
            {
                alpha = 1.f - t;
                streak_alpha = t > 0.75f ? (1.f - t) * 4.f : 1.f;
                if (dir == 0x2000)
                {
                    streak_x = (460.f - 244.f) + t * (5.f / 6.f) * 488.f;
                    if (t != 0.f) streak_id = 0x3b63;
                }
                else if (dir == 0x1000)
                {
                    streak_x = (460.f + 244.f) - t * (5.f / 6.f) * 488.f;
                    if (t != 0.f) streak_id = 0x3b63;
                }
                else if (dir == 0x4000)
                {
                    streak_y = (280.f + 264.f) - t * (5.f / 6.f) * 528.f;
                    if (t != 0.f) streak_id = 0x3b64;
                }
                else if (dir == 0x8000)
                {
                    streak_y = (280.f - 264.f) + t * (5.f / 6.f) * 528.f;
                    if (t != 0.f) streak_id = 0x3b64;
                }
            }
            if (alpha > 0.f)
                enqueue_2d_sprite(c, cloned_sprites[2], 460.f, 280.f, 0.25f, 1.f, 1.f, alpha, 10u);
            if (streak_id >= 0 && (c.rd32(0x5c351cu + uint32_t(streak_id) * 8u) & 7u) == 2u)
            {
                const float sx = streak_id == 0x3b63 ? 0.5f : 1.25f;
                const float sy = streak_id == 0x3b63 ? 1.875f : 1.f;
                enqueue_2d_sprite(c, c.rd32(0x5c3518u + uint32_t(streak_id) * 8u),
                                  streak_x, streak_y, 0.24f, sx, sy, streak_alpha * 0.5f, 10u);
            }
        }
    }
}

namespace
{
bool readable_guest_span(XboxVirtualMemory& memory, uint32_t addr, uint32_t bytes)
{
    if (addr < 0x10000u || addr >= 0xf0000000u || uint64_t(addr) + bytes > 0xf0000000ull)
        return false;
    if (addr >= 0x80000000u && addr < 0x84000000u)
    {
        uint32_t checked = 0;
        return uint64_t(addr) + bytes <= 0x84000000ull &&
               memory.try_dma_address(addr - 0x80000000u, bytes, checked);
    }
    return true;
}

bool estimate_hood_mount_from_mesh(Cpu& cpu, XboxVirtualMemory& memory, uint32_t model_id,
                                   float ride_height_y, float front_z, float near_z,
                                   float& out_y, float& out_z, float& out_tilt)
{
    if (model_id >= 512u) return false;
    const uint32_t lod_entry = model_id * 0xecu + 0x3e406cu;
    if (!readable_guest_span(memory, lod_entry, 4u)) return false;
    const uint32_t lod0_idx = cpu.rd32(lod_entry);
    if (lod0_idx >= 0x8000u) return false;
    const uint32_t slot_addr = 0x55d8f8u + lod0_idx * 8u;
    if (!readable_guest_span(memory, slot_addr, 8u)) return false;
    if ((cpu.rd8(slot_addr + 4u) & 7u) != 2u) return false;
    const uint32_t model_ptr = cpu.rd32(slot_addr);
    if (!model_ptr || !readable_guest_span(memory, model_ptr, 0x2cu)) return false;
    const int32_t mat_count = static_cast<int32_t>(cpu.rd32(model_ptr + 0x24u));
    const uint32_t mat_array = cpu.rd32(model_ptr + 0x28u);
    if (mat_count <= 0 || mat_count > 512 || !mat_array ||
        !readable_guest_span(memory, mat_array, uint32_t(mat_count) * 0xe8u))
        return false;

    // Sample the continuous upper envelope of opaque body triangles along Z in car chassis meters.
    // FUN_00032910 renders car body models with S(0.1) * T(0, ride_height_y, 0) * (body + 0x100).
    constexpr int k_bins = 64;
    const float z_lo = -0.60f;
    const float z_hi = std::clamp(front_z > 0.8f ? front_z + 0.35f : 2.80f, 1.80f, 3.20f);
    const float inv_dz = float(k_bins) / (z_hi - z_lo);
    std::array<float, k_bins> bin_top{};
    std::array<float, k_bins> bin_roof{}; // excludes narrow |x|<0.05m centerline so roof whip antennas don't skew roof height
    bin_top.fill(-1e9f);
    bin_roof.fill(-1e9f);
    float body_z_max = -1e9f;
    unsigned tri_samples = 0;

    auto record_point = [&](float cx, float cy, float cz)
    {
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cz)) return;
        if (std::abs(cx) > 1.5f || cy < 0.05f || cy > 2.2f || cz < -3.5f || cz > 3.5f) return;
        if (std::abs(cx) <= 0.55f && cz > body_z_max) body_z_max = cz;
        if (std::abs(cx) > 0.44f || cz < z_lo || cz >= z_hi) return;
        const int b = std::clamp(int((cz - z_lo) * inv_dz), 0, k_bins - 1);
        if (cy > bin_top[b]) bin_top[b] = cy;
        if (std::abs(cx) >= 0.06f && cy > bin_roof[b]) bin_roof[b] = cy;
        ++tri_samples;
    };

    auto sample_tri = [&](const std::array<float, 3>& a, const std::array<float, 3>& b, const std::array<float, 3>& c)
    {
        // Quick reject triangles completely outside the hood corridor.
        if ((a[0] < -0.46f && b[0] < -0.46f && c[0] < -0.46f) ||
            (a[0] >  0.46f && b[0] >  0.46f && c[0] >  0.46f))
            return;
        // Sample 4x4 barycentric grid across each triangle so large low-poly hood/roof faces
        // populate every Z slice cleanly without gaps.
        constexpr int k_steps = 4;
        for (int i = 0; i <= k_steps; ++i)
        {
            for (int j = 0; j <= k_steps - i; ++j)
            {
                const float u = float(i) / float(k_steps);
                const float v = float(j) / float(k_steps);
                const float w = 1.f - u - v;
                record_point(u * a[0] + v * b[0] + w * c[0],
                             u * a[1] + v * b[1] + w * c[1],
                             u * a[2] + v * b[2] + w * c[2]);
            }
        }
    };

    for (int32_t mi = 0; mi < mat_count; ++mi)
    {
        const uint32_t mat = mat_array + uint32_t(mi) * 0xe8u;
        const uint32_t mat_flags = cpu.rd32(mat + 4u);
        // Skip additive passes and translucent glass/decals (sorted pass without explicit alpha-test).
        if (mat_flags & 0x400000u) continue;
        if ((mat_flags & 0x7800u) == 0x0800u) continue;
        if ((mat_flags & 0x40u) != 0u && (mat_flags & 0x10000u) == 0u) continue;

        const int32_t mesh_count = static_cast<int32_t>(cpu.rd32(mat + 0x78u));
        const uint32_t mesh_array = cpu.rd32(mat + 0x7cu);
        if (mesh_count <= 0 || mesh_count > 256 || !mesh_array ||
            !readable_guest_span(memory, mesh_array, uint32_t(mesh_count) * 0x48u))
            continue;

        for (int32_t ji = 0; ji < mesh_count; ++ji)
        {
            const uint32_t m = mesh_array + uint32_t(ji) * 0x48u;
            if (cpu.rd32(m + 8u) == 0u) continue;
            const uint32_t mflags = cpu.rd32(m);
            const uint32_t topo_sel = mflags & 3u;
            const uint32_t prim_count = cpu.rd32(m + 0x34u);
            if (prim_count == 0u || prim_count > 65536u) continue;
            const uint32_t index_count = (topo_sel == 2u) ? (prim_count * 3u) : (prim_count + 2u);
            const bool alternate = (cpu.rd32(m + 0x14u) == UINT32_MAX);
            const uint32_t vb_obj = cpu.rd32(m + (alternate ? 0x38u : 0x20u));
            const uint32_t ib_obj = cpu.rd32(m + (alternate ? 0x3cu : 0x24u));
            const uint32_t stride = cpu.rd32(m + 0x2cu);
            if (!vb_obj || !ib_obj || stride < 12u || stride > 256u ||
                !readable_guest_span(memory, vb_obj, 8u) || !readable_guest_span(memory, ib_obj, 8u))
                continue;

            const uint32_t vb_off = cpu.rd32(vb_obj + 4u);
            const uint32_t ib_base = cpu.rd32(ib_obj + 4u);
            const uint32_t idx_start = alternate ? 0u : cpu.rd32(m + 0x18u);
            const uint64_t ib_addr64 = uint64_t(ib_base) + uint64_t(idx_start) * 2u;
            const uint32_t ib_bytes = index_count * 2u;
            if (ib_addr64 < 0x10000ull || ib_addr64 + ib_bytes > 0xf0000000ull) continue;
            const uint32_t ib_guest = uint32_t(ib_addr64);
            if (!readable_guest_span(memory, ib_guest, ib_bytes)) continue;
            const auto* idx_src = reinterpret_cast<const uint16_t*>(cpu.host(ib_guest));

            uint32_t min_v = UINT32_MAX, max_v = 0u;
            for (uint32_t k = 0; k < index_count; ++k)
            {
                if (idx_src[k] < min_v) min_v = idx_src[k];
                if (idx_src[k] > max_v) max_v = idx_src[k];
            }
            if (min_v > max_v) continue;

            const uint8_t* vb_span_src = nullptr;
            const uint64_t span_off = uint64_t(min_v) * stride;
            const uint64_t span_bytes64 = uint64_t(max_v - min_v + 1u) * stride;
            if (span_bytes64 > (64u << 20)) continue;
            const uint32_t span_bytes = uint32_t(span_bytes64);
            const bool vb_is_virtual = vb_off >= 0x80000000u;
            if (vb_is_virtual)
            {
                const uint64_t vb_addr64 = uint64_t(vb_off) + span_off;
                if (vb_addr64 >= 0xf0000000ull || vb_addr64 + span_bytes > 0xf0000000ull) continue;
                const uint32_t vb_guest = uint32_t(vb_addr64);
                if (!readable_guest_span(memory, vb_guest, span_bytes)) continue;
                vb_span_src = cpu.host(vb_guest);
            }
            else if (vb_off >= 0x10000u && vb_off < 0x600000u && span_off + span_bytes <= 0x600000u)
            {
                // Direct flat guest buffer (used by synthetic tests and non-DMA allocations).
                vb_span_src = cpu.host(vb_off + uint32_t(span_off));
            }
            else
            {
                const uint64_t span_phys64 = uint64_t(vb_off) + span_off;
                if (span_phys64 + span_bytes > (64u << 20)) continue;
                uint32_t vb_guest = 0;
                if (memory.try_dma_address(uint32_t(span_phys64), span_bytes, vb_guest) &&
                    readable_guest_span(memory, vb_guest, span_bytes))
                {
                    vb_span_src = cpu.host(vb_guest);
                }
            }

            auto fetch_pos = [&](uint16_t vi, std::array<float, 3>& out_p) -> bool
            {
                const uint8_t* ptr = nullptr;
                if (vb_span_src)
                {
                    ptr = vb_span_src + size_t(vi - min_v) * stride;
                }
                else if (!vb_is_virtual)
                {
                    const uint64_t v_phys64 = uint64_t(vb_off) + uint64_t(vi) * stride;
                    if (v_phys64 + 12u > (64u << 20)) return false;
                    uint32_t vg = 0;
                    if (!memory.try_dma_address(uint32_t(v_phys64), 12u, vg) || !readable_guest_span(memory, vg, 12u))
                        return false;
                    ptr = cpu.host(vg);
                }
                if (!ptr) return false;
                float vx = 0.f, vy = 0.f, vz = 0.f;
                std::memcpy(&vx, ptr, 4);
                std::memcpy(&vy, ptr + 4, 4);
                std::memcpy(&vz, ptr + 8, 4);
                out_p = {vx * 0.1f, vy * 0.1f + ride_height_y, vz * 0.1f};
                return true;
            };

            if (topo_sel == 2u)
            {
                for (uint32_t t = 0; t + 2u < index_count; t += 3u)
                {
                    std::array<float, 3> p0{}, p1{}, p2{};
                    if (fetch_pos(idx_src[t], p0) && fetch_pos(idx_src[t + 1u], p1) && fetch_pos(idx_src[t + 2u], p2))
                        sample_tri(p0, p1, p2);
                }
            }
            else
            {
                for (uint32_t t = 0; t + 2u < index_count; ++t)
                {
                    const uint16_t i0 = idx_src[t], i1 = idx_src[t + 1u], i2 = idx_src[t + 2u];
                    if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                    std::array<float, 3> p0{}, p1{}, p2{};
                    if (fetch_pos(i0, p0) && fetch_pos(i1, p1) && fetch_pos(i2, p2))
                        sample_tri(p0, p1, p2);
                }
            }
        }
    }

    if (tri_samples < 16u || body_z_max < 1.0f) return false;
    const float z_front = body_z_max;
    const float bin_w = (z_hi - z_lo) / float(k_bins);
    const auto bin_z = [&](int b) { return z_lo + (float(b) + 0.5f) * bin_w; };
    const auto z_to_bin = [&](float z) { return std::clamp(int((z - z_lo) * inv_dz), 0, k_bins - 1); };

    // Fill any isolated empty interior bin by linear interpolation between populated neighbors.
    for (int b = 1; b < k_bins - 1; ++b)
    {
        if (bin_top[b] < -1e8f)
        {
            int l = b - 1, r = b + 1;
            while (l >= 0 && bin_top[l] < -1e8f) --l;
            while (r < k_bins && bin_top[r] < -1e8f) ++r;
            if (l >= 0 && r < k_bins && (r - l) <= 4)
            {
                const float t = float(b - l) / float(r - l);
                bin_top[b] = bin_top[l] * (1.f - t) + bin_top[r] * t;
            }
        }
    }

    // Measure cabin roof height (ignoring narrow centerline antennas) and nose height.
    float y_roof = -1e9f;
    int roof_front_bin = z_to_bin(0.0f);
    const int b_cabin_end = z_to_bin(z_front * 0.40f);
    for (int b = 0; b <= b_cabin_end; ++b)
    {
        const float y = bin_roof[b] > -1e8f ? bin_roof[b] : bin_top[b];
        if (y > y_roof) y_roof = y;
    }
    if (y_roof < 0.4f) return false;

    const int b_nose = z_to_bin(z_front * 0.90f);
    float y_nose = -1e9f;
    for (int b = (std::max)(0, b_nose - 2); b <= (std::min)(k_bins - 1, b_nose + 1); ++b)
    {
        if (bin_top[b] > y_nose) y_nose = bin_top[b];
    }
    if (y_nose < 0.15f) y_nose = y_roof - 0.45f;

    const float drop = (std::max)(0.20f, y_roof - y_nose);
    for (int b = 0; b <= b_cabin_end; ++b)
    {
        const float y = bin_roof[b] > -1e8f ? bin_roof[b] : bin_top[b];
        if (y >= y_roof - 0.08f * drop) roof_front_bin = b;
    }

    // Walk forward from the front edge of the roof down the windshield to find the cowl inflection
    // where the silhouette drops below the windshield midline and flattens onto the hood deck.
    float z_cowl = z_front * 0.28f;
    const int b_search_end = z_to_bin(z_front * 0.58f);
    for (int b = roof_front_bin + 1; b <= b_search_end; ++b)
    {
        if (bin_top[b] < -1e8f) continue;
        const bool below_windshield = bin_top[b] <= y_roof - 0.42f * drop;
        const int bn = (std::min)(k_bins - 1, b + 2);
        const float slope = (bin_top[bn] > -1e8f)
            ? ((bin_top[bn] - bin_top[b]) / (std::max)(0.04f, float(bn - b) * bin_w))
            : 0.f;
        if (below_windshield && slope > -0.42f)
        {
            z_cowl = bin_z(b);
            break;
        }
    }

    // Place the camera cleanly just ahead of the cowl / base of windshield so A-pillars and glass
    // sit behind the eye while most of the hood stretches ahead across the lower viewport.
    const float hood_z = std::clamp(z_cowl + 0.12f, z_front * 0.22f, z_front * 0.50f);
    const int b_hood_start = z_to_bin(hood_z - 0.05f);
    const int b_hood_end = z_to_bin(z_front);
    float y_hood_near = -1e9f;
    for (int b = (std::max)(0, b_hood_start); b <= (std::min)(k_bins - 1, b_hood_start + 3); ++b)
    {
        if (bin_top[b] > y_hood_near) y_hood_near = bin_top[b];
    }
    float y_hood_max = y_hood_near;
    for (int b = (std::max)(0, b_hood_start); b <= b_hood_end; ++b)
    {
        if (bin_top[b] > y_hood_max) y_hood_max = bin_top[b];
    }
    if (y_hood_near < 0.15f) y_hood_near = y_nose + 0.15f;
    if (y_hood_max < y_hood_near) y_hood_max = y_hood_near;

    // Keep the eye low above the hood deck while clearing hood scoops and the near clip plane.
    const float min_clear = (std::max)(0.15f, std::clamp(near_z, 0.05f, 0.45f) * 0.62f);
    float hood_y = (std::max)(y_hood_near + min_clear, y_hood_max + 0.12f);
    if (y_hood_max <= y_roof)
        hood_y = (std::min)(hood_y, y_roof + 0.02f);

    // Adapt downward pitch to the car's actual hood slope so the front nose frames cleanly
    // in the lower ~20% of the viewport on both steep mid-engine bonnets and long flat hoods.
    const float z_nose = z_front * 0.92f;
    const float nose_angle = std::atan2((std::max)(0.05f, hood_y - y_nose), (std::max)(0.35f, z_nose - hood_z));
    constexpr float k_deg = 3.14159265358979323846f / 180.f;
    const float tilt = std::clamp(nose_angle - 13.5f * k_deg, 1.5f * k_deg, 6.5f * k_deg);

    out_y = hood_y;
    out_z = hood_z;
    out_tilt = tilt;
    return true;
}
} // namespace

// The retail camera controller selects the normal three-view list at 0x15650.
void XboxInput::camera(Cpu& cpu, XboxVirtualMemory& memory, std::ostream& log)
{
    const auto actor = cpu.eip == 0x2fe10u ? cpu.r[1] : cpu.r[6];
    if (!actor || cpu.rd32(0x52326cu) == 5u) return;
    const uint32_t split = cpu.rd32(0x4e42e8u);
    const uint32_t players = cpu.rd32(0x523270u);
    const uint32_t max_slots = split == 0u ? 1u : (std::min)(players, 4u);
    uint32_t slot = 4u;
    for (uint32_t i = 0; i < max_slots; ++i)
    {
        if (actor == cpu.rd32(0x4aad78u + i * 4u))
        {
            slot = i;
            break;
        }
    }
    if (slot >= 4u) return;
    const uint32_t body = cpu.rd32(actor + 0x1e8u);
    uint32_t expected_slot = slot;
    if (split == 0u && (cpu.rd32(0x4e4300u) & 0x200u) != 0u)
    {
        const int8_t local_slot = static_cast<int8_t>(cpu.rd8(0x59af3cu));
        if (local_slot >= 0 && local_slot < 16)
        {
            expected_slot = static_cast<uint32_t>(local_slot);
        }
    }
    if (!body || body != cpu.rd32(0x4e3f38u + expected_slot * 4u)) return;
    bool hood = false, orbit = false;
    int fov = 56, speed_fov = 0, chase_stiffness = 0, look_to_apex = 0;
    float chase_distance = 0.0f, chase_height = 0.0f;
    int16_t axes[2]{};
    {
        std::lock_guard guard(lock);
        hood = hood_enabled;
        orbit = orbit_enabled;
        fov = camera_fov;
        speed_fov = camera_speed_fov;
        chase_distance = camera_chase_distance;
        chase_height = camera_chase_height;
        chase_stiffness = camera_chase_stiffness;
        look_to_apex = camera_look_to_apex;
        std::memcpy(axes, ports[slot].report.data() + 14, sizeof(axes));
    }
    if (cpu.eip == 0x2260bu)
    {
        const auto mode = cpu.rd32(actor + 0x770u);
        if (mode == 2u || mode == 3u)
        {
            const float orig_h = cpu.rdf32(0x2e33f8u + mode * 0x20u + 4u);
            const float orig_d = cpu.rdf32(0x2e33f8u + mode * 0x20u + 8u);
            if (std::isfinite(orig_h) && std::isfinite(orig_d))
            {
                const float tuned_h = std::abs(chase_height) > 0.0005f
                    ? std::clamp(orig_h + chase_height, 0.1f, 3.0f)
                    : orig_h;
                const float tuned_d = std::abs(chase_distance) > 0.0005f
                    ? std::clamp(orig_d + chase_distance, 2.5f, 12.0f)
                    : orig_d;
                cpu.wrf32(actor + 0x738u, tuned_h);
                cpu.wrf32(actor + 0x73cu, tuned_d);
            }
        }
        return;
    }
    if (cpu.eip == 0x22658u)
    {
        if (chase_stiffness > 0)
        {
            const auto mode = cpu.rd32(actor + 0x770u);
            if (mode == 2u || mode == 3u)
            {
                // Original chase camera at 0x22666 advances yaw by delta * 0.04f.
                // Pre-stepping current yaw by (alpha - 0.04) / 0.96 yields exact total step alpha.
                const float alpha = std::clamp(0.04f * std::pow(25.0f, float(chase_stiffness) * 0.1f), 0.04f, 1.0f);
                const float pre_step = (alpha - 0.04f) / 0.96f;
                const int16_t target_yaw = int16_t(cpu.rd16(cpu.r[4] + 0x34u));
                const int16_t curr_yaw = int16_t(cpu.rd16(actor + 0x120u));
                const int16_t delta = int16_t(target_yaw - curr_yaw);
                const int32_t next_curr = int32_t(cpu.rd32(actor + 0x120u)) +
                                          int32_t(std::lround(float(delta) * pre_step));
                cpu.wr32(actor + 0x120u, uint32_t(next_curr));
            }
        }
        return;
    }
    if (cpu.eip == 0x15655)
    {
        if (split != 0u || slot != 0u) return;
        if (hood)
        {
            if (!hood_list)
            {
                hood_list = memory.allocate_pool(cpu, 16);
                if (!hood_list) throw std::runtime_error("Cannot allocate the extended race camera list");
                std::memcpy(cpu.host(hood_list), cpu.host(0x2e3c68), 12);
                cpu.wr32(hood_list + 12, 1); // Use the driver-view renderer for the bonnet.
            }
            cpu.wr32(actor + 0x988, hood_list);
            cpu.wr32(actor + 0x98c, 4);
        }
        else
        {
            if (hood_list && cpu.rd32(actor + 0x988) == hood_list)
            {
                cpu.wr32(actor + 0x988, 0x2e3c68);
                cpu.wr32(actor + 0x98c, 3);
            }
            if (cpu.rd32(actor + 0x774) >= 3)
            {
                cpu.wr32(actor + 0x774, 0);
                cpu.wr32(actor + 0x778, cpu.rd32(0x2e3c68));
            }
        }
        return;
    }
    const auto mode = cpu.rd32(actor + 0x770);
    const bool hood_active = (mode == 1u || (hood_visibility_actor == actor && mode == 2u)) &&
                             cpu.rd32(actor + 0x774u) == 3u;
    // Lock the hood camera rigidly to body + 0x100 (exact same-frame car-to-world matrix used by
    // FUN_00032910) at both 0x17657 (update) and 0x2fe10 (render view build), skipping mirror (8)
    // and split-screen passes. Zeroes bumper suspension bob, ground clamp, and random camera shake.
    if (split == 0u && slot == 0u && hood && hood_active &&
        cpu.rd32(0x5230d0u) != 8u && cpu.rd32(0x4e42f4u) == 0u)
    {
        const float front_z = cpu.rdf32(body + 0x44cu);
        const uint32_t model_id = cpu.rd32(body + 0x60u);
        const uint32_t profile = cpu.rd32(body + 0x6cu);
        float ride_height_y = 0.f;
        if (profile && readable_guest_span(memory, profile, 0x38u))
        {
            const float rh = cpu.rdf32(profile + 0x34u);
            if (std::isfinite(rh) && rh > -1.0f && rh < 2.0f) ride_height_y = rh;
        }
        float near_z = cpu.rdf32(actor + 0x5cu);
        if (!std::isfinite(near_z) || near_z <= 0.01f || near_z > 1.5f) near_z = 0.2f;

        const uint64_t cache_key = (uint64_t(model_id) << 32) |
            uint32_t(std::clamp(int(std::lround(ride_height_y * 1000.f)) + 10000, 0, 30000));
        HoodMount mount{};
        const auto cached = hood_mount_cache.find(cache_key);
        if (cached != hood_mount_cache.end())
        {
            mount = cached->second;
        }
        else if (estimate_hood_mount_from_mesh(cpu, memory, model_id, ride_height_y, front_z, near_z,
                                               mount.y, mount.z, mount.tilt))
        {
            mount.from_mesh = true;
            hood_mount_cache.emplace(cache_key, mount);
        }
        else
        {
            const uint32_t car_slot = cpu.rd32(actor + 0x1e0u);
            const uint32_t car_id = car_slot < 16u ? cpu.rd32(0x523338u + car_slot * 4u) : 0u;
            const auto read_driver_offset = [&](uint32_t id) -> std::array<float, 3>
            {
                const uint32_t meta = cpu.rd32(0x2adc50u + id * 4u);
                const uint32_t flag = (meta && (cpu.rd8(meta + 8u) & 8u)) ? 1u : 0u;
                const uint32_t base = 0x2a3bc0u + id * 12u;
                const uint32_t add = 0x4062f8u + flag * 0x48u;
                return {cpu.rdf32(base) + cpu.rdf32(add),
                        cpu.rdf32(base + 4u) + cpu.rdf32(add + 4u),
                        cpu.rdf32(base + 8u) + cpu.rdf32(add + 8u)};
            };
            const auto driver = read_driver_offset(car_id);
            mount.y = driver[1] + 0.14f;
            mount.z = std::clamp(front_z * 0.28f, 0.35f, (std::max)(0.45f, front_z * 0.42f));
            mount.tilt = 4.0f * (3.14159265358979323846f / 180.f);
        }

        // Verify body + 0x100 holds a valid orthonormal car-to-world matrix.
        std::array<float, 16> car_m{};
        bool valid_car_m = true;
        for (unsigned i = 0; i < 16u; ++i)
        {
            car_m[i] = cpu.rdf32(body + 0x100u + i * 4u);
            if (!std::isfinite(car_m[i])) { valid_car_m = false; break; }
        }
        if (valid_car_m)
        {
            for (unsigned r = 0; r < 3u; ++r)
            {
                const float len = std::sqrt(car_m[r * 4] * car_m[r * 4] +
                                            car_m[r * 4 + 1] * car_m[r * 4 + 1] +
                                            car_m[r * 4 + 2] * car_m[r * 4 + 2]);
                if (len < 0.9f || len > 1.1f) { valid_car_m = false; break; }
            }
        }
        if (valid_car_m)
        {
            const auto pose = sgt::rigid_hood_camera_pose(car_m, mount.y, mount.z, mount.tilt);
            for (unsigned i = 0; i < 3u; ++i)
            {
                cpu.wrf32(actor + 0x10u + 4u * i, pose.position[i]);
                cpu.wr32(actor + 0x1cu + 4u * i, uint32_t(pose.angles[i]));
                // Zero independent speed/acceleration camera shake (pos + angles) so the hood never jitters.
                cpu.wrf32(actor + 0x2cu + 4u * i, 0.f);
                cpu.wr32(actor + 0x38u + 4u * i, 0u);
            }
            if (cpu.eip == 0x2fe10u && std::abs(apex_angle[slot]) > 0.00001f)
            {
                constexpr float tau = 6.28318530718f;
                cpu.wr32(actor + 0x20u,
                         cpu.rd32(actor + 0x20u) + int(std::lround(apex_angle[slot] * 65536.f / tau)));
            }
            if (verify_camera && !hood_reported)
            {
                log << "Fourth camera locked rigidly to car chassis at y=" << mount.y
                    << " z=" << mount.z << " (" << (mount.from_mesh ? "mesh" : "fallback") << ").\n" << std::flush;
                hood_reported = true;
            }
        }
    }
    if (cpu.eip == 0x2fe10u) return;

    constexpr float tau = 6.28318530718f;
    const float hz = float((std::max)(1u, cpu.rd32(0x4e4320u)));
    const float dt = 1.f / hz;
    const bool forward_driving_mode = mode == 1u || mode == 2u || mode == 3u;
    const bool driving_mode = forward_driving_mode || mode == 0x21u || mode == 0x22u;
    if (tuning_actor[slot] != actor)
    {
        tuning_actor[slot] = actor;
        speed_fov_smooth[slot] = 0.f;
        apex_angle[slot] = 0.f;
        has_prev_car_yaw[slot] = false;
    }

    const float forward_mps = (std::max)(0.f, cpu.rdf32(body + 0x424u)) * hz;
    if (driving_mode)
    {
        float target_boost = 0.f;
        if (speed_fov > 0 && forward_driving_mode)
        {
            const float t = std::clamp((forward_mps - 15.f) / 60.f, 0.f, 1.f);
            const float smooth_t = t * t * (3.f - 2.f * t);
            target_boost = float(speed_fov) * smooth_t;
        }
        speed_fov_smooth[slot] += (target_boost - speed_fov_smooth[slot]) * (1.f - std::exp(-6.f * dt));
        if (speed_fov_smooth[slot] < 0.001f)
            speed_fov_smooth[slot] = 0.f;

        if (fov != 56 || speed_fov_smooth[slot] > 0.f)
        {
            const float base_fov = cpu.rdf32(actor + 0x28u);
            if (std::isfinite(base_fov) && base_fov > 5.f && base_fov < 140.f)
            {
                const float fov_scale = float(std::clamp(fov, 40, 85)) / 56.f;
                const float split_scale = split == 1u ? 0.5f : 1.f;
                const float min_fov = split == 1u ? 18.f : 35.f;
                const float max_fov = split == 1u ? 52.f : 95.f;
                const float tuned_fov = std::clamp(
                    base_fov * fov_scale + speed_fov_smooth[slot] * split_scale, min_fov, max_fov);
                cpu.wrf32(actor + 0x28u, tuned_fov);
            }
        }
    }
    else
    {
        speed_fov_smooth[slot] = 0.f;
    }

    if (!orbit || orbit_actor[slot] != actor || (mode != 2 && mode != 3)) orbit_angle[slot] = 0;
    orbit_actor[slot] = actor;
    if (orbit && (mode == 2 || mode == 3))
    {
        const float x = axes[0] / 32767.f, y = axes[1] / 32767.f;
        const float weight = std::clamp((std::hypot(x, y) - .15f) / .85f, 0.f, 1.f);
        const float target = weight ? -std::atan2(x, y) * weight : 0;
        orbit_angle[slot] = std::remainder(orbit_angle[slot] + std::remainder(target - orbit_angle[slot], tau) *
                                           (1.f - std::exp(-18.f * dt)), tau);
        if (std::abs(orbit_angle[slot]) < .00001f)
        {
            orbit_angle[slot] = 0;
        }
        else
        {
            if (verify_camera && !orbit_reported && std::abs(orbit_angle[slot]) > .1f)
            {
                log << "Right stick rotated the exterior camera by " << orbit_angle[slot] << " radians.\n" << std::flush;
                orbit_reported = true;
            }
            const float cx = cpu.rdf32(body + 0x2c0), cz = cpu.rdf32(body + 0x2c8);
            const float dx = cpu.rdf32(actor + 0x10) - cx, dz = cpu.rdf32(actor + 0x18) - cz;
            const float sine = std::sin(orbit_angle[slot]), cosine = std::cos(orbit_angle[slot]);
            cpu.wrf32(actor + 0x10, cx + cosine * dx + sine * dz);
            cpu.wrf32(actor + 0x18, cz - sine * dx + cosine * dz);
            cpu.wr32(actor + 0x20, cpu.rd32(actor + 0x20) + int(std::lround(orbit_angle[slot] * 65536.f / tau)));
        }
    }

    const float car_yaw = cpu.rdf32(body + 0x2d0u);
    float dyaw = 0.f;
    if (std::isfinite(car_yaw))
    {
        if (has_prev_car_yaw[slot])
        {
            dyaw = std::remainder(car_yaw - prev_car_yaw[slot], tau);
            if (std::abs(dyaw) > 0.35f)
                dyaw = 0.f;
        }
        prev_car_yaw[slot] = car_yaw;
        has_prev_car_yaw[slot] = true;
    }
    float target_apex = 0.f;
    if (look_to_apex > 0 && forward_driving_mode && std::abs(orbit_angle[slot]) <= 0.02f)
    {
        const float speed_gate = std::clamp((forward_mps - 4.f) / 14.f, 0.f, 1.f);
        const float turn_norm = std::clamp((dyaw * hz) / 0.9f, -1.f, 1.f);
        const float max_rad = float(std::clamp(look_to_apex, 0, 15)) * (3.14159265358979323846f / 180.f);
        target_apex = turn_norm * speed_gate * max_rad;
    }
    apex_angle[slot] += (target_apex - apex_angle[slot]) * (1.f - std::exp(-7.f * dt));
    if (std::abs(apex_angle[slot]) < 0.00001f)
        apex_angle[slot] = 0.f;
    if (apex_angle[slot] != 0.f && forward_driving_mode)
    {
        cpu.wr32(actor + 0x20u,
                 cpu.rd32(actor + 0x20u) + int(std::lround(apex_angle[slot] * 65536.f / tau)));
    }
}

void XboxInput::car_visibility(Cpu& cpu, std::ostream&)
{
    if (cpu.eip == 0x6a3edu)
    {
        if (hood_visibility_actor)
        {
            if (cpu.rd32(hood_visibility_actor + 0x770u) == 2u)
            {
                cpu.wr32(hood_visibility_actor + 0x770u, 1u);
            }
            hood_visibility_actor = 0;
        }
        return;
    }
    if (cpu.eip != 0x411f0u || cpu.rd32(0x5230d0u) != 5u || cpu.rd32(0x4e42e8u) != 0u || cpu.rd32(0x52326cu) == 5u)
    {
        return;
    }
    const auto actor = cpu.rd32(0x4aad78u);
    if (!actor || cpu.rd32(actor + 0x1e8u) != cpu.rd32(0x4e3f38u) ||
        cpu.rd32(actor + 0x770u) != 1u || cpu.rd32(actor + 0x774u) != 3u)
    {
        return;
    }
    bool hood = false;
    {
        std::lock_guard guard(lock);
        hood = hood_enabled;
    }
    if (!hood)
    {
        return;
    }
    // FUN_000411f0 culls the player's own car when camera mode == 1; temporarily unmask it for the
    // main 3D pass (0x5230d0 == 5) while keeping the rear-view mirror (8) and look-back (0x21) hidden.
    cpu.wr32(actor + 0x770u, 2u);
    hood_visibility_actor = actor;
}

void verify_xbox_input(std::ostream& log)
{
    SDL_VirtualJoystickDesc desc{};
    SDL_INIT_INTERFACE(&desc);
    desc.name = "Sega GT wheel input verification";
    desc.type = SDL_JOYSTICK_TYPE_WHEEL;
    desc.naxes = 5;
    desc.nbuttons = 10;
    std::array<Uint16, 2> motors{};
    desc.userdata = &motors;
    desc.Rumble = [](void* data, Uint16 low, Uint16 high) {
        *static_cast<std::array<Uint16, 2>*>(data) = {low, high};
        return true;
    };
    const auto wheel = SDL_AttachVirtualJoystick(&desc);
    if (!wheel) throw std::runtime_error(SDL_GetError());
    struct Restore
    {
        SDL_JoystickID wheel;
        sgt::host::WheelSettings settings;
        ~Restore()
        {
            sgt::host::apply_wheel_settings(settings);
            SDL_DetachVirtualJoystick(wheel);
        }
    } restore{wheel, sgt::host::wheel_settings()};
    sgt::host::GameInput host(wheel);
    XboxInput input(host);
    input.sample();
    std::array<uint8_t, 512> memory{};
    Cpu cpu;
    cpu.mem = memory.data();
    auto call = [&](uint32_t address, std::initializer_list<uint32_t> args) {
        cpu.eip = address;
        cpu.r[4] = 256;
        for (auto it = args.end(); it != args.begin();) cpu.push32(*--it);
        cpu.push32(0xf00d);
        if (input.dispatch(cpu, log) != 0xf00d || cpu.r[4] != 256)
            throw std::runtime_error("Xbox controller calling convention mismatch");
        return cpu.r[0];
    };
    const auto port = call(0x2927d2, {0x2915dc, 0, 0, 0});
    if (!port || call(0x292743, {0x2915dc}) != 1)
        throw std::runtime_error("Xbox keyboard controller not discovered");
    auto key = [&](SDL_EventType type) {
        std::array<uint32_t, 4> edges{};
        SDL_Event event{};
        event.type = type;
        event.key.key = SDLK_J;
        host.event(event, edges);
        input.sample();
    };
    key(SDL_EVENT_KEY_DOWN);
    if (call(0x292a0c, {port, 32}) || cpu.rd8(38) != 255 || !cpu.rd32(32))
        throw std::runtime_error("Xbox A press missing from guest packet");
    const auto packet = cpu.rd32(32);
    if (call(0x292a0c, {port, 32}) || cpu.rd32(32) != packet)
        throw std::runtime_error("Xbox packet changed without new input");
    key(SDL_EVENT_KEY_UP);
    if (call(0x292a0c, {port, 32}) || cpu.rd8(38) || cpu.rd32(32) != packet + 1)
        throw std::runtime_error("Xbox A release missing from guest packet");
    sgt::host::WheelSettings settings;
    settings.enabled = true;
    settings.deadzone = .125f;
    settings.linearity = 2;
    const auto id = host.wheel().device_key(wheel);
    settings.axes[0] = {id, 0, -32768, 32767};
    settings.axes[1] = {id, 1, 32767, -32768};
    settings.axes[2] = {id, 2, -32768, 32767};
    settings.axes[4] = {id, 3, -32768, 32767};
    sgt::host::apply_wheel_settings(settings);
    auto* joystick = SDL_GetJoystickFromID(wheel);
    if (!joystick || !SDL_SetJoystickVirtualAxis(joystick, 0, 18432) ||
        !SDL_SetJoystickVirtualAxis(joystick, 1, -32768) ||
        !SDL_SetJoystickVirtualAxis(joystick, 2, -32768) ||
        !SDL_SetJoystickVirtualAxis(joystick, 3, 0))
        throw std::runtime_error(SDL_GetError());
    SDL_UpdateJoysticks();
    input.sample();
    if (call(0x292a0c, {port, 32}) || cpu.rd8(44) != 0 || cpu.rd8(45) != 255 ||
        cpu.rd8(40) != 127 || std::abs(int(cpu.rd16(46)) - 8192) > 2)
        throw std::runtime_error("Calibrated wheel, pedals or handbrake missing from Xbox input");
    settings.feedback_gain = .5f;
    sgt::host::apply_wheel_settings(settings);
    cpu.wr32(104, 0);
    cpu.wr16(166, 40000);
    cpu.wr16(168, 12000);
    if (call(0x292834, {port, 32}) || cpu.rd32(53) != UINT32_MAX ||
        call(0x292a7f, {port, 100}) || motors != std::array<Uint16, 2>{20000, 6000})
        throw std::runtime_error("Xbox wheel feedback capability or gain mismatch");
    settings.feedback_gain = .25f;
    sgt::host::apply_wheel_settings(settings);
    input.sample();
    if (motors != std::array<Uint16, 2>{10000, 3000})
        throw std::runtime_error("Active Xbox wheel feedback ignored a gain change");
    settings.force_feedback = false;
    sgt::host::apply_wheel_settings(settings);
    input.sample();
    if (call(0x292834, {port, 32}) || cpu.rd32(53) || motors != std::array<Uint16, 2>{})
        throw std::runtime_error("Disabling wheel feedback left Xbox motors active");
    log << "Xbox wheel vibration capability, motor amplitudes, live gain and disable verified.\n";
    settings.enabled = false;
    sgt::host::apply_wheel_settings(settings);
    input.sample();
    if (call(0x292a0c, {port, 32}) || cpu.rd8(40) || cpu.rd8(45) || cpu.rd16(46))
        throw std::runtime_error("Disabled wheel still contributes to Xbox input");
    log << "Wheel enable, deadzone, linearity, inverted throttle, brake and analog handbrake verified in Xbox packets.\n";

    // Verify translated driving controls (0x34140/0x343ea), sequential paddles, H-pattern shifter,
    // physical clutch pedal (0x35f00/0x39f8f), and wheel FFB telemetry (0x3be60).
    {
        std::vector<uint8_t> guest_mem(0x540000, 0);
        Cpu dcpu;
        dcpu.mem = guest_mem.data();
        const uint32_t body = 0x100000, profile = 0x102000;
        dcpu.wr32(0x4e3f38, body);
        dcpu.wr32(0x523270, 1);
        dcpu.wr32(0x52326c, 1);
        dcpu.wr32(0x4e4320, 60);
        dcpu.wr32(body + 0x6c, profile);
        dcpu.wr16(profile + 0xf0, 6);
        dcpu.wrf32(profile + 0x100, 7500.f);
        dcpu.wr32(body + 0xf0, 4u);

        auto pump_wheel = [&]() {
            SDL_UpdateJoysticks();
            std::array<uint32_t, 4> edges{};
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) host.event(ev, edges);
            host.refresh_wheel(edges);
            input.sample();
        };

        settings.enabled = true;
        settings.force_feedback = true;
        settings.feedback_gain = 0.5f;
        settings.deadzone = 0.f;
        settings.linearity = 1.f;
        settings.axes[3] = {id, 4, -32768, 32767}; // clutch
        settings.buttons[2] = {id, 0};            // shift_up
        settings.buttons[3] = {id, 1};            // shift_down
        settings.buttons[18] = {id, 2};           // handbrake_button
        sgt::host::apply_wheel_settings(settings);

        // Light throttle (~8%) and light brake (~6%): below Xbox 30/255 deadzone, must pass through cleanly.
        SDL_SetJoystickVirtualAxis(joystick, 0, 8192);   // ~+25% steer
        SDL_SetJoystickVirtualAxis(joystick, 1, 27500);  // inverted throttle ~8%
        SDL_SetJoystickVirtualAxis(joystick, 2, -28800); // brake ~6%
        SDL_SetJoystickVirtualAxis(joystick, 3, -32768); // analog handbrake 0
        SDL_SetJoystickVirtualAxis(joystick, 4, -32768); // clutch released (0)
        SDL_SetJoystickVirtualButton(joystick, 0, true); // shift_up pressed
        pump_wheel();

        dcpu.r[4] = 0x104000;
        dcpu.wr32(dcpu.r[4] + 4, 0);
        dcpu.eip = 0x34140;
        input.driving_controls(dcpu);
        if (dcpu.rd8(0x524110) != 7 || dcpu.rd8(0x524112) != 6 || dcpu.rd8(0x524113) != 2)
            throw std::runtime_error("Wheel driving binding table mismatch at 0x34140");

        dcpu.r[6] = body;
        dcpu.r[7] = 0;
        dcpu.eip = 0x343ea;
        input.driving_controls(dcpu);
        const int16_t steer_out = static_cast<int16_t>(dcpu.rd16(body + 0x844));
        if (std::abs(steer_out - 8192) > 4 || !(dcpu.rd8(body + 0x84b) & 0x40u) ||
            dcpu.rd8(body + 0x846) == 0 || dcpu.rd8(body + 0x846) >= 30 ||
            dcpu.rd8(body + 0x848) == 0 || dcpu.rd8(body + 0x848) >= 30 ||
            dcpu.rd8(body + 0x84a) != 1 || dcpu.rd8(body + 0x847) != 0)
            throw std::runtime_error("Wheel full-precision steering/pedals/paddle rising-edge failed at 0x343ea");

        // Holding shift_up on next tick must not re-trigger shift edge.
        input.driving_controls(dcpu);
        if (dcpu.rd8(body + 0x84a) != 0)
            throw std::runtime_error("Held shift paddle re-triggered shift edge");
        SDL_SetJoystickVirtualButton(joystick, 0, false);

        // Bind H-pattern gear 3 (button 5) and Reverse (button 6).
        settings.buttons[13] = {id, 5}; // gear_3
        settings.buttons[17] = {id, 6}; // reverse
        sgt::host::apply_wheel_settings(settings);
        SDL_SetJoystickVirtualButton(joystick, 5, true);
        pump_wheel();
        dcpu.r[1] = body;
        dcpu.eip = 0x35f00;
        input.drivetrain(dcpu);
        if (dcpu.rd32(body + 0x68) != 1 || dcpu.rd32(body + 0x9c) != 2 || dcpu.rd32(body + 0xa0) != 0)
            throw std::runtime_error("H-pattern 3rd gear selection failed at 0x35f00");

        // Half clutch (50% pressed): engagement = (0.85 - 0.5) / 0.7 = 0.5
        SDL_SetJoystickVirtualAxis(joystick, 4, 0);
        pump_wheel();
        dcpu.wrf32(body + 0x5e0, 10.f);
        dcpu.r[6] = body;
        dcpu.eip = 0x39f8f;
        input.drivetrain(dcpu);
        if (std::abs(dcpu.rdf32(body + 0x5e0) - 5.f) > 0.25f)
            throw std::runtime_error("Physical clutch partial slip scaling failed at 0x39f8f");

        // Neutral (no gear switch pressed): must uncouple clutch and zero drive acceleration.
        SDL_SetJoystickVirtualAxis(joystick, 4, -32768);
        SDL_SetJoystickVirtualButton(joystick, 5, false);
        pump_wheel();
        dcpu.wr8(body + 0xa4, 1);
        dcpu.r[1] = body;
        dcpu.eip = 0x35f00;
        input.drivetrain(dcpu);
        dcpu.wrf32(body + 0x5e0, 10.f);
        dcpu.r[6] = body;
        dcpu.eip = 0x39f8f;
        input.drivetrain(dcpu);
        if (dcpu.rd8(body + 0xa4) != 0 || dcpu.rdf32(body + 0x5e0) != 0.f)
            throw std::runtime_error("H-pattern neutral failed to disengage drivetrain");

        // Reverse gear routes throttle pedal to reverse channel (+0x847).
        SDL_SetJoystickVirtualButton(joystick, 6, true);
        SDL_SetJoystickVirtualAxis(joystick, 1, -32768); // full throttle
        pump_wheel();
        dcpu.r[1] = body;
        dcpu.eip = 0x35f00;
        input.drivetrain(dcpu);
        dcpu.r[6] = body;
        dcpu.r[7] = 0;
        dcpu.eip = 0x343ea;
        input.driving_controls(dcpu);
        if (dcpu.rd32(body + 0xa0) != 1 || dcpu.rd32(body + 0x9c) != 7 ||
            dcpu.rd8(body + 0x847) != 255 || dcpu.rd8(body + 0x846) != 0)
            throw std::runtime_error("H-pattern reverse routing failed");

        // Telemetry for wheel constant-force FFB works without a DualSense connected.
        dcpu.wrf32(body + 0x7c, 4500.f);
        dcpu.wrf32(body + 0x424, 0.5f);
        dcpu.r[1] = body;
        dcpu.eip = 0x3be60;
        input.player_feedback(dcpu);
        input.sample();

        settings.enabled = false;
        sgt::host::apply_wheel_settings(settings);
        pump_wheel();
        log << "Wheel driving table, precision pedals, paddles, H-pattern shifter, physical clutch and wheel FFB verified.\n";
    }
    call(0x292828, {port});
    if (call(0x292a0c, {port, 32}) != 1167)
        throw std::runtime_error("Closed Xbox input handle still active");
    log << "SDL press, hold, release and closed handle verified through Xbox input packets.\n";

    // Verify DualSense haptics, adaptive triggers (0x21 resistance, 0x26 vibration) and clean release (0x05).
    struct DualSenseProbe
    {
        Uint16 low = 0, high = 0;
        unsigned rumble_calls = 0;
        std::array<Uint8, 47> effect{};
        unsigned effect_calls = 0;
    } ds5_probe;
    SDL_VirtualJoystickDesc ds5_desc{};
    SDL_INIT_INTERFACE(&ds5_desc);
    ds5_desc.name = "Sega GT DualSense verification";
    ds5_desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    ds5_desc.vendor_id = 0x054c;
    ds5_desc.product_id = 0x0ce6;
    ds5_desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    ds5_desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    ds5_desc.userdata = &ds5_probe;
    ds5_desc.Rumble = [](void* data, Uint16 low, Uint16 high) {
        auto& p = *static_cast<DualSenseProbe*>(data);
        p.low = low;
        p.high = high;
        ++p.rumble_calls;
        return true;
    };
    ds5_desc.SendEffect = [](void* data, const void* buf, int size) {
        auto& p = *static_cast<DualSenseProbe*>(data);
        if (size == int(p.effect.size())) std::memcpy(p.effect.data(), buf, p.effect.size());
        ++p.effect_calls;
        return true;
    };
    const auto ds5_id = SDL_AttachVirtualJoystick(&ds5_desc);
    if (!ds5_id) throw std::runtime_error(SDL_GetError());
    struct DetachDs5
    {
        SDL_JoystickID id;
        ~DetachDs5() { SDL_DetachVirtualJoystick(id); }
    } detach_ds5{ds5_id};
    char* ds5_map = SDL_GetGamepadMappingForID(ds5_id);
    if (!ds5_map) throw std::runtime_error(SDL_GetError());
    std::string ds5_cfg(ds5_map);
    SDL_free(ds5_map);
    if (const auto pos = ds5_cfg.find("type:"); pos != std::string::npos)
        ds5_cfg.erase(pos, ds5_cfg.find(',', pos) - pos + 1);
    ds5_cfg += ",type:ps5,";
    if (!SDL_SetGamepadMapping(ds5_id, ds5_cfg.c_str())) throw std::runtime_error(SDL_GetError());
    sgt::host::GameInput ds5_host(ds5_id);
    if (!ds5_host.gamepad(0) || SDL_GetGamepadType(ds5_host.gamepad(0)) != SDL_GAMEPAD_TYPE_PS5)
        throw std::runtime_error("Virtual DualSense failed to open as PS5 gamepad");
    ds5_host.gamepad_feedback(0, true, 0.2f, 0.3f, 0.7f, 0.f, 0.6f, 0.5f, 0.05f, 0.f, 2, .016f);
    if (!ds5_probe.rumble_calls || (!ds5_probe.low && !ds5_probe.high) || !ds5_probe.effect_calls ||
        ds5_probe.effect[0] != 0x0c || ds5_probe.effect[10] != 0x21 || ds5_probe.effect[21] != 0x21)
        throw std::runtime_error("DualSense driving rumble or progressive trigger resistance missing");
    // Verify ABS pulsation on L2 (0x26) and wheelspin buzz on R2 (0x26) via packet generator, plus shift/impact rumble.
    const auto abs_pkt = sgt::host::ps5_trigger_packet(0.f, 0.85f, 0.4f, 0.5f, 0.35f);
    const auto spin_pkt = sgt::host::ps5_trigger_packet(0.9f, 0.f, 0.8f, 0.3f, 0.4f);
    if (abs_pkt[21] != 0x26 || abs_pkt[30] < 18 || spin_pkt[10] != 0x26 || spin_pkt[19] < 22)
        throw std::runtime_error("DualSense ABS or wheelspin trigger vibration packet mismatch");
    ds5_host.release_ps5_feedback(0);
    if (ds5_probe.effect[0] != 0x0c || ds5_probe.effect[10] != 0x05 || ds5_probe.effect[21] != 0x05)
        throw std::runtime_error("DualSense trigger release did not send 0x05 off packet");
    log << "DualSense rumble, progressive/vibrating adaptive triggers and clean release verified.\n";

    // Verify right-stick exterior camera orbit in single-screen, Drag Race (split-screen 1P), and 2P split-screen.
    {
        const auto attach_orbit_pad = [](const char* name) {
            SDL_VirtualJoystickDesc d{};
            SDL_INIT_INTERFACE(&d);
            d.name = name;
            d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            d.naxes = SDL_GAMEPAD_AXIS_COUNT;
            const auto jid = SDL_AttachVirtualJoystick(&d);
            if (!jid) throw std::runtime_error(SDL_GetError());
            return jid;
        };
        const std::array<SDL_JoystickID, 4> cam_ids{
            attach_orbit_pad("Sega GT Orbit P1"),
            attach_orbit_pad("Sega GT Orbit P2"),
            0, 0
        };
        struct DetachOrbitPads
        {
            std::array<SDL_JoystickID, 4> ids;
            ~DetachOrbitPads()
            {
                for (auto jid : ids)
                {
                    if (jid) SDL_DetachVirtualJoystick(jid);
                }
            }
        } detach_orbit{cam_ids};

        sgt::host::GameInput cam_host(cam_ids);
        XboxInput cam_input(cam_host);
        XboxVirtualMemory cam_mem;
        std::vector<uint8_t> mem(0x600000, 0);
        Cpu ccpu;
        ccpu.mem = mem.data();
        ccpu.eip = 0x17657;
        ccpu.wr32(0x4e4320u, 60u);
        ccpu.wr32(0x52326cu, 1u);

        constexpr uint32_t actor0 = 0x100000u, actor1 = 0x101000u;
        constexpr uint32_t body0 = 0x102000u, body1 = 0x103000u;
        ccpu.wr32(0x4aad78u, actor0);
        ccpu.wr32(0x4aad7cu, actor1);
        ccpu.wr32(0x4e3f38u, body0);
        ccpu.wr32(0x4e3f3cu, body1);
        ccpu.wr32(actor0 + 0x1e8u, body0);
        ccpu.wr32(actor1 + 0x1e8u, body1);
        ccpu.wrf32(body0 + 0x2c0u, 0.f);
        ccpu.wrf32(body0 + 0x2c8u, 0.f);
        ccpu.wrf32(body1 + 0x2c0u, 10.f);
        ccpu.wrf32(body1 + 0x2c8u, 0.f);

        auto reset_actor = [&](uint32_t a, float cx, uint32_t mode) {
            ccpu.wr32(a + 0x770u, mode);
            ccpu.wrf32(a + 0x10u, cx);
            ccpu.wrf32(a + 0x18u, -5.f);
            ccpu.wr32(a + 0x20u, 0u);
        };
        auto pump_pads = [&](Sint16 p1_rx, Sint16 p2_rx) {
            SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(cam_ids[0]), SDL_GAMEPAD_AXIS_RIGHTX, p1_rx);
            SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(cam_ids[1]), SDL_GAMEPAD_AXIS_RIGHTX, p2_rx);
            SDL_UpdateGamepads();
            std::array<uint32_t, 4> edges{};
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) cam_host.event(ev, edges);
            cam_input.sample();
        };

        // 1) Drag Race (split == 1, players == 1): P1 exterior orbits, AI opponent slot 1 untouched.
        ccpu.wr32(0x4e42e8u, 1u);
        ccpu.wr32(0x523270u, 1u);
        pump_pads(24000, -24000);
        for (int i = 0; i < 10; ++i)
        {
            reset_actor(actor0, 0.f, 2u);
            ccpu.r[6] = actor0;
            cam_input.camera(ccpu, cam_mem, log);
            reset_actor(actor1, 10.f, 2u);
            ccpu.r[6] = actor1;
            cam_input.camera(ccpu, cam_mem, log);
        }
        if (std::abs(ccpu.rdf32(actor0 + 0x10u)) < 1.f || ccpu.rd32(actor0 + 0x20u) == 0u)
            throw std::runtime_error("Drag Race player exterior camera did not orbit with right stick");
        if (std::abs(ccpu.rdf32(actor1 + 0x10u) - 10.f) > 1e-4f || ccpu.rd32(actor1 + 0x20u) != 0u)
            throw std::runtime_error("Drag Race AI opponent camera should not orbit");

        // 2) 2P split-screen (split == 1, players == 2): both players orbit independently in opposite directions.
        ccpu.wr32(0x523270u, 2u);
        for (int i = 0; i < 10; ++i)
        {
            reset_actor(actor0, 0.f, 2u);
            ccpu.r[6] = actor0;
            cam_input.camera(ccpu, cam_mem, log);
            reset_actor(actor1, 10.f, 2u);
            ccpu.r[6] = actor1;
            cam_input.camera(ccpu, cam_mem, log);
        }
        const float p1_dx = ccpu.rdf32(actor0 + 0x10u);
        const float p2_dx = ccpu.rdf32(actor1 + 0x10u) - 10.f;
        if (std::abs(p1_dx) < 1.f || std::abs(p2_dx) < 1.f || (p1_dx * p2_dx) >= 0.f)
            throw std::runtime_error("2P split-screen cameras did not orbit independently");

        // 3) Bumper view (mode == 1) and Watch mode (0x52326c == 5) must stay untouched.
        reset_actor(actor0, 0.f, 1u);
        ccpu.r[6] = actor0;
        cam_input.camera(ccpu, cam_mem, log);
        if (std::abs(ccpu.rdf32(actor0 + 0x10u)) > 1e-4f || ccpu.rd32(actor0 + 0x20u) != 0u)
            throw std::runtime_error("Bumper view camera should not orbit");
        ccpu.wr32(0x52326cu, 5u);
        reset_actor(actor0, 0.f, 2u);
        ccpu.r[6] = actor0;
        cam_input.camera(ccpu, cam_mem, log);
        if (std::abs(ccpu.rdf32(actor0 + 0x10u)) > 1e-4f || ccpu.rd32(actor0 + 0x20u) != 0u)
            throw std::runtime_error("Watch mode camera should not orbit");

        log << "Right-stick exterior camera orbit verified for Drag Race and split-screen.\n";

        // 4) Rigid hood camera placement from LOD0 car body mesh + exact chassis lock (body + 0x100) + zeroed shake.
        {
            cam_input.set_hood_camera(true);
            ccpu.wr32(0x4e42e8u, 0u); // single-screen
            ccpu.wr32(0x4e42f4u, 0u);
            ccpu.wr32(0x5230d0u, 3u); // main 3D race pass
            ccpu.wr32(0x52326cu, 1u); // active race
            ccpu.wr32(0x523270u, 1u);
            ccpu.wr32(actor0 + 0x770u, 1u); // driver mode
            ccpu.wr32(actor0 + 0x774u, 3u); // 4th slot = hood camera
            ccpu.wrf32(actor0 + 0x5cu, 0.15f); // near plane
            ccpu.wrf32(body0 + 0x44cu, 2.0f);  // front_z
            ccpu.wr32(body0 + 0x60u, 7u);      // synthetic model_id = 7
            constexpr uint32_t profile0 = 0x104000u;
            ccpu.wr32(body0 + 0x6cu, profile0);
            ccpu.wrf32(profile0 + 0x34u, 0.20f); // ride_height_y = 0.20m

            // Build a synthetic LOD0 car body mesh (roof at y=1.05m -> 1.25m world, sloping windshield,
            // flat hood from z=0.5m..2.0m at y=0.65m..0.55m -> 0.85m..0.75m chassis, scale 0.1).
            constexpr uint32_t lod_idx = 5u;
            constexpr uint32_t model_ptr = 0x110000u;
            constexpr uint32_t mat_ptr = 0x110100u;
            constexpr uint32_t mesh_ptr = 0x110300u;
            constexpr uint32_t vb_obj = 0x110400u;
            constexpr uint32_t ib_obj = 0x110420u;
            constexpr uint32_t vb_data = 0x111000u;
            constexpr uint32_t ib_data = 0x112000u;
            ccpu.wr32(7u * 0xecu + 0x3e406cu, lod_idx);
            ccpu.wr32(0x55d8f8u + lod_idx * 8u, model_ptr);
            ccpu.wr32(0x55d8f8u + lod_idx * 8u + 4u, 2u);
            ccpu.wr32(model_ptr + 0x24u, 1u);
            ccpu.wr32(model_ptr + 0x28u, mat_ptr);
            ccpu.wr32(mat_ptr + 4u, 0x8000u); // opaque z-write
            ccpu.wr32(mat_ptr + 0x78u, 1u);
            ccpu.wr32(mat_ptr + 0x7cu, mesh_ptr);
            ccpu.wr32(mesh_ptr + 0u, 2u);  // triangle list
            ccpu.wr32(mesh_ptr + 8u, 1u);  // active
            ccpu.wr32(mesh_ptr + 0x14u, 0u);
            ccpu.wr32(mesh_ptr + 0x18u, 0u);
            ccpu.wr32(mesh_ptr + 0x20u, vb_obj);
            ccpu.wr32(mesh_ptr + 0x24u, ib_obj);
            ccpu.wr32(mesh_ptr + 0x2cu, 12u); // stride = 12 bytes (xyz)
            ccpu.wr32(mesh_ptr + 0x34u, 6u);  // 6 triangles (roof + windshield + hood quads)
            ccpu.wr32(vb_obj + 4u, vb_data);
            ccpu.wr32(ib_obj + 4u, ib_data);

            // Vertices in model units (x10 meters; +0.20m ride_height_y added by estimator):
            // Roof z=-5..1 (y=10.5 -> 1.25m), windshield z=1..5 (y=10.5..6.5), hood z=5..20 (y=6.5..5.5 -> 0.85..0.75m)
            const std::array<std::array<float, 3>, 8> verts{{
                {-4.f, 10.5f, -5.f}, {4.f, 10.5f, -5.f},
                {-4.f, 10.5f,  1.f}, {4.f, 10.5f,  1.f},
                {-4.f,  6.5f,  5.f}, {4.f,  6.5f,  5.f},
                {-4.f,  5.5f, 20.f}, {4.f,  5.5f, 20.f},
            }};
            for (size_t vi = 0; vi < verts.size(); ++vi)
            {
                ccpu.wrf32(vb_data + uint32_t(vi * 12u + 0u), verts[vi][0]);
                ccpu.wrf32(vb_data + uint32_t(vi * 12u + 4u), verts[vi][1]);
                ccpu.wrf32(vb_data + uint32_t(vi * 12u + 8u), verts[vi][2]);
            }
            const std::array<uint16_t, 18> indices{
                0, 1, 2, 1, 3, 2, // roof
                2, 3, 4, 3, 5, 4, // windshield
                4, 5, 6, 5, 7, 6, // hood
            };
            for (size_t ii = 0; ii < indices.size(); ++ii)
                ccpu.wr16(ib_data + uint32_t(ii * 2u), indices[ii]);

            // Place the car at a non-trivial rotated pose (yaw, pitch, roll) + non-zero shake.
            auto car_mat = sgt::detail::driver_basis_identity();
            sgt::detail::driver_yaw(car_mat, 11000);
            sgt::detail::driver_pitch(car_mat, 1400);
            sgt::detail::driver_roll(car_mat, -1900);
            car_mat[12] = 42.f;
            car_mat[13] = 3.5f;
            car_mat[14] = -18.f;
            for (unsigned k = 0; k < 16u; ++k)
                ccpu.wrf32(body0 + 0x100u + k * 4u, car_mat[k]);
            // Inject non-zero shake that must be cleared by the rigid hood camera lock.
            ccpu.wrf32(actor0 + 0x2cu, 0.25f);
            ccpu.wrf32(actor0 + 0x30u, -0.15f);
            ccpu.wrf32(actor0 + 0x34u, 0.10f);
            ccpu.wr32(actor0 + 0x38u, 400u);
            ccpu.wr32(actor0 + 0x3cu, 300u);
            ccpu.wr32(actor0 + 0x40u, 200u);

            // Invoke at 0x2fe10 (actor in r[1]) and verify rigid chassis lock + mesh placement + zeroed shake.
            ccpu.eip = 0x2fe10u;
            ccpu.r[1] = actor0;
            ccpu.r[6] = 0u;
            cam_input.camera(ccpu, cam_mem, log);

            if (ccpu.rdf32(actor0 + 0x2cu) != 0.f || ccpu.rdf32(actor0 + 0x30u) != 0.f ||
                ccpu.rdf32(actor0 + 0x34u) != 0.f || ccpu.rd32(actor0 + 0x38u) != 0u ||
                ccpu.rd32(actor0 + 0x3cu) != 0u || ccpu.rd32(actor0 + 0x40u) != 0u)
                throw std::runtime_error("Hood camera failed to clear independent camera shake");

            // Transform the published camera position back into car chassis space and verify hood height/Z.
            const std::array<float, 3> rel{
                ccpu.rdf32(actor0 + 0x10u) - car_mat[12],
                ccpu.rdf32(actor0 + 0x14u) - car_mat[13],
                ccpu.rdf32(actor0 + 0x18u) - car_mat[14]};
            const float local_x = rel[0] * car_mat[0] + rel[1] * car_mat[1] + rel[2] * car_mat[2];
            const float local_y = rel[0] * car_mat[4] + rel[1] * car_mat[5] + rel[2] * car_mat[6];
            const float local_z = rel[0] * car_mat[8] + rel[1] * car_mat[9] + rel[2] * car_mat[10];
            if (std::abs(local_x) > 1e-3f || local_y < 0.90f || local_y > 1.15f || local_z < 0.45f || local_z > 0.85f)
                throw std::runtime_error("Mesh-derived hood camera mount out of expected cowl/hood bounds");

            // Reconstruct camera basis via FUN_0002fe10 Euler order and confirm camera forward & up align rigidly with car!
            const auto cam_vec = sgt::driver_camera_vectors({
                int(ccpu.rd32(actor0 + 0x1cu)), int(ccpu.rd32(actor0 + 0x20u)), int(ccpu.rd32(actor0 + 0x24u))});
            const float fwd_dot_car_right = cam_vec[0] * car_mat[0] + cam_vec[1] * car_mat[1] + cam_vec[2] * car_mat[2];
            const float fwd_dot_car_fwd = cam_vec[0] * car_mat[8] + cam_vec[1] * car_mat[9] + cam_vec[2] * car_mat[10];
            const float up_dot_car_right = cam_vec[3] * car_mat[0] + cam_vec[4] * car_mat[1] + cam_vec[5] * car_mat[2];
            if (std::abs(fwd_dot_car_right) > 0.005f || fwd_dot_car_fwd < 0.985f || std::abs(up_dot_car_right) > 0.005f)
                throw std::runtime_error("Rigid hood camera orientation drifted relative to rotated car chassis");

            // Mirror pass (0x5230d0 == 8) must NOT be overwritten by hood camera.
            ccpu.wr32(0x5230d0u, 8u);
            ccpu.wrf32(actor0 + 0x10u, 999.f);
            cam_input.camera(ccpu, cam_mem, log);
            if (ccpu.rdf32(actor0 + 0x10u) != 999.f)
                throw std::runtime_error("Hood camera overwrote rear-view mirror pass");
            ccpu.wr32(0x5230d0u, 3u);

            log << "Rigid mesh-derived hood camera lock verified at local y=" << local_y
                << " z=" << local_z << ".\n";

            // 5) Verify adjustable FOV, dynamic speed FOV, chase distance/height, stiffness, and look-to-apex.
            pump_pads(0, 0);
            ccpu.wr32(0x4e42e8u, 0u);
            ccpu.wr32(0x523270u, 1u);
            ccpu.wr32(0x52326cu, 1u);
            ccpu.wr32(0x4e4320u, 60u);
            ccpu.wr32(actor0 + 0x1e8u, body0);
            ccpu.wr32(actor0 + 0x770u, 2u); // chase far
            ccpu.wr32(actor0 + 0x774u, 0u);
            ccpu.wrf32(0x2e33f8u + 2u * 0x20u + 4u, 0.7f);
            ccpu.wrf32(0x2e33f8u + 2u * 0x20u + 8u, 7.25f);
            ccpu.wrf32(actor0 + 0x738u, 0.7f);
            ccpu.wrf32(actor0 + 0x73cu, 7.25f);
            ccpu.r[6] = actor0;

            // Default settings must preserve original values verbatim.
            cam_input.set_camera_tuning(56, 0, 0.f, 0.f, 0, 0);
            ccpu.eip = 0x17657u;
            ccpu.wrf32(actor0 + 0x28u, 56.f);
            ccpu.wrf32(body0 + 0x424u, 1.2f);
            cam_input.camera(ccpu, cam_mem, log);
            if (ccpu.rdf32(actor0 + 0x28u) != 56.f)
                throw std::runtime_error("Default camera tuning altered original FOV");

            // Custom FOV + dynamic speed FOV ramp (single-screen & split-screen).
            cam_input.set_camera_tuning(70, 10, 1.5f, 0.5f, 10, 12);
            for (int f = 0; f < 60; ++f)
            {
                ccpu.eip = 0x17657u;
                ccpu.wrf32(actor0 + 0x28u, 56.f);
                ccpu.wrf32(body0 + 0x424u, 1.3f); // 78 m/s (~280 km/h) -> full speed FOV boost
                cam_input.camera(ccpu, cam_mem, log);
            }
            if (std::abs(ccpu.rdf32(actor0 + 0x28u) - 80.f) > 0.3f)
                throw std::runtime_error("FOV + dynamic speed FOV mismatch");

            // Split-screen scales FOV proportionally (0.5x vertical).
            ccpu.wr32(0x4e42e8u, 1u);
            ccpu.eip = 0x17657u;
            ccpu.wrf32(actor0 + 0x28u, 28.f);
            cam_input.camera(ccpu, cam_mem, log);
            if (std::abs(ccpu.rdf32(actor0 + 0x28u) - 40.f) > 0.3f)
                throw std::runtime_error("Split-screen FOV scaling mismatch");
            ccpu.wr32(0x4e42e8u, 0u);

            // Chase distance & height at 0x2260b.
            ccpu.eip = 0x2260bu;
            cam_input.camera(ccpu, cam_mem, log);
            if (std::abs(ccpu.rdf32(actor0 + 0x738u) - 1.2f) > 1e-3f ||
                std::abs(ccpu.rdf32(actor0 + 0x73cu) - 8.75f) > 1e-3f)
                throw std::runtime_error("Chase height/distance tuning mismatch at 0x2260b");

            // Chase yaw stiffness (10 = rigid lock) at 0x22658.
            ccpu.r[4] = 0x105000u;
            ccpu.wr16(ccpu.r[4] + 0x34u, 0x2000u);
            ccpu.wr32(actor0 + 0x120u, 0x1000u);
            ccpu.eip = 0x22658u;
            cam_input.camera(ccpu, cam_mem, log);
            if (int16_t(ccpu.rd16(actor0 + 0x120u)) != int16_t(0x2000u))
                throw std::runtime_error("Rigid chase stiffness did not snap yaw to target at 0x22658");

            // Look-to-apex rotates camera yaw smoothly in the car's turn direction at speed.
            ccpu.wrf32(body0 + 0x2d0u, 0.f);
            ccpu.wrf32(body0 + 0x424u, 0.5f); // 30 m/s
            ccpu.eip = 0x17657u;
            for (int f = 1; f <= 30; ++f)
            {
                ccpu.wrf32(body0 + 0x2d0u, float(f) * 0.015f); // +0.9 rad/s left turn
                ccpu.wr32(actor0 + 0x20u, 0u);
                ccpu.wrf32(actor0 + 0x28u, 56.f);
                cam_input.camera(ccpu, cam_mem, log);
            }
            const int32_t apex_units = int32_t(ccpu.rd32(actor0 + 0x20u));
            if (apex_units < 1200 || apex_units > 2500)
                throw std::runtime_error("Look-to-apex yaw lead out of expected range");

            // Look-to-apex must stay silent at standstill (speed-gated).
            for (int f = 1; f <= 60; ++f)
            {
                ccpu.wrf32(body0 + 0x2d0u, float(30 + f) * 0.015f);
                ccpu.wrf32(body0 + 0x424u, 0.01f); // 0.6 m/s (below 4 m/s gate)
                ccpu.wr32(actor0 + 0x20u, 0u);
                ccpu.wrf32(actor0 + 0x28u, 56.f);
                cam_input.camera(ccpu, cam_mem, log);
            }
            if (std::abs(int32_t(ccpu.rd32(actor0 + 0x20u))) > 50)
                throw std::runtime_error("Look-to-apex did not decay at standstill");

            log << "Adjustable FOV, chase distance/height/stiffness, and look-to-apex verified.\n";
        }
    }
}
