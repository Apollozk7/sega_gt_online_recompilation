#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>

namespace sgt::host
{
struct CortaoParams
{
    std::array<float, 4> projection{};  // fx, fy, ox, oy
    std::array<float, 4> cam_right{};
    std::array<float, 4> cam_up{};
    std::array<float, 4> cam_forward{};
    std::array<float, 4> old_right{};
    std::array<float, 4> old_up{};
    std::array<float, 4> old_forward{};
    std::array<float, 16> view_to_prev_clip{};
    std::array<float, 4> jitter{};      // cur_jx, cur_jy, old_jx, old_jy
    float radius = 1.5f;
    float vel_z_scale = 1.f;
    float prev_proj_m11 = 1.f;
    float prev_vp_ndc_x = 0.f;
    float prev_vp_ndc_y = 0.f;
    uint32_t frame_index = 0;
    bool bent_normals = true;
    bool reset_history = true;
    bool camera_static = false;
    bool has_scene_velocity = false;
};

class Cortao
{
public:
    using PassCheckpoint = std::function<SDL_GPUCommandBuffer*(const char*)>;

    Cortao(SDL_GPUDevice* device, unsigned width, unsigned height);
    ~Cortao();

    static constexpr unsigned prewarm_pipeline_count = 5;
    static void prewarm_pipeline(SDL_GPUDevice* device, unsigned index);
    static void release_cached_pipelines(SDL_GPUDevice* device);

    unsigned width() const;
    unsigned height() const;
    void reset();

    // Runs Spartan CORTAO (prepass -> 16-sample LUT main pass -> plane-aware temporal -> 2-pass a-trous denoise).
    // Returns R16G16B16A16_FLOAT texture: .x = visibility (with Spartan g_ao_power applied), .yzw = view-space bent normal.
    SDL_GPUTexture* render(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* geometry,
                           SDL_GPUTexture* old_geometry, SDL_GPUTexture* velocity,
                           const CortaoParams& params, const PassCheckpoint& checkpoint = {});

    SDL_GPUTexture* output() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace sgt::host
