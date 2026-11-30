#pragma once
#include "input/game_input.h"
#include <array>
#include <cstdint>

namespace sgt::host
{
inline bool poll_menu_events(GameInput& input, std::array<std::uint32_t, 4>& edges,
                             bool* activity = nullptr)
{
    SDL_Event event;
    while (SDL_PollEvent(&event))
    {
        if (activity &&
            (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP ||
             event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_WHEEL ||
             (event.type == SDL_EVENT_MOUSE_MOTION &&
              (event.motion.xrel != 0 || event.motion.yrel != 0)) ||
             event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
             event.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN ||
             event.type == SDL_EVENT_JOYSTICK_HAT_MOTION ||
             event.type == SDL_EVENT_WINDOW_FOCUS_GAINED))
            *activity = true;
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED ||
            (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE))
            return false;
        input.event(event, edges);
    }
    input.refresh_wheel(edges);
    return true;
}

class DirectionRepeat
{
    unsigned ticks_ = 0;
    unsigned delay_, interval_;
    std::uint32_t held_ = 0;

public:
    explicit DirectionRepeat(unsigned delay = 24, unsigned interval = 6)
        : delay_(delay), interval_(interval)
    {
    }

    std::uint32_t tick(std::uint32_t held)
    {
        std::uint32_t repeated = 0;
        if (held && held == held_)
        {
            if (++ticks_ >= delay_ && (ticks_ - delay_) % interval_ == 0)
                repeated = held;
        }
        else
            ticks_ = 0;
        held_ = held;
        return repeated;
    }

    void reset()
    {
        ticks_ = 0;
        held_ = 0;
    }
};
} // namespace sgt::host
