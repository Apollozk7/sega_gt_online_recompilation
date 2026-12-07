#pragma once
#include "cpu.h"
#include <cstdint>

struct SDL_Renderer;
struct XboxQolOverlay;

namespace sgt::host
{

enum class FactoryFinish : uint8_t
{
    solid = 0,
    vintage_solid = 1,
    metallic = 2,
    pearl = 3,
    deep_metallic = 4,
    raw_metal = 5,
    race_gloss = 6,
};

struct FactoryPaintSpec
{
    const char* name = "";
    uint8_t r = 255;
    uint8_t g = 255;
    uint8_t b = 255;
    FactoryFinish finish = FactoryFinish::solid;
};

struct FactoryPaintPbr
{
    bool valid = false;
    float roughness = 0.35f;
    float metallic = 0.0f;
    float clear_coat = 1.0f;
    float clear_coat_roughness = 0.10f;
};

const char* factory_finish_label(FactoryFinish finish);
FactoryPaintPbr factory_pbr_for_finish(FactoryFinish finish);

// Lookup global Xbox paint ID (0..812) for (model_id, color_idx) from Xbox tables (0x40c648 / 0x40c388).
uint16_t factory_paint_pid_for_car(const Cpu& cpu, uint16_t model_id, uint8_t color_idx);
const FactoryPaintSpec* factory_paint_for_pid(uint16_t pid);
const FactoryPaintSpec* factory_paint_for_car(const Cpu& cpu, uint16_t model_id, uint8_t color_idx);

// Sync the 813-entry Xbox paint table at 0x406388 in guest RAM.
// When enhanced == true (default), writes real OEM manufacturer colors and finish lighting.
// When enhanced == false (e.g. Ctrl+G off), restores the exact original Xbox paint table.
void sync_xbox_factory_paints(Cpu& cpu, bool enhanced);

// Observer hooked at 0x000408c0 (car body material paint applicator) to record per-model active paint IDs
// and smooth Car Shop color crossfade weights.
void observe_factory_paint_apply(const Cpu& cpu);

// Resolve per-paint PBR parameters for the active car body draw in xbox_draw.cpp.
FactoryPaintPbr resolve_factory_paint_pbr(const Cpu& cpu, uint32_t scene_id, uint32_t owner_slot, uint32_t mesh_model);

// Draw the Car Shop OEM paint name & finish pill beside the active color swatch.
void draw_shop_paint_overlay(SDL_Renderer* renderer, const XboxQolOverlay& ov, uint8_t ov_alpha);

} // namespace sgt::host
