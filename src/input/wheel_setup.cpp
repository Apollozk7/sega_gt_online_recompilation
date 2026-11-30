#include "input/wheel_input.h"
#include "input/game_input.h"
#include "input/menu_input.h"
#include "app/launcher_adapter.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

namespace sgt::host
{
namespace
{
std::string format_percent(float value, bool tenths)
{
    char buf[32];
    if (tenths)
        std::snprintf(buf, sizeof(buf), "%.1f%%", value * 100.f);
    else
        std::snprintf(buf, sizeof(buf), "%d%%", int(std::lround(value * 100.f)));
    return buf;
}

std::string format_decimal(float value)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", value);
    return buf;
}

std::string format_label(const char* raw)
{
    std::string label = raw;
    std::replace(label.begin(), label.end(), '_', ' ');
    if (!label.empty())
        label[0] = char(std::toupper(static_cast<unsigned char>(label[0])));
    return label;
}

std::string format_binding(const WheelBinding& b, bool is_axis)
{
    if (b.index < 0)
        return "Unassigned";
    if (b.hat)
    {
        std::string dir;
        if (b.low & SDL_HAT_UP) dir += "U";
        if (b.low & SDL_HAT_DOWN) dir += "D";
        if (b.low & SDL_HAT_LEFT) dir += "L";
        if (b.low & SDL_HAT_RIGHT) dir += "R";
        return "Hat " + std::to_string(b.index + 1) + (dir.empty() ? "" : " " + dir);
    }
    if (is_axis)
        return "Axis " + std::to_string(b.index + 1) + (b.high < b.low ? " (inv)" : "");
    return "Button " + std::to_string(b.index + 1);
}

void set_color(SDL_Renderer* r, unsigned rgb, Uint8 a = 255)
{
    SDL_SetRenderDrawColor(r, Uint8(rgb >> 16), Uint8(rgb >> 8), Uint8(rgb), a);
}

void fill_rect(SDL_Renderer* r, const SDL_FRect& rect, unsigned rgb, Uint8 a = 255)
{
    set_color(r, rgb, a);
    SDL_RenderFillRect(r, &rect);
}

void stroke_rect(SDL_Renderer* r, const SDL_FRect& rect, unsigned rgb, Uint8 a = 255)
{
    set_color(r, rgb, a);
    SDL_RenderRect(r, &rect);
}

void draw_text(SDL_Renderer* r, const std::string& text, float x, float y, unsigned rgb)
{
    set_color(r, rgb);
    SDL_RenderDebugText(r, x, y, text.c_str());
}

void draw_centered(SDL_Renderer* r, const std::string& text, const SDL_FRect& rect, unsigned rgb)
{
    const float x = rect.x + std::max(4.f, (rect.w - float(text.size()) * 8.f) * 0.5f);
    const float y = rect.y + (rect.h - 8.f) * 0.5f;
    draw_text(r, text, x, y, rgb);
}

bool hit(const SDL_FRect& rect, float x, float y)
{
    return x >= rect.x && x <= rect.x + rect.w && y >= rect.y && y <= rect.y + rect.h;
}
} // namespace

