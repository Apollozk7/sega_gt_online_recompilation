#pragma once

#include <SDL3/SDL.h>
#include <cstdint>

namespace sgt::host
{
// Native GPU compute upscaler for Xbox UI bitmap textures using the
// 4x-Compact-Pretrain model (SRVGGNetCompact, 4x, 64 channels, 16 body convs,
// pure pixel/PSNR loss, zero GAN). Runs tiled directly on SDL_GPU (Direct3D 12
// and Vulkan) with L2-cache-resident scratch buffers (5.4 MB active, 0 MB idle),
// 2x1 register-blocked convolutions, and single-pass clamped Catmull-Rom 4x alpha.
class UiUpscaler
{
public:
    static constexpr uint32_t max_source_pixels = 640u * 480u;
    static constexpr uint32_t max_source_extent = 1024u;
    static constexpr uint32_t scale_factor = 4u;
    static constexpr uint32_t tile_size = 128u;
    static constexpr uint32_t tile_halo = 8u;
    static constexpr uint32_t max_tile_dim = tile_size + tile_halo * 2u;
    static constexpr uint32_t max_tile_pixels = max_tile_dim * max_tile_dim;

    UiUpscaler() = default;
    ~UiUpscaler();

    UiUpscaler(const UiUpscaler&) = delete;
    UiUpscaler& operator=(const UiUpscaler&) = delete;

    void init(SDL_GPUDevice* device);
    void destroy();
    void tick_frame();

    bool available() const
    {
        return device_ != nullptr && !failed_;
    }

    static bool eligible(uint32_t width, uint32_t height);

    // Dispatches tiled compute passes on `cmd` to produce a 4x RGBA8 texture with generated mipmaps.
    // Returns nullptr if ineligible, unavailable, or allocation fails.
    SDL_GPUTexture* upscale(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* source,
                            uint32_t width, uint32_t height, bool has_alpha);

private:
    bool ensure_ready(SDL_GPUCommandBuffer* cmd);
    bool ensure_scratch();
    void release_scratch();
    void run_network(SDL_GPUCommandBuffer* cmd, uint32_t width, uint32_t height);

    SDL_GPUDevice* device_ = nullptr;
    bool initialized_ = false;
    bool failed_ = false;

    SDL_GPUComputePipeline* prep_pipeline_ = nullptr;
    SDL_GPUComputePipeline* in_pipeline_ = nullptr;
    SDL_GPUComputePipeline* conv_pipeline_ = nullptr;
    SDL_GPUComputePipeline* out_pipeline_ = nullptr;

    SDL_GPUSampler* point_sampler_ = nullptr;
    SDL_GPUBuffer* weights_buffer_ = nullptr;

    SDL_GPUBuffer* prep_buffer_ = nullptr;
    SDL_GPUBuffer* feat_a_ = nullptr;
    SDL_GPUBuffer* feat_b_ = nullptr;
    uint32_t idle_frames_ = 0;
};
} // namespace sgt::host
