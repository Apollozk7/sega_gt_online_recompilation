#pragma once
#include <SDL3/SDL.h>
#include <string>

namespace sgt::host
{
enum class PromptStyle
{
    keyboard,
    playstation,
    xbox
};
inline PromptStyle active_prompt_style = PromptStyle::keyboard;

// Compact in-memory icon markers used by existing feature hints, never written to files.
inline unsigned controller_icon_bit(char16_t c)
{
    constexpr unsigned bits[]{1, 2, 8, 16, 32, 4, 256, 512, 1024, 2048, 4096, 8192};
    return c >= 17 && c <= 28 ? bits[c - 17] : 0;
}

void draw_controller_icon(SDL_Renderer*, SDL_FRect, unsigned bit, float alpha, float anchor);
unsigned controller_art_bit(unsigned id);
bool replace_controller_art(SDL_Renderer*, SDL_Texture*, const SDL_FRect*, double angle,
                            float anchor);
} // namespace sgt::host