bool run_wheel_setup(SDL_Renderer* renderer, GameInput& input,
                     const WheelSettings& initial, const std::string& focus_control, unsigned verify)
{
    auto pending = initial;

    DirectionRepeat repeat;
    constexpr unsigned axis_begin = 2, button_begin = axis_begin + 5, gain_row = button_begin + 21,
                       deadzone_row = gain_row + 1, linearity_row = gain_row + 2,
                       save_row = gain_row + 3, exit_row = save_row + 1;
    constexpr unsigned visible_rows = 10;
    constexpr float list_x = 18.f, list_y = 66.f, list_w = 604.f, row_h = 26.f;

    unsigned selected = 0;
    unsigned scroll = 0;
    int hover_row = -1;
    int capture = -1, stage = 0;
    Uint64 capture_cooldown_until = 0;
    bool dirty = false;
    bool auto_close_on_save = !focus_control.empty();
    std::map<std::pair<std::string, int>, int> baseline;
    std::string status;

    const auto start_capture = [&](unsigned row)
    {
        capture = int(row);
        stage = 0;
        if (row == axis_begin)
            status = "Turn wheel fully LEFT, then press Enter or click Record.";
        else if (row < button_begin)
            status = "Release the pedal/handbrake, then press Enter or click Record.";
        else
            status = "Press the desired wheel button, paddle, gear switch or D-pad.";
    };

    const auto ensure_visible = [&](unsigned row)
    {
        if (row < scroll)
            scroll = row;
        else if (row >= scroll + visible_rows)
            scroll = row - visible_rows + 1;
    };

    if (!focus_control.empty())
    {
        for (unsigned i = 0; i < std::size(wheel_axes); ++i)
            if (focus_control == wheel_axes[i])
            {
                selected = axis_begin + i;
                ensure_visible(selected);
                start_capture(selected);
                break;
            }
        if (capture < 0)
            for (unsigned i = 0; i < std::size(wheel_buttons); ++i)
                if (focus_control == wheel_buttons[i])
                {
                    selected = button_begin + i;
                    ensure_visible(selected);
                    start_capture(selected);
                    break;
                }
    }

    const auto apply_save = [&](bool close_after) -> bool
    {
        try
        {
            save_wheel_settings(pending);
            input.stop_rumble();
            apply_wheel_settings(pending);
            dirty = false;
            status = "Saved and applied to Sega GT Online.";
            return close_after;
        }
        catch (const std::exception& error)
        {
            status = error.what();
            return false;
        }
    };

    const auto auto_enable_note = [&]() -> std::string
    {
        if (!pending.enabled)
        {
            pending.enabled = true;
            return " Wheel enabled automatically. Save to apply.";
        }
        return " Save to apply.";
    };

    const auto clear_row = [&](unsigned row)
    {
        if (row < axis_begin || row >= gain_row)
            return;
        if (row < button_begin)
            pending.axes[row - axis_begin] = {};
        else
            pending.buttons[row - button_begin] = {};
        dirty = true;
        status = "Binding cleared. Save to apply.";
    };

    const auto adjust_setting = [&](unsigned row, int dir)
    {
        if (row <= 1)
        {
            (row ? pending.force_feedback : pending.enabled) =
                !(row ? pending.force_feedback : pending.enabled);
            dirty = true;
            return;
        }
        if (row >= gain_row && row < save_row)
        {
            float& value = row == gain_row       ? pending.feedback_gain
                           : row == deadzone_row ? pending.deadzone
                                                 : pending.linearity;
            const float step = row == linearity_row  ? .05f
                               : row == deadzone_row ? .005f
                                                     : .05f;
            const float lo = row == linearity_row ? .25f : 0.f;
            const float hi = row == linearity_row ? 4.f : row == deadzone_row ? .25f : 1.f;
            value = std::clamp(value + float(dir) * step, lo, hi);
            dirty = true;
        }
    };

    const auto step_axis_capture = [&]()
    {
        if (!stage)
        {
            baseline.clear();
            for (const auto& device : input.wheel().devices())
                for (int axis = 0; axis < SDL_GetNumJoystickAxes(device.joystick); ++axis)
                    baseline[{device.key, axis}] = SDL_GetJoystickAxis(device.joystick, axis);
            stage = 1;
            status = capture == int(axis_begin)
                         ? "Now turn wheel fully RIGHT, then press Enter or click Record."
                         : "Now press pedal/handbrake fully, then press Enter or click Record.";
            return;
        }
        WheelBinding best;
        int distance = 8192;
        for (const auto& device : input.wheel().devices())
            for (int axis = 0; axis < SDL_GetNumJoystickAxes(device.joystick); ++axis)
            {
                const auto found = baseline.find({device.key, axis});
                if (found == baseline.end())
                    continue;
                const int value = SDL_GetJoystickAxis(device.joystick, axis);
                if (std::abs(value - found->second) > distance)
                {
                    distance = std::abs(value - found->second);
                    best.device = device.key;
                    best.index = axis;
                    best.low = found->second;
                    best.high = value;
                }
            }
        if (best.index < 0)
            status = "No axis travel found. Move the control fully and try again.";
        else
        {
            pending.axes[unsigned(capture) - axis_begin] = best;
            dirty = true;
            capture = -1;
            capture_cooldown_until = SDL_GetTicks() + 250;
            status = "Axis calibrated." + auto_enable_note();
        }
    };

    const SDL_FRect btn_primary{18.f, 444.f, 150.f, 24.f};
    const SDL_FRect btn_secondary{176.f, 444.f, 130.f, 24.f};
    const SDL_FRect btn_save{362.f, 444.f, 136.f, 24.f};
    const SDL_FRect btn_close{506.f, 444.f, 116.f, 24.f};

    float mouse_x = -1.f, mouse_y = -1.f;
    input.stop_rumble();
    for (unsigned tick = 0;; ++tick)
    {
        const auto start = SDL_GetTicksNS();
        const auto now_ms = SDL_GetTicks();
        std::array<uint32_t, 4> edges{};
        SDL_Event event;
        bool clear = false, cancel = false;
        bool mouse_confirm = false;
        while (SDL_PollEvent(&event))
        {
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                return false;

            // Keep raw joystick events flowing to WheelInput, but suppress gamepad/button
            // navigation edges during button capture so a wheel that also registers as an
            // SDL_Gamepad cannot trigger Back/Exit on the same button press.
            const bool suppress_nav = capture >= int(button_begin) || now_ms < capture_cooldown_until;
            std::array<uint32_t, 4> discarded{};
            if (suppress_nav &&
                (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
                 event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN || event.type == SDL_EVENT_JOYSTICK_BUTTON_UP ||
                 event.type == SDL_EVENT_JOYSTICK_HAT_MOTION))
                input.event(event, discarded);
            else
                input.event(event, edges);

            if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
            {
                cancel |= event.key.key == SDLK_ESCAPE || event.key.key == SDLK_BACKSPACE;
                clear |= event.key.key == SDLK_DELETE;
                if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER)
                    mouse_confirm = true;
            }
            else if (event.type == SDL_EVENT_MOUSE_MOTION)
            {
                SDL_RenderCoordinatesFromWindow(renderer, event.motion.x, event.motion.y, &mouse_x, &mouse_y);
            }
            else if (event.type == SDL_EVENT_MOUSE_WHEEL && capture < 0)
            {
                if (event.wheel.y > 0 && scroll > 0)
                    --scroll;
                else if (event.wheel.y < 0 && scroll + visible_rows <= exit_row)
                    ++scroll;
            }
            else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
            {
                SDL_RenderCoordinatesFromWindow(renderer, event.button.x, event.button.y, &mouse_x, &mouse_y);
                if (event.button.button == SDL_BUTTON_LEFT)
                {
                    if (capture >= 0)
                    {
                        if (capture < int(button_begin) && hit(btn_primary, mouse_x, mouse_y))
                            step_axis_capture();
                        else if (hit(btn_secondary, mouse_x, mouse_y) || hit(btn_close, mouse_x, mouse_y))
                            cancel = true;
                    }
                    else if (hit(btn_save, mouse_x, mouse_y))
                    {
                        if (apply_save(auto_close_on_save))
                            return true;
                    }
                    else if (hit(btn_close, mouse_x, mouse_y))
                    {
                        return true;
                    }
                    else if (hit(btn_primary, mouse_x, mouse_y))
                    {
                        if (selected >= axis_begin && selected < gain_row)
                            start_capture(selected);
                        else if (selected <= 1)
                            adjust_setting(selected, 1);
                        else if (selected == save_row)
                        {
                            if (apply_save(false))
                                return true;
                        }
                        else if (selected == exit_row)
                            return true;
                    }
                    else if (hit(btn_secondary, mouse_x, mouse_y))
                    {
                        if (selected >= axis_begin && selected < gain_row)
                            clear_row(selected);
                    }
                    else if (mouse_x >= list_x && mouse_x <= list_x + list_w &&
                             mouse_y >= list_y && mouse_y < list_y + visible_rows * row_h)
                    {
                        const unsigned row = scroll + unsigned((mouse_y - list_y) / row_h);
                        if (row <= exit_row)
                        {
                            selected = row;
                            if (row <= 1)
                                adjust_setting(row, 1);
                            else if (row >= axis_begin && row < gain_row)
                                start_capture(row);
                            else if (row >= gain_row && row < save_row)
                            {
                                const float mid = list_x + list_w - 76.f;
                                adjust_setting(row, mouse_x < mid ? -1 : 1);
                            }
                            else if (row == save_row)
                            {
                                if (apply_save(auto_close_on_save))
                                    return true;
                            }
                            else if (row == exit_row)
                                return true;
                        }
                    }
                }
                else if (event.button.button == SDL_BUTTON_RIGHT && capture < 0)
                {
                    if (mouse_x >= list_x && mouse_x <= list_x + list_w &&
                        mouse_y >= list_y && mouse_y < list_y + visible_rows * row_h)
                    {
                        const unsigned row = scroll + unsigned((mouse_y - list_y) / row_h);
                        if (row >= axis_begin && row < gain_row)
                        {
                            selected = row;
                            clear_row(row);
                        }
                    }
                }
            }

            if (capture >= int(button_begin))
            {
                const unsigned index = unsigned(capture) - button_begin;
                WheelBinding binding;
                if (event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN)
                {
                    binding.device = input.wheel().device_key(event.jbutton.which);
                    binding.index = event.jbutton.button;
                }
                else if (event.type == SDL_EVENT_JOYSTICK_HAT_MOTION && event.jhat.value)
                {
                    binding.device = input.wheel().device_key(event.jhat.which);
                    binding.index = event.jhat.hat;
                    binding.hat = true;
                    binding.low = event.jhat.value;
                }
                if (!binding.device.empty())
                {
                    pending.buttons[index] = binding;
                    dirty = true;
                    capture = -1;
                    capture_cooldown_until = SDL_GetTicks() + 250;
                    status = "Button assigned." + auto_enable_note();
                    edges = {};
                }
            }
        }

        if (capture >= int(button_begin) || SDL_GetTicks() < capture_cooldown_until)
        {
            std::array<uint32_t, 4> discarded{};
            input.refresh_wheel(discarded);
            edges = {};
        }
        else
            input.refresh_wheel(edges);

        auto keys = edges[0] | repeat.tick(capture >= 0 ? 0u : (input.held(0) & 0xf000));
        if (mouse_confirm)
            keys |= 1;

        if (verify)
        {
            if (tick == 2)
            {
                selected = verify == 2 ? save_row : axis_begin;
                pending.enabled = !pending.enabled;
                dirty = true;
            }
            if (tick == 4)
            {
                if (verify == 2)
                    keys = 1;
                else
                    cancel = true;
            }
            if (tick == 5 && verify == 2)
                return true;
            if (tick == 6 && verify == 1)
                cancel = true;
        }

        if (cancel || (capture < 0 && (keys & 2050)))
        {
            if (capture >= 0)
            {
                capture = -1;
                status = "Assignment cancelled.";
            }
            else
                return true;
            keys = 0;
        }

        if (capture >= int(axis_begin) && capture < int(button_begin) && (keys & (1 | 1024)))
        {
            step_axis_capture();
            keys = 0;
        }
        else if (capture < 0)
        {
            if (keys & 0x8000)
            {
                selected -= unsigned(selected > 0);
                ensure_visible(selected);
            }
            if (keys & 0x4000)
            {
                selected = std::min(selected + 1, exit_row);
                ensure_visible(selected);
            }
            const bool confirm = (keys & (1 | 1024)) != 0;
            if (selected <= 1 && (confirm || (keys & 0x3000)))
                adjust_setting(selected, 1);
            if (selected >= gain_row && selected < save_row && (keys & 0x3000))
                adjust_setting(selected, (keys & 0x1000) ? -1 : 1);
            if (selected >= axis_begin && selected < gain_row)
            {
                if (clear)
                    clear_row(selected);
                if (confirm)
                    start_capture(selected);
            }
            if (confirm && selected == save_row)
            {
                if (apply_save(false))
                    return true;
            }
            if (confirm && selected == exit_row)
                return true;
        }

        hover_row = -1;
        if (capture < 0 && mouse_x >= list_x && mouse_x <= list_x + list_w &&
            mouse_y >= list_y && mouse_y < list_y + visible_rows * row_h)
        {
            const unsigned r = scroll + unsigned((mouse_y - list_y) / row_h);
            if (r <= exit_row)
                hover_row = int(r);
        }

        // Render UI
        set_color(renderer, 0x0e131b);
        SDL_RenderClear(renderer);

        // Header
        fill_rect(renderer, {0.f, 0.f, 640.f, 54.f}, 0x141b27);
        fill_rect(renderer, {0.f, 53.f, 640.f, 1.f}, 0x263246);
        draw_text(renderer, "STEERING WHEEL, PEDALS & SHIFTER CALIBRATION", 18.f, 14.f, 0xf2f6ff);
        const auto dev_count = input.wheel().devices().size();
        std::string dev_line = std::to_string(dev_count) +
                               (dev_count == 1 ? " USB input device detected" : " USB input devices detected") +
                               "  |  Click any row to bind, right-click to clear";
        draw_text(renderer, dev_line, 18.f, 33.f, 0x8ea4c2);

        // Scrollable controls list
        fill_rect(renderer, {list_x, list_y, list_w, visible_rows * row_h}, 0x131924);
        stroke_rect(renderer, {list_x, list_y, list_w, visible_rows * row_h}, 0x253042);

        for (unsigned i = 0; i < visible_rows; ++i)
        {
            const unsigned row = scroll + i;
            if (row > exit_row)
                break;
            const SDL_FRect row_rect{list_x + 2.f, list_y + float(i) * row_h + 1.f, list_w - 4.f, row_h - 2.f};
            const bool is_sel = row == selected;
            const bool is_cap = int(row) == capture;
            const bool is_hov = int(row) == hover_row;
            if (is_cap)
            {
                fill_rect(renderer, row_rect, 0x243b55);
                stroke_rect(renderer, row_rect, 0x4fc3f7);
            }
            else if (is_sel)
            {
                fill_rect(renderer, row_rect, 0x1d2738);
                stroke_rect(renderer, row_rect, 0x4a76b8);
            }
            else if (is_hov)
            {
                fill_rect(renderer, row_rect, 0x18202e);
            }

            std::string left, mid, right;
            unsigned mid_color = 0x8fa3bd;
            if (row == 0)
            {
                left = "Wheel input";
                mid = pending.enabled ? "ON" : "OFF";
                mid_color = pending.enabled ? 0x5ee08a : 0x8fa3bd;
                right = "Master switch";
            }
            else if (row == 1)
            {
                left = "Force feedback";
                mid = pending.force_feedback ? "ON" : "OFF";
                mid_color = pending.force_feedback ? 0x5ee08a : 0x8fa3bd;
                right = "Wheel FFB & rumble";
            }
            else if (row < gain_row)
            {
                const bool is_axis = row < button_begin;
                const auto& b = is_axis ? pending.axes[row - axis_begin]
                                        : pending.buttons[row - button_begin];
                left = format_label(is_axis ? wheel_axes[row - axis_begin]
                                            : wheel_buttons[row - button_begin]);
                mid = is_cap ? (is_axis ? (stage ? "MOVE FULL -> ENTER" : "REST/LEFT -> ENTER") : "PRESS CONTROL...")
                             : format_binding(b, is_axis);
                mid_color = is_cap ? 0x4fc3f7 : (b.index >= 0 ? 0x5ee08a : 0x6c7f99);
                if (b.index >= 0)
                {
                    bool connected = false;
                    for (const auto& d : input.wheel().devices())
                        if (d.key == b.device)
                        {
                            right = d.name.substr(0, 26);
                            connected = true;
                            break;
                        }
                    if (!connected)
                        right = "Disconnected";
                }
                else
                    right = is_axis ? "Axis" : (row >= button_begin + 11 && row <= button_begin + 17 ? "H-Shifter" : "Button / Hat");
            }
            else if (row == gain_row)
            {
                left = "Feedback strength";
                mid = "< " + format_percent(pending.feedback_gain, false) + " >";
                mid_color = 0xf2f6ff;
                right = "Left/Right or click";
            }
            else if (row == deadzone_row)
            {
                left = "Steering deadzone";
                mid = "< " + format_percent(pending.deadzone, true) + " >";
                mid_color = 0xf2f6ff;
                right = "Center deadzone";
            }
            else if (row == linearity_row)
            {
                left = "Steering linearity";
                mid = "< " + format_decimal(pending.linearity) + " >";
                mid_color = 0xf2f6ff;
                right = "1.00 = linear";
            }
            else if (row == save_row)
            {
                left = dirty ? "Save and apply *" : "Save and apply";
                mid = "ENTER";
                mid_color = 0x5ee08a;
                right = "Updates live game too";
            }
            else
            {
                left = "Close without saving";
                mid = "ESC";
                mid_color = 0xd98080;
                right = "Discard unsaved edits";
            }

            const float ty = row_rect.y + 8.f;
            draw_text(renderer, (is_sel ? "> " : "  ") + left, row_rect.x + 6.f, ty,
                      is_sel ? 0xffe07d : 0xe4ecfa);
            draw_text(renderer, mid, row_rect.x + 218.f, ty, mid_color);
            draw_text(renderer, right, row_rect.x + 392.f, ty, 0x7e93b0);
        }

        // Scrollbar indicator
        const float track_h = visible_rows * row_h - 4.f;
        const float thumb_h = std::max(18.f, track_h * float(visible_rows) / float(exit_row + 1));
        const float thumb_y = list_y + 2.f +
                              (track_h - thumb_h) * float(scroll) / float(std::max(1u, exit_row + 1 - visible_rows));
        fill_rect(renderer, {list_x + list_w - 5.f, thumb_y, 3.f, thumb_h}, 0x4a76b8);

        // Status banner
        const SDL_FRect status_box{18.f, 334.f, 604.f, 24.f};
        fill_rect(renderer, status_box, capture >= 0 ? 0x1a3048 : 0x151c28);
        stroke_rect(renderer, status_box, capture >= 0 ? 0x4fc3f7 : 0x263246);
        draw_text(renderer,
                  status.empty() ? "Select a control to calibrate. Arrows/Enter or mouse supported." : status,
                  26.f, 342.f, capture >= 0 ? 0x7be0ff : 0x9ec5e8);

        // Live preview card (evaluates `pending` directly so newly bound controls move live!)
        const SDL_FRect live_box{18.f, 366.f, 604.f, 70.f};
        fill_rect(renderer, live_box, 0x131924);
        stroke_rect(renderer, live_box, 0x253042);
        const auto live = input.wheel().state_for(pending, true);

        const auto draw_bar = [&](const char* name, float x, float y, float w, float value, bool centered, bool active, unsigned color)
        {
            draw_text(renderer, name, x, y, active ? 0xdbe6f8 : 0x62738a);
            const SDL_FRect bg{x, y + 12.f, w, 12.f};
            fill_rect(renderer, bg, 0x0c1017);
            stroke_rect(renderer, bg, 0x2a364a);
            if (centered)
            {
                const float mid_x = bg.x + bg.w * 0.5f;
                fill_rect(renderer, {mid_x, bg.y + 1.f, 1.f, bg.h - 2.f}, 0x4b5d78);
                const float span = std::clamp(value, -1.f, 1.f) * (bg.w * 0.5f - 2.f);
                if (span >= 0)
                    fill_rect(renderer, {mid_x, bg.y + 2.f, span, bg.h - 4.f}, color);
                else
                    fill_rect(renderer, {mid_x + span, bg.y + 2.f, -span, bg.h - 4.f}, color);
            }
            else
            {
                const float fill_w = std::clamp(value, 0.f, 1.f) * (bg.w - 4.f);
                if (fill_w > 0.f)
                    fill_rect(renderer, {bg.x + 2.f, bg.y + 2.f, fill_w, bg.h - 4.f}, color);
            }
            char pct[16];
            std::snprintf(pct, sizeof(pct), "%d%%", int(std::lround(value * 100.f)));
            draw_text(renderer, pct, x + w - float(std::strlen(pct)) * 8.f, y, active ? 0x9ec5e8 : 0x56667c);
        };

        draw_bar("STEER", 28.f, 374.f, 146.f, live.axes[0], true, live.present[0], 0x4fc3f7);
        draw_bar("THROTTLE", 184.f, 374.f, 102.f, live.axes[1], false, live.present[1], 0x5ee08a);
        draw_bar("BRAKE", 296.f, 374.f, 102.f, live.axes[2], false, live.present[2], 0xf26b6b);
        draw_bar("CLUTCH", 408.f, 374.f, 96.f, live.axes[3], false, live.present[3], 0xf5b856);
        draw_bar("H-BRAKE", 514.f, 374.f, 98.f, live.present[4] ? live.axes[4] : (live.handbrake_button ? 1.f : 0.f),
                 false, live.present[4] || live.handbrake_button_bound, 0xd884ff);

        // Live gear & paddle indicators on row 2 of live card
        std::string gear_str = live.gear == -2 ? "Sequential / Auto"
                               : live.gear == -1 ? "H-Shifter: R"
                               : live.gear == 0  ? "H-Shifter: N"
                                                 : "H-Shifter: " + std::to_string(live.gear);
        draw_text(renderer, gear_str, 28.f, 412.f, live.gear != -2 ? 0xffe07d : 0x7e93b0);
        draw_text(renderer, std::string("Shift+: ") + (live.shift_up ? "ON" : "--"), 230.f, 412.f,
                  live.shift_up ? 0x5ee08a : 0x6c7f99);
        draw_text(renderer, std::string("Shift-: ") + (live.shift_down ? "ON" : "--"), 336.f, 412.f,
                  live.shift_down ? 0x5ee08a : 0x6c7f99);
        draw_text(renderer, std::string("Buttons bitmask: ") + (live.bits ? "ACTIVE" : "idle"), 446.f, 412.f,
                  live.bits ? 0x4fc3f7 : 0x6c7f99);

        // Bottom action buttons
        const auto draw_button = [&](const SDL_FRect& rect, const std::string& label, unsigned fill, unsigned border, unsigned fg)
        {
            const bool hov = hit(rect, mouse_x, mouse_y);
            fill_rect(renderer, rect, hov ? fill + 0x0b0e14 : fill);
            stroke_rect(renderer, rect, hov ? 0x7be0ff : border);
            draw_centered(renderer, label, rect, fg);
        };

        if (capture >= 0)
        {
            if (capture < int(button_begin))
                draw_button(btn_primary, stage ? "Record Full (Enter)" : "Record Rest (Enter)", 0x1e4068, 0x4fc3f7, 0xffffff);
            draw_button(btn_secondary, "Cancel (Esc)", 0x322026, 0x8f4752, 0xffc4c4);
        }
        else
        {
            if (selected >= axis_begin && selected < gain_row)
            {
                draw_button(btn_primary, "Bind Selected", 0x1d3554, 0x4a76b8, 0xe8f2ff);
                draw_button(btn_secondary, "Clear (Del)", 0x2a2026, 0x6e444d, 0xf2c6c6);
            }
            draw_button(btn_save, dirty ? "Save & Apply *" : "Save & Apply", 0x1a3d2b, 0x43a86b, 0xd8ffea);
            draw_button(btn_close, "Close", 0x1c2230, 0x3b4860, 0xd8e2f0);
        }

        if (!SDL_RenderPresent(renderer))
            throw std::runtime_error(SDL_GetError());
        const auto end = SDL_GetTicksNS();
        if (end < start + 16666667) SDL_DelayNS(start + 16666667 - end);
    }
}
} // namespace sgt::host
