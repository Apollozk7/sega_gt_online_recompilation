#pragma once
#include <SDL3/SDL.h>
#include <string>

namespace sgt::host
{
bool original_font_asset(unsigned id);
float modern_text_width(SDL_Renderer*, const std::u16string&, float size);
void modern_text(SDL_Renderer*, const std::u16string&, float x, float y, float size,
                 unsigned color = 0xe9f1fa, float alpha = 1, float anchor = 320);
SDL_FPoint modern_paragraph_size(SDL_Renderer*, const std::u16string&, float width, float size);
void modern_paragraph(SDL_Renderer*, const std::u16string&, float x, float y, float width,
                      float size, unsigned color, float alpha, float anchor = 320);
void modern_panel(SDL_Renderer*, SDL_FRect, bool selected = false, float alpha = 1,
                  float anchor = 320);
} // namespace sgt::host
