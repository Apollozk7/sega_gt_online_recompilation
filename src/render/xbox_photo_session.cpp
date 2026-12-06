// Photo Mode session orchestration: pausing guest simulation, re-rendering the
// frozen frame from the Photo Mode camera, and clean full-res capture presentation.
#include "render/xbox_graphics.h"
#include "audio/xbox_audio.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "xbox/runtime.h"
#include "render/controller_icons.h"
#include "app/frame_capture.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ostream>
#include <stdexcept>

void XboxGraphics::present_photo_display(bool capture_clean_photo, std::ostream& log)
{
    struct Frame
    {
        XboxGraphics& graphics;
        SDL_Texture* texture;
        bool capture_clean;
        std::ostream& log;
        std::string error;
    } frame{*this, interp.display_texture, capture_clean_photo, log};

    const auto display = [](void* data)
    {
        auto& f = *static_cast<Frame*>(data);
        auto& g = f.graphics;
        if (f.texture)
        {
            if (!SDL_RenderTexture(g.renderer, f.texture, nullptr, nullptr))
            {
                f.error = SDL_GetError();
                return;
            }
        }
        else if (!SDL_SetRenderDrawColor(g.renderer, 0, 0, 0, 255) || !SDL_RenderClear(g.renderer))
        {
            f.error = SDL_GetError();
            return;
        }

        // Capture pure HUD-less photo before drawing Photo Mode UI overlays.
        if (f.capture_clean && g.photo_mode)
        {
            try
            {
                const std::string saved = sgt::host::PhotoMode::capture_png(g.renderer, g.paper_white_nits, g.hdr_output);
                g.photo_mode->notify_photo_saved(saved);
            }
            catch (const std::exception& ex)
            {
                g.photo_mode->notify_photo_failed(ex.what());
            }
        }

        if (g.photo_mode)
        {
            g.photo_mode->draw_overlay(g.renderer, false);
        }

        if (!SDL_RenderPresent(g.renderer))
        {
            f.error = SDL_GetError();
        }
    };

    if (!SDL_RunOnMainThread(display, &frame, true))
    {
        throw std::runtime_error(SDL_GetError());
    }
    if (!frame.error.empty())
    {
        throw std::runtime_error(frame.error);
    }
}

static bool photo_camera_changed(const std::array<float, 16>& view_a, const std::array<float, 16>& view_b,
                                 const std::array<float, 16>& proj_a, const std::array<float, 16>& proj_b)
{
    for (size_t i = 0; i < 16; ++i)
    {
        if (std::fabs(view_a[i] - view_b[i]) > 1e-5f)
        {
            return true;
        }
        if (std::fabs(proj_a[i] - proj_b[i]) > 1e-5f)
        {
            return true;
        }
    }
    return false;
}

