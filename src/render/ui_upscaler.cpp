#include "render/ui_upscaler.h"
#include "app/package_paths.h"
#include "render/xbox_shaders.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

namespace sgt::host
{
namespace
{
constexpr uint32_t k_weights_bytes = 1244000u;
constexpr uint32_t k_body_layers = 16u;
constexpr uint32_t k_idle_release_frames = 120u;

struct PrepPushParams
{
    uint32_t src_width;
    uint32_t src_height;
    uint32_t pad_x0;
    uint32_t pad_y0;
    uint32_t pad_width;
    uint32_t pad_height;
    uint32_t has_alpha;
    uint32_t pad0;
};

struct ConvPushParams
{
    uint32_t width;
    uint32_t height;
    uint32_t arg0;
    uint32_t arg1;
};

struct OutPushParams
{
    uint32_t pad_width;
    uint32_t pad_height;
    uint32_t out_off_x;
    uint32_t out_off_y;
    uint32_t tile_w;
    uint32_t tile_h;
    uint32_t dst_x0;
    uint32_t dst_y0;
    uint32_t has_alpha;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};
} // namespace

UiUpscaler::~UiUpscaler()
{
    destroy();
}

void UiUpscaler::init(SDL_GPUDevice* device)
{
    device_ = device;
}

void UiUpscaler::release_scratch()
{
    if (!device_)
    {
        return;
    }
    if (prep_buffer_)
    {
        SDL_ReleaseGPUBuffer(device_, prep_buffer_);
        prep_buffer_ = nullptr;
    }
    if (feat_a_)
    {
        SDL_ReleaseGPUBuffer(device_, feat_a_);
        feat_a_ = nullptr;
    }
    if (feat_b_)
    {
        SDL_ReleaseGPUBuffer(device_, feat_b_);
        feat_b_ = nullptr;
    }
}

void UiUpscaler::tick_frame()
{
    if (!prep_buffer_ && !feat_a_ && !feat_b_)
    {
        return;
    }
    if (++idle_frames_ >= k_idle_release_frames)
    {
        release_scratch();
        idle_frames_ = 0;
    }
}

void UiUpscaler::destroy()
{
    if (!device_)
    {
        return;
    }
    if (prep_pipeline_)
    {
        SDL_ReleaseGPUComputePipeline(device_, prep_pipeline_);
        prep_pipeline_ = nullptr;
    }
    if (in_pipeline_)
    {
        SDL_ReleaseGPUComputePipeline(device_, in_pipeline_);
        in_pipeline_ = nullptr;
    }
    if (conv_pipeline_)
    {
        SDL_ReleaseGPUComputePipeline(device_, conv_pipeline_);
        conv_pipeline_ = nullptr;
    }
    if (out_pipeline_)
    {
        SDL_ReleaseGPUComputePipeline(device_, out_pipeline_);
        out_pipeline_ = nullptr;
    }
    if (point_sampler_)
    {
        SDL_ReleaseGPUSampler(device_, point_sampler_);
        point_sampler_ = nullptr;
    }
    if (weights_buffer_)
    {
        SDL_ReleaseGPUBuffer(device_, weights_buffer_);
        weights_buffer_ = nullptr;
    }
    release_scratch();
    idle_frames_ = 0;
    initialized_ = false;
    failed_ = false;
    device_ = nullptr;
}

bool UiUpscaler::eligible(uint32_t width, uint32_t height)
{
    if (width < 8u || height < 8u)
    {
        return false;
    }
    if (width < 16u && height < 16u)
    {
        return false;
    }
    if (width > max_source_extent || height > max_source_extent)
    {
        return false;
    }
    return uint64_t(width) * uint64_t(height) <= max_source_pixels;
}

bool UiUpscaler::ensure_scratch()
{
    if (prep_buffer_ && feat_a_ && feat_b_)
    {
        return true;
    }
    // Tile-sized scratch (144x144 = 20,736 pixels -> ~5.4 MB total vs 86 MB full-frame),
    // keeping feat_a/feat_b L2-cache-resident across all 16 body convolutions and freeing
    // automatically during idle racing.
    const uint32_t cap = max_tile_pixels;
    const auto make_rw = [&](uint32_t bytes) -> SDL_GPUBuffer*
    {
        SDL_GPUBufferCreateInfo desc{};
        desc.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
        desc.size = bytes;
        return SDL_CreateGPUBuffer(device_, &desc);
    };

    prep_buffer_ = make_rw(cap * 8u);
    feat_a_ = make_rw(cap * 128u);
    feat_b_ = make_rw(cap * 128u);
    if (!prep_buffer_ || !feat_a_ || !feat_b_)
    {
        SDL_Log("HD UI upscaler: failed to allocate GPU tile scratch buffers: %s", SDL_GetError());
        release_scratch();
        failed_ = true;
        return false;
    }
    return true;
}

bool UiUpscaler::ensure_ready(SDL_GPUCommandBuffer* cmd)
{
    if (failed_)
    {
        return false;
    }
    if (initialized_)
    {
        return true;
    }
    if (!device_ || !cmd)
    {
        return false;
    }

    try
    {
        const auto weights_path = cache_directory() / "assets/ui_sr_4x_compact_pretrain.bin";
        std::ifstream file(weights_path, std::ios::binary);
        std::vector<uint8_t> weights_data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (weights_data.size() != k_weights_bytes)
        {
            SDL_Log("HD UI upscaler: missing or invalid weights %s (got %zu bytes, expected %u)",
                    weights_path.u8string().c_str(), weights_data.size(), k_weights_bytes);
            failed_ = true;
            return false;
        }

        SDL_GPUBufferCreateInfo wdesc{};
        wdesc.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
        wdesc.size = k_weights_bytes;
        weights_buffer_ = SDL_CreateGPUBuffer(device_, &wdesc);
        if (!weights_buffer_)
        {
            SDL_Log("HD UI upscaler: failed to create weights buffer: %s", SDL_GetError());
            failed_ = true;
            return false;
        }

        SDL_GPUTransferBufferCreateInfo tdesc{};
        tdesc.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tdesc.size = k_weights_bytes;
        SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device_, &tdesc);
        if (!transfer)
        {
            SDL_Log("HD UI upscaler: failed to create weight upload buffer: %s", SDL_GetError());
            failed_ = true;
            return false;
        }

        void* mapped = SDL_MapGPUTransferBuffer(device_, transfer, false);
        if (!mapped)
        {
            SDL_ReleaseGPUTransferBuffer(device_, transfer);
            failed_ = true;
            return false;
        }
        std::memcpy(mapped, weights_data.data(), k_weights_bytes);
        SDL_UnmapGPUTransferBuffer(device_, transfer);

        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
        if (!copy)
        {
            SDL_ReleaseGPUTransferBuffer(device_, transfer);
            failed_ = true;
            return false;
        }
        SDL_GPUTransferBufferLocation from{transfer, 0};
        SDL_GPUBufferRegion to{weights_buffer_, 0, k_weights_bytes};
        SDL_UploadToGPUBuffer(copy, &from, &to, false);
        SDL_EndGPUCopyPass(copy);
        SDL_ReleaseGPUTransferBuffer(device_, transfer);

        SDL_GPUSamplerCreateInfo sdesc{};
        sdesc.min_filter = SDL_GPU_FILTER_NEAREST;
        sdesc.mag_filter = SDL_GPU_FILTER_NEAREST;
        sdesc.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        sdesc.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        sdesc.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        sdesc.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        point_sampler_ = SDL_CreateGPUSampler(device_, &sdesc);
        if (!point_sampler_)
        {
            failed_ = true;
            return false;
        }

        SDL_GPUComputePipelineCreateInfo pinfo{};
        pinfo.threadcount_x = 8;
        pinfo.threadcount_y = 8;
        pinfo.threadcount_z = 1;
        pinfo.num_uniform_buffers = 1;

        pinfo.num_samplers = 1;
        pinfo.num_readonly_storage_buffers = 0;
        pinfo.num_readwrite_storage_buffers = 1;
        pinfo.num_readwrite_storage_textures = 0;
        prep_pipeline_ = sgt::render::load_compute(device_, "ui_sr_prep", pinfo);

        pinfo.num_samplers = 0;
        pinfo.num_readonly_storage_buffers = 2;
        pinfo.num_readwrite_storage_buffers = 1;
        pinfo.num_readwrite_storage_textures = 0;
        in_pipeline_ = sgt::render::load_compute(device_, "ui_sr_in", pinfo);
        conv_pipeline_ = sgt::render::load_compute(device_, "ui_sr_conv", pinfo);

        pinfo.num_samplers = 0;
        pinfo.num_readonly_storage_buffers = 3;
        pinfo.num_readwrite_storage_buffers = 0;
        pinfo.num_readwrite_storage_textures = 1;
        out_pipeline_ = sgt::render::load_compute(device_, "ui_sr_out", pinfo);

        initialized_ = true;
        return true;
    }
    catch (const std::exception& error)
    {
        SDL_Log("HD UI upscaler initialization failed: %s", error.what());
        failed_ = true;
        return false;
    }
}

