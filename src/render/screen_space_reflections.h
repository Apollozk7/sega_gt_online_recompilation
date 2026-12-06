#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <functional>
#include <memory>

namespace sgt::host
{
// Camera constants shared verbatim with ssr_common.hlsli.
struct ReflectionCamera
{
    std::array<float, 4> projection{}, eye{}, right{}, up{}, forward{};
    std::array<float, 2> jitter_uv{};
    float motion_z_scale = 1.f;
    bool camera_static = false;
};

class ScreenSpaceReflections
{
public:
    using PassCheckpoint = std::function<SDL_GPUCommandBuffer*(const char*)>;
    ScreenSpaceReflections(SDL_GPUDevice*, unsigned width, unsigned height, bool own_output = true,
                           SDL_GPUTextureFormat output_format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    ~ScreenSpaceReflections();
    static constexpr unsigned prewarm_pipeline_count = 6;
    static void prewarm_pipeline(SDL_GPUDevice* device, unsigned index,
                                 SDL_GPUTextureFormat output_format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    static void release_cached_pipelines(SDL_GPUDevice* device);
    void reset();
    // Output remains at the scene's internal resolution, before DLSS/FXAA and UI.
    SDL_GPUTexture* render(SDL_GPUCommandBuffer*, SDL_GPUTexture* color, SDL_GPUTexture* depth,
                           SDL_GPUTexture* normals, SDL_GPUTexture* velocity,
                           SDL_GPUTexture* material, SDL_GPUTexture* baseline,
                           const ReflectionCamera&, const PassCheckpoint& checkpoint = {},
                           unsigned out_width = 0, unsigned out_height = 0,
                           SDL_GPUTexture* external_output = nullptr,
                           SDL_GPUTextureFormat external_output_format = SDL_GPU_TEXTUREFORMAT_INVALID,
                           SDL_GPUTexture* prev_normals = nullptr,
                           SDL_GPUTexture* prev_material = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace sgt::host
