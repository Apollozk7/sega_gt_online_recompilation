#pragma once

#include <SDL3/SDL.h>
#include <cstdint>

namespace sgt::host
{
// Native GPU compute upscaler for Xbox UI bitmap textures using the
// 4x-Compact-Pretrain model (SRVGGNetCompact, 4x, 64 channels, 16 body convs,
// pure pixel/PSNR loss, zero GAN). Runs directly on SDL_GPU (Direct3D 12 and
// Vulkan) with zero CPU readbacks and reconstructs both RGB (with alpha-aware
// border color bleed) and smooth 4x alpha masks.
class UiUpscaler
{
public:
    static constexpr uint32_t max_source_pixels = 640u * 480u;
    static constexpr uint32_t max_source_extent = 1024u;
    static constexpr uint32_t scale_factor = 4u;

    UiUpscaler() = default;
    ~UiUpscaler();

    UiUpscaler(const UiUpscaler&) = delete;
    UiUpscaler& operator=(const UiUpscaler&) = delete;

    void init(SDL_GPUDevice* device);
    void destroy();

    bool available() const
    {
        return device_ != nullptr && !failed_;
    }

    static bool eligible(uint32_t width, uint32_t height);

    // Dispatches compute passes on `cmd` to produce a 4x RGBA8 texture with generated mipmaps.
    // Returns nullptr if ineligible, unavailable, or allocation fails.
    SDL_GPUTexture* upscale(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* source,
                            uint32_t width, uint32_t height, bool has_alpha);

private:
    bool ensure_ready(SDL_GPUCommandBuffer* cmd);
    bool ensure_scratch(uint32_t pixels);
    void run_network(SDL_GPUCommandBuffer* cmd, uint32_t width, uint32_t height, uint32_t channel_mode);

    SDL_GPUDevice* device_ = nullptr;
    bool initialized_ = false;
    bool failed_ = false;

    SDL_GPUComputePipeline* prep_pipeline_ = nullptr;
    SDL_GPUComputePipeline* in_pipeline_ = nullptr;
    SDL_GPUComputePipeline* conv_pipeline_ = nullptr;
    SDL_GPUComputePipeline* alpha_out_pipeline_ = nullptr;
    SDL_GPUComputePipeline* out_pipeline_ = nullptr;

    SDL_GPUSampler* point_sampler_ = nullptr;
    SDL_GPUBuffer* weights_buffer_ = nullptr;

    SDL_GPUBuffer* prep_buffer_ = nullptr;
    SDL_GPUBuffer* feat_a_ = nullptr;
    SDL_GPUBuffer* feat_b_ = nullptr;
    SDL_GPUBuffer* alpha_buffer_ = nullptr;
    uint32_t scratch_pixels_ = 0;
};
} // namespace sgt::host