void UiUpscaler::run_network(SDL_GPUCommandBuffer* cmd, uint32_t width, uint32_t height)
{
    // Both ui_sr_in and ui_sr_conv use 2x1 register blocking (16x8 pixels per 8x8 group).
    const uint32_t gx = (width + 15u) / 16u;
    const uint32_t gy = (height + 7u) / 8u;

    // Layer 0: prep_buffer_ (RGB) -> feat_a_
    {
        SDL_GPUStorageBufferReadWriteBinding rw{feat_a_, false};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &rw, 1);
        if (!pass)
        {
            return;
        }
        SDL_BindGPUComputePipeline(pass, in_pipeline_);
        SDL_GPUBuffer* ro[2]{prep_buffer_, weights_buffer_};
        SDL_BindGPUComputeStorageBuffers(pass, 0, ro, 2);
        const ConvPushParams params{width, height, 0u, 0u};
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, gx, gy, 1);
        SDL_EndGPUComputePass(pass);
    }

    // Body layers 0..15: ping-pong feat_a_ <-> feat_b_ (even count ends in feat_a_)
    for (uint32_t layer = 0u; layer < k_body_layers; ++layer)
    {
        SDL_GPUBuffer* src = (layer & 1u) ? feat_b_ : feat_a_;
        SDL_GPUBuffer* dst = (layer & 1u) ? feat_a_ : feat_b_;
        SDL_GPUStorageBufferReadWriteBinding rw{dst, false};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &rw, 1);
        if (!pass)
        {
            return;
        }
        SDL_BindGPUComputePipeline(pass, conv_pipeline_);
        SDL_GPUBuffer* ro[2]{src, weights_buffer_};
        SDL_BindGPUComputeStorageBuffers(pass, 0, ro, 2);
        const ConvPushParams params{width, height, layer, 0u};
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, gx, gy, 1);
        SDL_EndGPUComputePass(pass);
    }
}

