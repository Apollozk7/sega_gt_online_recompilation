#pragma once

#include <cstdint>
#include <iosfwd>
#include <vector>

struct Cpu;
class XboxGraphics;
class XboxVirtualMemory;

namespace sgt::greek
{
inline constexpr unsigned console_language_id = 7;

void set_enabled(bool enabled);
bool enabled();

// Injects translated Greek UTF-16LE strings into the English message pointer table (0x45b6a8).
void install_messages(Cpu& cpu, XboxVirtualMemory& memory, std::ostream& log);

// Native replacement for XPR0 font setup (0x00178f60).
// Preserves exact original behaviour when Greek is disabled, and supplies cached
// DirectWrite-built Greek XPR0 atlases (plus 4x HD BGRA atlases) when Greek is active.
uint32_t init_font_hook(Cpu& cpu, XboxGraphics* graphics, std::ostream& log);

// Resets per-session cached guest font allocations (called when starting a new Xbox run).
void reset_session_cache();

// Greek and HD English UI text sprite replacement tables and auto-styled 4x DirectWrite rasterizer.
const char16_t* sprite_text(unsigned id);
const std::vector<unsigned>& sprite_ids();
const char16_t* hd_sprite_text(unsigned id);
const std::vector<unsigned>& hd_sprite_ids();
bool rasterize_sprite(const char16_t* text, unsigned src_w, unsigned src_h, const uint32_t* src_bgra,
                      std::vector<uint8_t>& out_bgra, unsigned& out_w, unsigned& out_h);
bool rasterize_text_mask(const char16_t* text, float font_size, bool extra_bold,
                         int& out_w, int& out_h, std::vector<uint8_t>& out_alpha);
} // namespace sgt::greek