void XboxGraphics::begin_photo_mode_session(Cpu& cpu, std::unique_ptr<XboxFrameRecording> rec, std::ostream& log)
{
    if (!photo_mode || !rec || !rec->curr_camera.valid)
    {
        if (rec)
        {
            interp.pool.push_back(std::move(rec));
        }
        return;
    }

    // Extract player car world matrix for Orbit & Auto-Focus (falling back to guest car struct in bumper cam).
    std::array<float, 16> car_world{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    bool has_car_anchor = false;
    if (rec->curr_car_worlds[0].valid)
    {
        const auto& w = rec->curr_car_worlds[0].world;
        if (std::isfinite(w[12]) && std::isfinite(w[13]) && std::isfinite(w[14]))
        {
            car_world = w;
            has_car_anchor = true;
        }
    }
    if (!has_car_anchor)
    {
        const uint32_t car = cpu.rd32(0x004e3f38u);
        if (car >= 0x10000u && car + 0x140u < 0x04000000u)
        {
            std::array<float, 16> m{};
            bool finite = true;
            for (uint32_t k = 0; k < 16u; ++k)
            {
                m[k] = cpu.rdf32(car + 0x100u + k * 4u);
                if (!std::isfinite(m[k]))
                {
                    finite = false;
                    break;
                }
            }
            if (finite && (m[12] * m[12] + m[13] * m[13] + m[14] * m[14]) > 1e-4f)
            {
                car_world = m;
                has_car_anchor = true;
            }
        }
    }

    if (interp.photo_rec)
    {
        interp.pool.push_back(std::move(interp.photo_rec));
    }
    interp.photo_rec = std::move(rec);
    interp.photo_saved_car_worlds = interp.photo_rec->curr_car_worlds;
    if (has_car_anchor && !interp.photo_saved_car_worlds[0].valid)
    {
        interp.photo_saved_car_worlds[0].valid = true;
        interp.photo_saved_car_worlds[0].world = car_world;
    }

    // Freeze guest timers and Xbox audio cleanly while in Photo Mode.
    pause_xbox_clock();
    if (photo_audio)
    {
        photo_audio->set_paused(true);
    }

    const float cam_asp = camera_aspect();
    const float scene_aspect = (cam_asp > 0.1f) ? cam_asp : (4.0f / 3.0f);
    photo_mode->begin_session(
        interp.photo_rec->curr_camera.view,
        interp.photo_rec->curr_camera.projection,
        interp.photo_rec->curr_camera.proj980,
        car_world,
        has_car_anchor,
        scene_aspect);

    interp.photo_active = true;
    interp.photo_rerender_in_flight = false;
    interp.photo_guest_cam_applied = false;
    interp.photo_has_rendered_cam = true;
    interp.photo_pending_capture = false;
    interp.photo_rendered_view = interp.photo_rec->curr_camera.view;
    interp.photo_rendered_proj = interp.photo_rec->curr_camera.projection;
    interp.photo_requested_view = interp.photo_rendered_view;
    interp.photo_requested_proj = interp.photo_rendered_proj;
    interp.photo_saved = {};
    interp.photo_rec->uploaded = false;
    interp.photo_last_present_ns = SDL_GetTicksNS();

    drive_photo_mode_loop(cpu, log, false);
}

void XboxGraphics::drive_photo_mode_loop(Cpu& cpu, std::ostream& log, bool present_immediately)
{
    if (!interp.photo_active || !photo_mode || !interp.photo_rec)
    {
        end_photo_mode_session(&cpu);
        return;
    }

    constexpr uint64_t k_min_frame_ns = 8333333ull; // ~120 Hz cap inside Photo Mode

    if (present_immediately)
    {
        const bool do_capture = interp.photo_pending_capture;
        interp.photo_pending_capture = false;
        replay_recording(*interp.photo_rec, 1.0f, log);
        present_photo_display(do_capture, log);
        const uint64_t after_ns = SDL_GetTicksNS();
        if (interp.photo_last_present_ns && after_ns < interp.photo_last_present_ns + k_min_frame_ns)
        {
            sleep_until_ns(interp.photo_last_present_ns + k_min_frame_ns);
        }
    }

    while (!quit_flag || !quit_flag->load(std::memory_order_relaxed))
    {
        const uint64_t now_ns = SDL_GetTicksNS();
        const float dt = float(double(now_ns > interp.photo_last_present_ns ? (now_ns - interp.photo_last_present_ns) : 0ull) * 1e-9);
        interp.photo_last_present_ns = now_ns;

        bool want_capture = false;
        if (!photo_mode->update(dt, want_capture))
        {
            end_photo_mode_session(&cpu);
            return;
        }

        const auto state = photo_mode->render_state();
        const uint32_t race_mode = cpu.rd32(0x005235bcu);
        const bool can_guest_rerender =
            race_mode != 0u && race_mode != 0x19u &&
            cpu.rd32(0x00523f64u) != 0u && cpu.rd32(0x004aad78u) != 0u;
        const bool cam_dirty = can_guest_rerender &&
                               (!interp.photo_has_rendered_cam ||
                                photo_camera_changed(state.view, interp.photo_rendered_view,
                                                     state.projection, interp.photo_rendered_proj));
        if (cam_dirty)
        {
            interp.photo_pending_capture = interp.photo_pending_capture || want_capture;
            interp.photo_requested_view = state.view;
            interp.photo_requested_proj = state.projection;
            interp.photo_rerender_in_flight = true;
            interp.photo_guest_cam_applied = false;
            interp.photo_recording_frame = true;
            interp.scene_active = true;
            begin_interp_recording();
            return;
        }

        const bool do_capture = want_capture || interp.photo_pending_capture;
        interp.photo_pending_capture = false;
        replay_recording(*interp.photo_rec, 1.0f, log);
        present_photo_display(do_capture, log);

        const uint64_t after_ns = SDL_GetTicksNS();
        if (after_ns < now_ns + k_min_frame_ns)
        {
            sleep_until_ns(now_ns + k_min_frame_ns);
        }
    }

    end_photo_mode_session(&cpu);
}

void XboxGraphics::end_photo_mode_session(Cpu* cpu)
{
    if (cpu)
    {
        auto& saved = interp.photo_saved;
        if (saved.car_vis_actor)
        {
            cpu->wr32(saved.car_vis_actor + 0x770u, saved.car_vis_orig_mode);
        }
        if (saved.saved && saved.actor_addr)
        {
            for (size_t i = 0; i < saved.actor_dwords.size(); ++i)
            {
                cpu->wr32(saved.actor_addr + 0x10u + uint32_t(i) * 4u, saved.actor_dwords[i]);
            }
            for (uint32_t i = 0; i < 3u; ++i)
            {
                cpu->wr32(0x005236d0u + i * 4u, saved.cam_pos_dwords[i]);
                cpu->wr32(0x00523670u + i * 4u, saved.cam_ang_dwords[i]);
            }
        }
    }
    interp.photo_saved = {};
    interp.photo_rerender_in_flight = false;
    interp.photo_guest_cam_applied = false;
    interp.photo_recording_frame = false;
    interp.photo_pending_capture = false;
    interp.photo_has_rendered_cam = false;
    if (interp.photo_rec)
    {
        interp.pool.push_back(std::move(interp.photo_rec));
    }

    const bool was_active = interp.photo_active;
    interp.photo_active = false;
    if (was_active)
    {
        if (photo_mode)
        {
            photo_mode->end_session();
        }
        if (photo_audio)
        {
            photo_audio->set_paused(false);
        }
        resume_xbox_clock();
    }

    // Clear stale interpolation history so resuming gameplay never interpolates from the Photo Mode camera.
    while (!interp.ready.empty())
    {
        interp.pool.push_back(std::move(interp.ready.front()));
        interp.ready.pop_front();
    }
    previous_camera.valid = false;
    camera_continuous = false;
    interp.last_guest_frame_ns = 0;
    interp.last_render_clock_ns = 0;
    interp.next_present_ns = 0;
    interp.has_last_rendered_cam = false;
    interp.last_subframe_recording_frame = 0;
    interp.last_subframe_valid.clear();
}

void XboxGraphics::apply_photo_guest_hook(Cpu& cpu)
{
    if (!interp.photo_active || !interp.photo_rerender_in_flight || !photo_mode)
    {
        return;
    }

    auto& saved = interp.photo_saved;
    const uint32_t pc = cpu.eip;

    if (pc == 0x000aad90u)
    {
        // Save idle timer before FUN_000aa530 runs; allow per-frame render pool resets (0xaae11..0xaae6c).
        saved.saved_idle_timer = cpu.rd32(0x004e42f8u);
        return;
    }

    if (pc == 0x000aae71u)
    {
        // Restore idle timer and skip pad poll, timers, DAT_004e430c++ and state transitions (0xaae71..0xaaec5).
        cpu.wr32(0x004e42f8u, saved.saved_idle_timer);
        saved.saved_state_counter = cpu.rd32(0x004e3fb4u);
        cpu.eip = 0x000aaecau;
        return;
    }

    if (pc == 0x000aaed4u)
    {
        // Restore state tick counter incremented by FUN_000ab440 and skip CRI ADX server tick (0x195660).
        cpu.wr32(0x004e3fb4u, saved.saved_state_counter);
        cpu.eip = 0x000aaed9u;
        return;
    }

    if (pc == 0x0006fe80u || pc == 0x0006f180u)
    {
        if (pc == 0x0006fe80u)
        {
            const uint32_t mode = cpu.rd32(0x005235bcu);
            if (mode == 0u || mode == 0x19u)
            {
                return;
            }
        }
        // Emulate the exact stack frame & render-global prologue of FUN_0006f180 (0x6f180..0x6f1ee),
        // then jump directly to pure rendering at 0x6f29c (skipping all simulation task lists and DAT_004e4484++).
        cpu.r[4] -= 0x48u;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        cpu.wr32(0x005230c0u, cpu.rd32(0x0029ac10u));
        cpu.wr32(0x005230c4u, cpu.rd32(0x002b3f28u));
        cpu.wr32(0x005230c8u, 2u);
        cpu.wr8(0x005236dcu, 1u);
        cpu.wr32(0x004e3f90u, cpu.rd32(0x0029b1d0u));
        // Preserve the existing draw list head/tail at 0x523f64/0x523f68 from the frozen frame
        // so 0x144650/0x144670 re-draw the course and cars against the updated Photo Mode camera.
        cpu.wr32(0x005230d0u, 3u);
        cpu.r[6] = 0u;
        cpu.r[3] = 2u;
        cpu.r[5] = 3u;
        cpu.r[7] = 1u;
        cpu.eip = 0x0006f29cu;
        return;
    }

    if (pc == 0x0002fe10u)
    {
        const uint32_t actor = cpu.r[1];
        const uint32_t slot = cpu.rd32(0x004e42e4u);
        const uint32_t pass = cpu.rd32(0x005230d0u);
        if (!actor || slot != 0u || pass == 8u || pass == 9u || pass == 10u)
        {
            saved.active_override_actor = 0;
            return;
        }

        // Save original pre-Photo-Mode camera actor and global camera position/angles once per session.
        if (!saved.saved)
        {
            saved.saved = true;
            saved.actor_addr = actor;
            for (size_t i = 0; i < saved.actor_dwords.size(); ++i)
            {
                saved.actor_dwords[i] = cpu.rd32(actor + 0x10u + uint32_t(i) * 4u);
            }
            for (uint32_t i = 0; i < 3u; ++i)
            {
                saved.cam_pos_dwords[i] = cpu.rd32(0x005236d0u + i * 4u);
                saved.cam_ang_dwords[i] = cpu.rd32(0x00523670u + i * 4u);
            }
        }

        const auto ps = photo_mode->render_state();
        std::array<float, 16> guest_world = ps.inv_view;
        guest_world[8] = -guest_world[8];
        guest_world[9] = -guest_world[9];
        guest_world[10] = -guest_world[10];
        guest_world[11] = -guest_world[11];

        constexpr float k_rad_to_sgt = 65536.0f / 6.28318530717958647692f;
        const float pitch = std::asin(std::clamp(-guest_world[9], -1.0f, 1.0f));
        const float yaw = std::atan2(guest_world[8], guest_world[10]);
        const float roll = std::atan2(guest_world[1], guest_world[5]);

        cpu.wrf32(actor + 0x10u, ps.inv_view[12]);
        cpu.wrf32(actor + 0x14u, ps.inv_view[13]);
        cpu.wrf32(actor + 0x18u, ps.inv_view[14]);
        cpu.wr32(actor + 0x1cu, static_cast<uint32_t>(static_cast<int32_t>(std::lround(pitch * k_rad_to_sgt))));
        cpu.wr32(actor + 0x20u, static_cast<uint32_t>(static_cast<int32_t>(std::lround(yaw * k_rad_to_sgt))));
        cpu.wr32(actor + 0x24u, static_cast<uint32_t>(static_cast<int32_t>(std::lround(roll * k_rad_to_sgt))));
        cpu.wrf32(actor + 0x28u, ps.fov_deg);
        for (uint32_t off = 0x2cu; off <= 0x40u; off += 4u)
        {
            cpu.wr32(actor + off, 0u);
        }
        saved.active_override_actor = actor;
        return;
    }

    if (pc == 0x0002fe40u)
    {
        const uint32_t actor = cpu.r[6];
        if (!saved.active_override_actor || actor != saved.active_override_actor)
        {
            return;
        }
        const uint32_t proj_ptr = cpu.r[0];
        if (!proj_ptr)
        {
            return;
        }
        // FUN_0016f650 negates row 2 before D3DDevice_SetTransform(1) and 0x5ee240[DAT_006206fc].
        const auto ps = photo_mode->render_state();
        std::array<float, 16> pre_proj = ps.projection;
        pre_proj[8] = -pre_proj[8];
        pre_proj[9] = -pre_proj[9];
        pre_proj[10] = -pre_proj[10];
        pre_proj[11] = -pre_proj[11];
        for (uint32_t i = 0; i < 16u; ++i)
        {
            cpu.wrf32(proj_ptr + i * 4u, pre_proj[i]);
        }
        return;
    }

    if (pc == 0x0002fea4u)
    {
        const uint32_t actor = cpu.r[6];
        if (!saved.active_override_actor || actor != saved.active_override_actor)
        {
            return;
        }
        const uint32_t view_ptr = cpu.r[0];
        const auto ps = photo_mode->render_state();

        std::array<float, 16> guest_world = ps.inv_view;
        guest_world[8] = -guest_world[8];
        guest_world[9] = -guest_world[9];
        guest_world[10] = -guest_world[10];
        guest_world[11] = -guest_world[11];

        std::array<float, 16> guest_view = ps.view;
        guest_view[2] = -guest_view[2];
        guest_view[6] = -guest_view[6];
        guest_view[10] = -guest_view[10];
        guest_view[14] = -guest_view[14];

        for (uint32_t i = 0; i < 16u; ++i)
        {
            cpu.wrf32(actor + 0x70u + i * 4u, guest_world[i]);
            cpu.wrf32(actor + 0xb0u + i * 4u, guest_view[i]);
            if (view_ptr)
            {
                cpu.wrf32(view_ptr + i * 4u, guest_view[i]);
            }
        }
        interp.photo_guest_cam_applied = true;
        saved.active_override_actor = 0;
        return;
    }

    if (pc == 0x000411f0u)
    {
        if (cpu.rd32(0x005230d0u) != 5u || cpu.rd32(0x004e42e8u) != 0u)
        {
            return;
        }
        const auto ps = photo_mode->render_state();
        if (!ps.camera_modified)
        {
            return;
        }
        // FUN_000411f0 hides the player car when camera mode is 1 (bumper) or 0x21 (look-back).
        // Temporarily unmask it while the Photo Mode camera has moved away from the driver's bumper.
        const uint32_t actor = cpu.rd32(0x004aad78u);
        if (!actor)
        {
            return;
        }
        const uint32_t mode = cpu.rd32(actor + 0x770u);
        if (mode == 1u || mode == 0x21u)
        {
            saved.car_vis_actor = actor;
            saved.car_vis_orig_mode = mode;
            cpu.wr32(actor + 0x770u, 2u);
        }
        return;
    }

    if (pc == 0x0006a3edu)
    {
        if (saved.car_vis_actor)
        {
            cpu.wr32(saved.car_vis_actor + 0x770u, saved.car_vis_orig_mode);
            saved.car_vis_actor = 0;
            saved.car_vis_orig_mode = 0;
        }
        return;
    }
}