SDL_GPUTexture* UiUpscaler::upscale(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* source,
                                    uint32_t width, uint32_t height, bool has_alpha)
{
    if (!cmd || !source || !eligible(width, height))
    {
        return nullptr;
    }
    if (!ensure_ready(cmd) || !ensure_scratch())
    {
        return nullptr;
    }
    idle_frames_ = 0;

    const uint32_t out_w = width * scale_factor;
    const uint32_t out_h = height * scale_factor;

    SDL_GPUTextureCreateInfo desc{};
    desc.type = SDL_GPU_TEXTURETYPE_2D;
    desc.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE |
                 SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    desc.width = out_w;
    desc.height = out_h;
    desc.layer_count_or_depth = 1u;
    desc.num_levels = 3u; // 4x, 2x, 1x mip chain
    SDL_GPUTexture* dst = SDL_CreateGPUTexture(device_, &desc);
    if (!dst)
    {
        SDL_Log("HD UI upscaler: failed to create %ux%u texture: %s", out_w, out_h, SDL_GetError());
        return nullptr;
    }

    for (uint32_t ty = 0u; ty < height; ty += tile_size)
    {
        const uint32_t th = (std::min)(tile_size, height - ty);
        const uint32_t pad_y0 = ty >= tile_halo ? (ty - tile_halo) : 0u;
        const uint32_t pad_y1 = (std::min)(height, ty + th + tile_halo);
        const uint32_t pad_h = pad_y1 - pad_y0;
        const uint32_t out_off_y = ty - pad_y0;

        for (uint32_t tx = 0u; tx < width; tx += tile_size)
        {
            const uint32_t tw = (std::min)(tile_size, width - tx);
            const uint32_t pad_x0 = tx >= tile_halo ? (tx - tile_halo) : 0u;
            const uint32_t pad_x1 = (std::min)(width, tx + tw + tile_halo);
            const uint32_t pad_w = pad_x1 - pad_x0;
            const uint32_t out_off_x = tx - pad_x0;

            // Pass 0: Hardware-decode tile + alpha-aware color bleed into prep_buffer_.
            {
                SDL_GPUStorageBufferReadWriteBinding rw{prep_buffer_, false};
                SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &rw, 1);
                if (!pass)
                {
                    SDL_ReleaseGPUTexture(device_, dst);
                    return nullptr;
                }
                SDL_BindGPUComputePipeline(pass, prep_pipeline_);
                SDL_GPUTextureSamplerBinding sampler{source, point_sampler_};
                SDL_BindGPUComputeSamplers(pass, 0, &sampler, 1);
                const PrepPushParams params{width, height, pad_x0, pad_y0, pad_w, pad_h, has_alpha ? 1u : 0u, 0u};
                SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
                SDL_DispatchGPUCompute(pass, (pad_w + 7u) / 8u, (pad_h + 7u) / 8u, 1);
                SDL_EndGPUComputePass(pass);
            }

            // Passes 1..17: 2x1 register-blocked RGB CNN on L2-cache-resident tile buffers.
            run_network(cmd, pad_w, pad_h);

            // Pass 18: 4x RGB PixelShuffle + single-pass clamped Catmull-Rom 4x alpha into dst.
            {
                SDL_GPUStorageTextureReadWriteBinding rw{};
                rw.texture = dst;
                rw.mip_level = 0u;
                rw.layer = 0u;
                rw.cycle = false;
                SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &rw, 1, nullptr, 0);
                if (!pass)
                {
                    SDL_ReleaseGPUTexture(device_, dst);
                    return nullptr;
                }
                SDL_BindGPUComputePipeline(pass, out_pipeline_);
                SDL_GPUBuffer* ro[3]{feat_a_, weights_buffer_, prep_buffer_};
                SDL_BindGPUComputeStorageBuffers(pass, 0, ro, 3);
                const OutPushParams params{pad_w, pad_h, out_off_x, out_off_y, tw, th, tx, ty, has_alpha ? 1u : 0u, 0u, 0u, 0u};
                SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
                SDL_DispatchGPUCompute(pass, (tw + 7u) / 8u, (th + 7u) / 8u, 1);
                SDL_EndGPUComputePass(pass);
            }
        }
    }

    SDL_GenerateMipmapsForGPUTexture(cmd, dst);
    return dst;
}
} // namespace sgt::host
