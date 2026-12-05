#include "render/cortao.h"

#include "app/package_paths.h"
#include "render/xbox_shaders.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace sgt::host
{
namespace
{
void check(bool ok)
{
    if (!ok)
    {
        throw std::runtime_error(SDL_GetError());
    }
}

std::vector<uint8_t> read_binary(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

struct CachedCortaoPipelines
{
    SDL_GPUComputePipeline* prepass = nullptr;
    SDL_GPUComputePipeline* main_pass = nullptr;
    SDL_GPUComputePipeline* temporal = nullptr;
    SDL_GPUComputePipeline* denoise = nullptr;
    SDL_GPUComputePipeline* denoise_final = nullptr;
};

std::mutex cortao_pipeline_cache_mutex;
std::unordered_map<SDL_GPUDevice*, CachedCortaoPipelines> cortao_pipeline_cache;

SDL_GPUComputePipeline* create_cortao_compute(SDL_GPUDevice* device, const char* name,
                                              unsigned samplers, unsigned storage_textures)
{
    SDL_GPUComputePipelineCreateInfo info{};
    info.num_samplers = samplers;
    info.num_readwrite_storage_textures = storage_textures;
    info.num_uniform_buffers = 1;
    info.threadcount_x = 8;
    info.threadcount_y = 8;
    info.threadcount_z = 1;
    return sgt::render::load_compute(device, name, info);
}

SDL_GPUComputePipeline* ensure_cortao_pipeline(SDL_GPUDevice* device,
                                               SDL_GPUComputePipeline* CachedCortaoPipelines::*slot,
                                               const char* name, unsigned samplers,
                                               unsigned storage_textures)
{
    {
        std::lock_guard<std::mutex> lock(cortao_pipeline_cache_mutex);
        auto it = cortao_pipeline_cache.find(device);
        if (it != cortao_pipeline_cache.end() && it->second.*slot)
        {
            return it->second.*slot;
        }
    }
    auto* created = create_cortao_compute(device, name, samplers, storage_textures);
    std::lock_guard<std::mutex> lock(cortao_pipeline_cache_mutex);
    auto& entry = cortao_pipeline_cache[device];
    if (entry.*slot)
    {
        SDL_ReleaseGPUComputePipeline(device, created);
        return entry.*slot;
    }
    entry.*slot = created;
    return created;
}

uint32_t frame_seed(uint32_t frame)
{
    uint32_t state = frame * 747796405u + 2891336453u;
    uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

void upload_lut_texture(SDL_GPUDevice* device, SDL_GPUTexture* texture,
                        const std::vector<uint8_t>& bytes,
                        uint32_t w, uint32_t h, uint32_t d)
{
    SDL_GPUTransferBufferCreateInfo upload{};
    upload.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    upload.size = uint32_t(bytes.size());
    auto* transfer = SDL_CreateGPUTransferBuffer(device, &upload);
    check(transfer != nullptr);
    void* mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    check(mapped != nullptr);
    SDL_memcpy(mapped, bytes.data(), bytes.size());
    SDL_UnmapGPUTransferBuffer(device, transfer);

    auto* cmd = SDL_AcquireGPUCommandBuffer(device);
    check(cmd != nullptr);
    auto* pass = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureTransferInfo from{};
    from.transfer_buffer = transfer;
    from.pixels_per_row = w;
    from.rows_per_layer = h;
    SDL_GPUTextureRegion to{};
    to.texture = texture;
    to.w = w;
    to.h = h;
    to.d = d;
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    check(SDL_SubmitGPUCommandBuffer(cmd));
    SDL_ReleaseGPUTransferBuffer(device, transfer);
}
} // namespace

struct Cortao::Impl
{
    SDL_GPUDevice* device = nullptr;
    unsigned width = 0;
    unsigned height = 0;
    unsigned packed_mips = 1;
    unsigned history_index = 0;
    bool history_valid = false;

    SDL_GPUComputePipeline* prepass = nullptr;
    SDL_GPUComputePipeline* main_pass = nullptr;
    SDL_GPUComputePipeline* temporal = nullptr;
    SDL_GPUComputePipeline* denoise = nullptr;
    SDL_GPUComputePipeline* denoise_final = nullptr;

    SDL_GPUSampler* point_clamp = nullptr;
    SDL_GPUTexture* packed = nullptr;
    SDL_GPUTexture* packed_dummy = nullptr;
    SDL_GPUTexture* raw = nullptr;
    SDL_GPUTexture* output = nullptr;
    SDL_GPUTexture* history[2]{};
    SDL_GPUTexture* meta[2]{};
    SDL_GPUTexture* occluder_lut = nullptr;
    SDL_GPUTexture* bent_normal_lut = nullptr;
    std::vector<SDL_GPUTexture*> owned_textures;

    SDL_GPUTexture* create_2d(unsigned w, unsigned h, SDL_GPUTextureFormat format,
                              unsigned mips, SDL_GPUTextureUsageFlags usage)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.usage = usage;
        info.width = w;
        info.height = h;
        info.layer_count_or_depth = 1;
        info.num_levels = mips;
        auto* tex = SDL_CreateGPUTexture(device, &info);
        check(tex != nullptr);
        owned_textures.push_back(tex);
        return tex;
    }

    SDL_GPUTexture* create_3d(unsigned w, unsigned h, unsigned d,
                              SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_3D;
        info.format = format;
        info.usage = usage;
        info.width = w;
        info.height = h;
        info.layer_count_or_depth = d;
        info.num_levels = 1;
        auto* tex = SDL_CreateGPUTexture(device, &info);
        check(tex != nullptr);
        owned_textures.push_back(tex);
        return tex;
    }

    ~Impl()
    {
        for (auto* tex : owned_textures)
        {
            SDL_ReleaseGPUTexture(device, tex);
        }
        if (point_clamp)
        {
            SDL_ReleaseGPUSampler(device, point_clamp);
        }
    }
};

Cortao::Cortao(SDL_GPUDevice* device, unsigned width, unsigned height)
    : impl_(std::make_unique<Impl>())
{
    auto& p = *impl_;
    p.device = device;
    p.width = width;
    p.height = height;
    p.packed_mips = (width >= 2u && height >= 2u) ? 2u : 1u;

    const SDL_GPUTextureUsageFlags rw_usage =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    p.packed = p.create_2d(width, height, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, p.packed_mips, rw_usage);
    if (p.packed_mips == 1u)
    {
        p.packed_dummy = p.create_2d(1u, 1u, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 1u, rw_usage);
    }
    p.raw = p.create_2d(width, height, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, rw_usage);
    p.output = p.create_2d(width, height, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, rw_usage);
    for (unsigned i = 0; i < 2u; ++i)
    {
        p.history[i] = p.create_2d(width, height, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, rw_usage);
        p.meta[i] = p.create_2d(width, height, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, rw_usage);
    }

    SDL_GPUSamplerCreateInfo sampler{};
    sampler.min_filter = SDL_GPU_FILTER_NEAREST;
    sampler.mag_filter = SDL_GPU_FILTER_NEAREST;
    sampler.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sampler.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    p.point_clamp = SDL_CreateGPUSampler(device, &sampler);
    check(p.point_clamp != nullptr);

    const auto assets = std::filesystem::u8path(sgt::host::cache_utf8()) / "assets";
    const auto occ_bytes = read_binary(assets / "cortao-occluder-lut.bin");
    if (occ_bytes.size() != 24u * 24u * 16u * 2u)
    {
        throw std::runtime_error("Missing or invalid CORTAO occluder lookup table");
    }
    const auto bent_bytes = read_binary(assets / "cortao-bent-normal-lut.bin");
    if (bent_bytes.size() != 256u * 256u * 2u)
    {
        throw std::runtime_error("Missing or invalid CORTAO bent normal lookup table");
    }

    p.occluder_lut = p.create_3d(24u, 24u, 16u, SDL_GPU_TEXTUREFORMAT_R16_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    upload_lut_texture(device, p.occluder_lut, occ_bytes, 24u, 24u, 16u);

    p.bent_normal_lut = p.create_2d(256u, 256u, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM, 1u, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    upload_lut_texture(device, p.bent_normal_lut, bent_bytes, 256u, 256u, 1u);

    p.prepass = ensure_cortao_pipeline(device, &CachedCortaoPipelines::prepass, "xbox_cortao_prepass", 1, 2);
    p.main_pass = ensure_cortao_pipeline(device, &CachedCortaoPipelines::main_pass, "xbox_cortao_main", 4, 1);
    p.temporal = ensure_cortao_pipeline(device, &CachedCortaoPipelines::temporal, "xbox_cortao_temporal", 6, 2);
    p.denoise = ensure_cortao_pipeline(device, &CachedCortaoPipelines::denoise, "xbox_cortao_denoise", 3, 1);
    p.denoise_final = ensure_cortao_pipeline(device, &CachedCortaoPipelines::denoise_final, "xbox_cortao_denoise_final", 3, 1);
}

Cortao::~Cortao() = default;

void Cortao::prewarm_pipeline(SDL_GPUDevice* device, unsigned index)
{
    if (!device)
    {
        return;
    }
    switch (index)
    {
    case 0: ensure_cortao_pipeline(device, &CachedCortaoPipelines::prepass, "xbox_cortao_prepass", 1, 2); break;
    case 1: ensure_cortao_pipeline(device, &CachedCortaoPipelines::main_pass, "xbox_cortao_main", 4, 1); break;
    case 2: ensure_cortao_pipeline(device, &CachedCortaoPipelines::temporal, "xbox_cortao_temporal", 6, 2); break;
    case 3: ensure_cortao_pipeline(device, &CachedCortaoPipelines::denoise, "xbox_cortao_denoise", 3, 1); break;
    case 4: ensure_cortao_pipeline(device, &CachedCortaoPipelines::denoise_final, "xbox_cortao_denoise_final", 3, 1); break;
    default: break;
    }
}

void Cortao::release_cached_pipelines(SDL_GPUDevice* device)
{
    CachedCortaoPipelines entry{};
    {
        std::lock_guard<std::mutex> lock(cortao_pipeline_cache_mutex);
        auto it = cortao_pipeline_cache.find(device);
        if (it == cortao_pipeline_cache.end())
        {
            return;
        }
        entry = it->second;
        cortao_pipeline_cache.erase(it);
    }
    for (auto* pipeline : {entry.prepass, entry.main_pass, entry.temporal, entry.denoise, entry.denoise_final})
    {
        if (pipeline)
        {
            SDL_ReleaseGPUComputePipeline(device, pipeline);
        }
    }
}

unsigned Cortao::width() const
{
    return impl_->width;
}

unsigned Cortao::height() const
{
    return impl_->height;
}

void Cortao::reset()
{
    impl_->history_valid = false;
}

SDL_GPUTexture* Cortao::output() const
{
    return impl_->output;
}

SDL_GPUTexture* Cortao::render(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* geometry,
                               SDL_GPUTexture* old_geometry, SDL_GPUTexture* velocity,
                               const CortaoParams& params, const PassCheckpoint& checkpoint)
{
    auto& p = *impl_;
    const uint32_t gx = (p.width + 7u) / 8u;
    const uint32_t gy = (p.height + 7u) / 8u;

    auto mark = [&](const char* label)
    {
        if (checkpoint)
        {
            cmd = checkpoint(label);
        }
    };

    // 1. Prepass: pack linear depth + 10-bit spheremap normal into R32F mip chain.
    {
        SDL_GPUStorageTextureReadWriteBinding outputs[2]{};
        outputs[0].texture = p.packed;
        outputs[0].mip_level = 0;
        outputs[0].cycle = true;
        outputs[1].texture = p.packed_mips > 1u ? p.packed : p.packed_dummy;
        outputs[1].mip_level = p.packed_mips > 1u ? 1u : 0u;
        outputs[1].cycle = false;

        auto* pass = SDL_BeginGPUComputePass(cmd, outputs, 2, nullptr, 0);
        SDL_BindGPUComputePipeline(pass, p.prepass);
        const SDL_GPUTextureSamplerBinding inputs[]{{geometry, p.point_clamp}};
        SDL_BindGPUComputeSamplers(pass, 0, inputs, 1);

        const std::array<uint32_t, 4> uniforms{
            p.width, p.height, frame_seed(params.frame_index), p.packed_mips};
        SDL_PushGPUComputeUniformData(cmd, 0, uniforms.data(), sizeof(uniforms));
        SDL_DispatchGPUCompute(pass, gx, gy, 1);
        SDL_EndGPUComputePass(pass);
        mark("cortao_prepass");
    }

    // 2. Main pass: 32-sample / 16-ray LUT CORTAO -> world-space bent normal offset & visibility.
    {
        SDL_GPUStorageTextureReadWriteBinding out{};
        out.texture = p.raw;
        out.cycle = true;

        auto* pass = SDL_BeginGPUComputePass(cmd, &out, 1, nullptr, 0);
        SDL_BindGPUComputePipeline(pass, p.main_pass);
        const SDL_GPUTextureSamplerBinding inputs[]{
            {geometry, p.point_clamp},
            {p.packed, p.point_clamp},
            {p.bent_normal_lut, p.point_clamp},
            {p.occluder_lut, p.point_clamp},
        };
        SDL_BindGPUComputeSamplers(pass, 0, inputs, 4);

        struct MainUniforms
        {
            std::array<float, 4> projection;
            std::array<float, 4> options;
            std::array<float, 4> cam_right;
            std::array<float, 4> cam_up;
            std::array<float, 4> cam_forward;
        };
        const MainUniforms uniforms{
            params.projection,
            {params.radius, float(params.frame_index & 0xFFFFu), float(p.width), float(p.height)},
            params.cam_right,
            params.cam_up,
            params.cam_forward,
        };
        SDL_PushGPUComputeUniformData(cmd, 0, &uniforms, sizeof(uniforms));
        SDL_DispatchGPUCompute(pass, gx, gy, 1);
        SDL_EndGPUComputePass(pass);
        mark("cortao_main");
    }

    // 3. Temporal accumulation with plane-aware bilateral history fetch, moving-occluder rejection & variance.
    const unsigned read_idx = p.history_index;
    const unsigned write_idx = 1u - p.history_index;
    const bool reset_hist = params.reset_history || !p.history_valid || !old_geometry;
    {
        SDL_GPUStorageTextureReadWriteBinding outputs[2]{};
        outputs[0].texture = p.history[write_idx];
        outputs[0].cycle = true;
        outputs[1].texture = p.meta[write_idx];
        outputs[1].cycle = true;

        auto* pass = SDL_BeginGPUComputePass(cmd, outputs, 2, nullptr, 0);
        SDL_BindGPUComputePipeline(pass, p.temporal);
        const SDL_GPUTextureSamplerBinding inputs[]{
            {p.raw, p.point_clamp},
            {p.history[read_idx], p.point_clamp},
            {p.meta[read_idx], p.point_clamp},
            {geometry, p.point_clamp},
            {old_geometry ? old_geometry : geometry, p.point_clamp},
            {velocity ? velocity : geometry, p.point_clamp},
        };
        SDL_BindGPUComputeSamplers(pass, 0, inputs, 6);

        struct TemporalUniforms
        {
            std::array<float, 4> projection;
            std::array<float, 4> options;
            std::array<float, 4> resolution;
            std::array<float, 4> jitter;
            std::array<float, 4> cam_right;
            std::array<float, 4> cam_up;
            std::array<float, 4> cam_forward;
            std::array<float, 4> old_right;
            std::array<float, 4> old_up;
            std::array<float, 4> old_forward;
            std::array<float, 16> view_to_prev_clip;
            std::array<float, 4> prev_proj_info;
        };
        const TemporalUniforms uniforms{
            params.projection,
            {params.radius, params.vel_z_scale, reset_hist ? 1.f : 0.f, params.camera_static ? 1.f : 0.f},
            {float(p.width), float(p.height), 1.f / float(p.width), 1.f / float(p.height)},
            params.jitter,
            params.cam_right,
            params.cam_up,
            params.cam_forward,
            params.old_right,
            params.old_up,
            params.old_forward,
            params.view_to_prev_clip,
            {params.prev_proj_m11, params.prev_vp_ndc_x, params.prev_vp_ndc_y, params.has_scene_velocity ? 1.f : 0.f},
        };
        SDL_PushGPUComputeUniformData(cmd, 0, &uniforms, sizeof(uniforms));
        SDL_DispatchGPUCompute(pass, gx, gy, 1);
        SDL_EndGPUComputePass(pass);
        mark("cortao_temporal");
    }

    // 4. 2-pass variance-guided edge-stopping a-trous wavelet denoise:
    //    pass 1 (step 1, 3x3 LDS): history[write_idx] -> raw
    //    pass 2 (0 LDS, fused axial +/-2 + diagonal +/-3 + bent resolve): raw -> output
    struct DenoiseUniforms
    {
        std::array<float, 4> projection;
        std::array<float, 4> resolution;
        std::array<uint32_t, 4> pass_params;
        std::array<float, 4> cam_right;
        std::array<float, 4> cam_up;
        std::array<float, 4> cam_forward;
    };
    const auto dispatch_denoise = [&](SDL_GPUComputePipeline* pipeline, SDL_GPUTexture* src, SDL_GPUTexture* dst,
                                      uint32_t step, bool is_final, const char* label)
    {
        SDL_GPUStorageTextureReadWriteBinding out{};
        out.texture = dst;
        out.cycle = true;

        auto* pass = SDL_BeginGPUComputePass(cmd, &out, 1, nullptr, 0);
        SDL_BindGPUComputePipeline(pass, pipeline);
        const SDL_GPUTextureSamplerBinding inputs[]{
            {src, p.point_clamp},
            {p.meta[write_idx], p.point_clamp},
            {geometry, p.point_clamp},
        };
        SDL_BindGPUComputeSamplers(pass, 0, inputs, 3);

        const DenoiseUniforms uniforms{
            params.projection,
            {float(p.width), float(p.height), 1.f / float(p.width), 1.f / float(p.height)},
            {step, is_final ? 1u : 0u, params.bent_normals ? 1u : 0u, 0u},
            params.cam_right,
            params.cam_up,
            params.cam_forward,
        };
        SDL_PushGPUComputeUniformData(cmd, 0, &uniforms, sizeof(uniforms));
        SDL_DispatchGPUCompute(pass, gx, gy, 1);
        SDL_EndGPUComputePass(pass);
        mark(label);
    };

    dispatch_denoise(p.denoise, p.history[write_idx], p.raw, 1u, false, "cortao_denoise_1");
    dispatch_denoise(p.denoise_final, p.raw, p.output, 2u, true, "cortao_denoise_2");

    p.history_index = write_idx;
    p.history_valid = true;
    return p.output;
}
} // namespace sgt::host
