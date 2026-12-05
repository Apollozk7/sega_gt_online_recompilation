#include "app/package_paths.h"
#include "render/screen_space_reflections.h"
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace sgt::host
{
namespace
{
void check(bool ok)
{
    if (!ok)
        throw std::runtime_error(std::string("FidelityFX SSSR: ") + SDL_GetError());
}

std::vector<unsigned char> read(const std::filesystem::path& p)
{
    std::ifstream f(p, std::ios::binary);
    std::vector<unsigned char> b{std::istreambuf_iterator<char>(f), {}};
    if (b.empty())
        throw std::runtime_error("Missing FidelityFX resource: " + p.u8string());
    return b;
}

struct CachedSsrPipelines
{
    SDL_GPUComputePipeline* reduce = nullptr;
    SDL_GPUComputePipeline* intersect = nullptr;
    SDL_GPUComputePipeline* reproject = nullptr;
    SDL_GPUComputePipeline* prefilter = nullptr;
    SDL_GPUComputePipeline* temporal = nullptr;
    std::map<SDL_GPUTextureFormat, SDL_GPUGraphicsPipeline*> composites;
};

std::mutex ssr_pipeline_cache_mutex;
std::map<SDL_GPUDevice*, CachedSsrPipelines> ssr_pipeline_cache;

SDL_GPUComputePipeline* create_ssr_compute(SDL_GPUDevice* device, const char* name, unsigned inputs, unsigned outputs, unsigned tg = 8)
{
    const bool dxil = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    auto code = read(std::filesystem::u8path(sgt::host::cache_utf8()) / "shaders" /
                     (std::string("ssr_") + name + ".comp" + (dxil ? ".dxil" : ".spv")));
    SDL_GPUComputePipelineCreateInfo info{};
    info.code = code.data();
    info.code_size = code.size();
    info.entrypoint = "main";
    info.format = dxil ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
    info.num_samplers = inputs;
    info.num_readwrite_storage_textures = outputs;
    info.num_uniform_buffers = 1;
    info.threadcount_x = info.threadcount_y = tg;
    info.threadcount_z = 1;
    auto* p = SDL_CreateGPUComputePipeline(device, &info);
    check(p != nullptr);
    return p;
}

SDL_GPUGraphicsPipeline* create_ssr_composite(SDL_GPUDevice* device, SDL_GPUTextureFormat output_format)
{
    auto shader = [&](const char* stage, SDL_GPUShaderStage kind)
    {
        const bool dxil = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
        auto code = read(std::filesystem::u8path(sgt::host::cache_utf8()) / "shaders" /
                         (std::string("ssr_composite.") + stage + (dxil ? ".dxil" : ".spv")));
        SDL_GPUShaderCreateInfo info{};
        info.code = code.data();
        info.code_size = code.size();
        info.entrypoint = "main";
        info.stage = kind;
        info.format = dxil ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
        info.num_samplers = kind == SDL_GPU_SHADERSTAGE_FRAGMENT ? 5 : 0;
        info.num_uniform_buffers = kind == SDL_GPU_SHADERSTAGE_FRAGMENT ? 1 : 0;
        auto* result = SDL_CreateGPUShader(device, &info);
        check(result != nullptr);
        return result;
    };
    auto* vs = shader("vert", SDL_GPU_SHADERSTAGE_VERTEX);
    auto* fs = shader("frag", SDL_GPU_SHADERSTAGE_FRAGMENT);
    SDL_GPUColorTargetDescription target{};
    target.format = output_format;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vs;
    info.fragment_shader = fs;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.target_info.color_target_descriptions = &target;
    info.target_info.num_color_targets = 1;
    auto* composite = SDL_CreateGPUGraphicsPipeline(device, &info);
    SDL_ReleaseGPUShader(device, vs);
    SDL_ReleaseGPUShader(device, fs);
    check(composite != nullptr);
    return composite;
}

SDL_GPUComputePipeline* ensure_ssr_compute_cached(SDL_GPUDevice* device,
                                                  SDL_GPUComputePipeline* CachedSsrPipelines::*slot,
                                                  const char* name, unsigned inputs, unsigned outputs, unsigned tg = 8)
{
    {
        std::lock_guard<std::mutex> lock(ssr_pipeline_cache_mutex);
        if (auto it = ssr_pipeline_cache.find(device); it != ssr_pipeline_cache.end() && it->second.*slot)
            return it->second.*slot;
    }
    auto* created = create_ssr_compute(device, name, inputs, outputs, tg);
    std::lock_guard<std::mutex> lock(ssr_pipeline_cache_mutex);
    auto& entry = ssr_pipeline_cache[device];
    if (entry.*slot)
    {
        SDL_ReleaseGPUComputePipeline(device, created);
        return entry.*slot;
    }
    entry.*slot = created;
    return created;
}

SDL_GPUGraphicsPipeline* ensure_ssr_composite_cached(SDL_GPUDevice* device, SDL_GPUTextureFormat output_format)
{
    {
        std::lock_guard<std::mutex> lock(ssr_pipeline_cache_mutex);
        if (auto it = ssr_pipeline_cache.find(device); it != ssr_pipeline_cache.end())
            if (auto cit = it->second.composites.find(output_format); cit != it->second.composites.end() && cit->second)
                return cit->second;
    }
    auto* created = create_ssr_composite(device, output_format);
    std::lock_guard<std::mutex> lock(ssr_pipeline_cache_mutex);
    auto& slot = ssr_pipeline_cache[device].composites[output_format];
    if (slot)
    {
        SDL_ReleaseGPUGraphicsPipeline(device, created);
        return slot;
    }
    slot = created;
    return created;
}

struct Constants
{
    std::array<unsigned, 2> size;
    std::array<float, 2> inv_size;
    std::array<float, 4> projection, eye, right, up, forward;
    std::array<float, 4> previous_eye, previous_right, previous_up, previous_forward,
        previous_projection;
    std::array<float, 4> jitter;
    unsigned frame, max_mip, history, source_mip;
    std::array<float, 4> temporal_controls;
};

static_assert(sizeof(Constants) == 224);
} // namespace

struct ScreenSpaceReflections::Impl
{
    SDL_GPUDevice* device;
    unsigned width, height, levels = 1, frame = 0, index = 0;
    bool history = false;
    ReflectionCamera previous{};
    std::vector<SDL_GPUTexture*> textures;
    SDL_GPUComputePipeline *reduce = nullptr, *intersect = nullptr, *reproject = nullptr,
                           *prefilter = nullptr, *temporal = nullptr;
    SDL_GPUGraphicsPipeline* composite = nullptr;
    SDL_GPUSampler *point = nullptr, *linear = nullptr;
    SDL_GPUTexture *hierarchy = nullptr, *noise = nullptr, *raw = nullptr, *reprojected = nullptr,
                   *variance = nullptr, *spatial = nullptr, *spatial_variance = nullptr,
                   *output = nullptr, *hit_confidence = nullptr;
    SDL_GPUTexture* hiz_scratch[3]{};
    SDL_GPUTexture* hiz_dummy[4]{};
    SDL_GPUTexture *radiance_history[2]{}, *variance_history[2]{}, *samples_history[2]{},
        *average_history[2]{};
    SDL_GPUTexture *depth_history = nullptr, *normal_history = nullptr,
                   *material_history = nullptr;

    Impl(SDL_GPUDevice* d, unsigned w, unsigned h) : device(d), width(w), height(h)
    {
    }

    ~Impl()
    {
        for (auto* t : textures)
            SDL_ReleaseGPUTexture(device, t);
        for (auto* s : {point, linear})
            if (s)
                SDL_ReleaseGPUSampler(device, s);
    }

    SDL_GPUTexture* texture(unsigned w, unsigned h, SDL_GPUTextureFormat format, unsigned mip = 1,
                            bool target = false, bool sampler_only = false)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.width = w;
        info.height = h;
        info.layer_count_or_depth = 1;
        info.num_levels = mip;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                     (sampler_only ? 0 : (SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                          (target ? 0 : SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)));
        auto* t = SDL_CreateGPUTexture(device, &info);
        check(t != nullptr);
        textures.push_back(t);
        return t;
    }

    void dispatch(SDL_GPUCommandBuffer* c, SDL_GPUComputePipeline* p,
                  std::initializer_list<SDL_GPUTexture*> in, std::initializer_list<SDL_GPUTexture*> out,
                  const Constants& constants, unsigned w, unsigned h)
    {
        SDL_GPUStorageTextureReadWriteBinding targets[8]{};
        unsigned out_count = 0;
        for (auto* t : out)
            targets[out_count++] = {t, 0, 0, false};
        auto* pass = SDL_BeginGPUComputePass(c, targets, out_count, nullptr, 0);
        check(pass != nullptr);
        SDL_BindGPUComputePipeline(pass, p);
        SDL_GPUTextureSamplerBinding inputs[16]{};
        unsigned in_count = 0;
        for (auto* t : in)
            inputs[in_count++] = {t, linear};
        SDL_BindGPUComputeSamplers(pass, 0, inputs, in_count);
        SDL_PushGPUComputeUniformData(c, 0, &constants, sizeof(constants));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }

    void dispatch_hiz(SDL_GPUCommandBuffer* c, SDL_GPUTexture* src, unsigned src_w, unsigned src_h,
                      unsigned base_mip, unsigned mip_count, bool seed, SDL_GPUTexture* scratch_out)
    {
        Constants hc{};
        hc.size = {src_w, src_h};
        hc.inv_size = {1.f / float(src_w), 1.f / float(src_h)};
        hc.source_mip = seed ? 0u : 1u;
        hc.max_mip = mip_count;
        hc.frame = scratch_out ? 1u : 0u;
        SDL_GPUStorageTextureReadWriteBinding targets[6]{};
        for (unsigned i = 0; i < 5u; ++i)
        {
            if (i < mip_count)
            {
                targets[i].texture = hierarchy;
                targets[i].mip_level = base_mip + i;
            }
            else
            {
                targets[i].texture = hiz_dummy[i - 1u];
                targets[i].mip_level = 0;
            }
            targets[i].cycle = false;
        }
        targets[5].texture = scratch_out ? scratch_out : hiz_scratch[2];
        targets[5].mip_level = 0;
        targets[5].cycle = false;

        auto* pass = SDL_BeginGPUComputePass(c, targets, 6, nullptr, 0);
        check(pass != nullptr);
        SDL_BindGPUComputePipeline(pass, reduce);
        SDL_GPUTextureSamplerBinding in_binding{src, point};
        SDL_BindGPUComputeSamplers(pass, 0, &in_binding, 1);
        SDL_PushGPUComputeUniformData(c, 0, &hc, sizeof(hc));
        const unsigned dst0_w = seed ? src_w : std::max(1u, src_w >> 1u);
        const unsigned dst0_h = seed ? src_h : std::max(1u, src_h >> 1u);
        SDL_DispatchGPUCompute(pass, (dst0_w + 15u) / 16u, (dst0_h + 15u) / 16u, 1u);
        SDL_EndGPUComputePass(pass);
    }
};

ScreenSpaceReflections::ScreenSpaceReflections(SDL_GPUDevice* d, unsigned w, unsigned h,
                                               bool own_output, SDL_GPUTextureFormat output_format)
    : impl_(std::make_unique<Impl>(d, w, h))
{
    auto& p = *impl_;
    for (unsigned n = std::max(w, h); n > 1; n >>= 1)
        ++p.levels;
    const auto rgba = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    const auto r_half = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
    const auto r_depth = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    p.hierarchy = p.texture(w, h, r_depth, p.levels);
    p.hiz_scratch[0] = p.texture(std::max(1u, w >> 4u), std::max(1u, h >> 4u), r_depth);
    p.hiz_scratch[1] = p.texture(std::max(1u, w >> 9u), std::max(1u, h >> 9u), r_depth);
    p.hiz_scratch[2] = p.texture(1, 1, r_depth);
    for (auto*& dummy : p.hiz_dummy)
    {
        dummy = p.texture(1, 1, r_depth);
    }
    p.raw = p.texture(w, h, rgba);
    p.hit_confidence = p.texture(w, h, r_half);
    p.reprojected = p.texture(w, h, rgba);
    p.variance = p.texture(w, h, r_half);
    p.spatial = p.texture(w, h, rgba);
    p.spatial_variance = p.texture(w, h, r_half);
    if (own_output)
        p.output = p.texture(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, true);
    p.depth_history = p.texture(w, h, r_depth);
    p.normal_history = p.texture(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    p.material_history = p.texture(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    for (unsigned i = 0; i < 2; ++i)
    {
        p.radiance_history[i] = p.texture(w, h, rgba);
        p.variance_history[i] = p.texture(w, h, r_half);
        p.samples_history[i] = p.texture(w, h, r_half);
        p.average_history[i] = p.texture((w + 7) / 8, (h + 7) / 8, rgba);
    }
    SDL_GPUSamplerCreateInfo sampler{};
    sampler.address_mode_u = sampler.address_mode_v = sampler.address_mode_w =
        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    p.point = SDL_CreateGPUSampler(d, &sampler);
    check(p.point != nullptr);
    sampler.min_filter = sampler.mag_filter = SDL_GPU_FILTER_LINEAR;
    p.linear = SDL_CreateGPUSampler(d, &sampler);
    check(p.linear != nullptr);
    p.noise = p.texture(128, 128, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, 1, false, true);
    auto bytes = read(std::filesystem::u8path(sgt::host::cache_utf8()) / "assets/sssr-blue-noise.bin");
    if (bytes.size() != 128 * 128 * 2)
        throw std::runtime_error("Invalid SSSR blue-noise asset");
    std::vector<float> data;
    for (auto b : bytes)
        data.push_back((b + .5f) / 256);
    SDL_GPUTransferBufferCreateInfo upload{};
    upload.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    upload.size = unsigned(data.size() * sizeof(float));
    auto* transfer = SDL_CreateGPUTransferBuffer(d, &upload);
    check(transfer != nullptr);
    auto* mapped = SDL_MapGPUTransferBuffer(d, transfer, false);
    check(mapped != nullptr);
    SDL_memcpy(mapped, data.data(), upload.size);
    SDL_UnmapGPUTransferBuffer(d, transfer);
    auto* command = SDL_AcquireGPUCommandBuffer(d);
    check(command != nullptr);
    auto* pass = SDL_BeginGPUCopyPass(command);
    SDL_GPUTextureTransferInfo from{};
    from.transfer_buffer = transfer;
    from.pixels_per_row = 128;
    from.rows_per_layer = 128;
    SDL_GPUTextureRegion to{};
    to.texture = p.noise;
    to.w = to.h = 128;
    to.d = 1;
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    check(SDL_SubmitGPUCommandBuffer(command));
    SDL_ReleaseGPUTransferBuffer(d, transfer);
    p.reduce = ensure_ssr_compute_cached(d, &CachedSsrPipelines::reduce, "depth", 1, 6, 16);
    p.intersect = ensure_ssr_compute_cached(d, &CachedSsrPipelines::intersect, "intersect", 6, 2);
    p.reproject = ensure_ssr_compute_cached(d, &CachedSsrPipelines::reproject, "reproject", 13, 4);
    p.prefilter = ensure_ssr_compute_cached(d, &CachedSsrPipelines::prefilter, "prefilter", 7, 2);
    p.temporal = ensure_ssr_compute_cached(d, &CachedSsrPipelines::temporal, "temporal", 7, 2);
    p.composite = ensure_ssr_composite_cached(d, output_format);
    SDL_Log("FidelityFX SSSR + reflection denoiser ready: %ux%u, %u depth mips", w, h, p.levels);
}

void ScreenSpaceReflections::prewarm_pipeline(SDL_GPUDevice* device, unsigned index,
                                              SDL_GPUTextureFormat output_format)
{
    if (!device) return;
    switch (index)
    {
    case 0: ensure_ssr_compute_cached(device, &CachedSsrPipelines::intersect, "intersect", 6, 2); break;
    case 1: ensure_ssr_compute_cached(device, &CachedSsrPipelines::reproject, "reproject", 13, 4); break;
    case 2: ensure_ssr_compute_cached(device, &CachedSsrPipelines::prefilter, "prefilter", 7, 2); break;
    case 3: ensure_ssr_compute_cached(device, &CachedSsrPipelines::temporal, "temporal", 7, 2); break;
    case 4: ensure_ssr_compute_cached(device, &CachedSsrPipelines::reduce, "depth", 1, 6, 16); break;
    case 5: ensure_ssr_composite_cached(device, output_format); break;
    default: break;
    }
}

void ScreenSpaceReflections::release_cached_pipelines(SDL_GPUDevice* device)
{
    CachedSsrPipelines entry{};
    {
        std::lock_guard<std::mutex> lock(ssr_pipeline_cache_mutex);
        auto it = ssr_pipeline_cache.find(device);
        if (it == ssr_pipeline_cache.end()) return;
        entry = std::move(it->second);
        ssr_pipeline_cache.erase(it);
    }
    for (auto* p : {entry.reduce, entry.intersect, entry.reproject, entry.prefilter, entry.temporal})
        if (p) SDL_ReleaseGPUComputePipeline(device, p);
    for (auto& [fmt, composite] : entry.composites)
        if (composite) SDL_ReleaseGPUGraphicsPipeline(device, composite);
}

ScreenSpaceReflections::~ScreenSpaceReflections() = default;

void ScreenSpaceReflections::reset()
{
    impl_->history = false;
}

SDL_GPUTexture* ScreenSpaceReflections::render(SDL_GPUCommandBuffer* c, SDL_GPUTexture* color,
                                               SDL_GPUTexture* depth, SDL_GPUTexture* normals,
                                               SDL_GPUTexture* velocity, SDL_GPUTexture* material,
                                               SDL_GPUTexture* baseline,
                                               const ReflectionCamera& camera,
                                               const PassCheckpoint& checkpoint,
                                               unsigned out_width, unsigned out_height,
                                               SDL_GPUTexture* external_output,
                                               SDL_GPUTextureFormat external_output_format)
{
    auto mark = [&](const char* label)
    {
        if (checkpoint)
            c = checkpoint(label);
    };
    auto& p = *impl_;
    auto old = p.history ? p.previous : camera;
    Constants u{{p.width, p.height},
                {1.f / p.width, 1.f / p.height},
                camera.projection,
                camera.eye,
                camera.right,
                camera.up,
                camera.forward,
                old.eye,
                old.right,
                old.up,
                old.forward,
                old.projection,
                {camera.jitter_uv[0], camera.jitter_uv[1], old.jitter_uv[0], old.jitter_uv[1]},
                p.frame,
                p.levels - 1,
                p.history ? 1u : 0u,
                0};
    const bool live_xbox = camera.projection[3] > 1.5f;
    u.temporal_controls = {live_xbox ? 0.f : 1.f, camera.motion_z_scale,
                           camera.camera_static ? 1.f : 0.f, 0.f};
    // Build the full conservative Hi-Z pyramid in 2-3 multi-mip LDS passes (5 mips/pass, 0 copies).
    {
        unsigned mip = 0;
        unsigned src_w = p.width;
        unsigned src_h = p.height;
        SDL_GPUTexture* src = depth;
        unsigned scratch_idx = 0;
        while (mip < p.levels)
        {
            const unsigned count = std::min(5u, p.levels - mip);
            const bool more = (mip + count) < p.levels;
            SDL_GPUTexture* next_scratch = more ? p.hiz_scratch[scratch_idx++] : nullptr;
            p.dispatch_hiz(c, src, src_w, src_h, mip, count, mip == 0, next_scratch);
            const unsigned last_mip = mip + count - 1u;
            src = next_scratch;
            src_w = std::max(1u, p.width >> last_mip);
            src_h = std::max(1u, p.height >> last_mip);
            mip += count;
        }
    }
    mark("ssr.depth_hiz");
    u.source_mip = 0;
    p.dispatch(c, p.intersect, {color, p.hierarchy, normals, material, baseline, p.noise},
               {p.raw, p.hit_confidence}, u, p.width, p.height);
    mark("ssr.intersect");
    unsigned next = p.index ^ 1;
    // On the first frame, initialize every history SRV before AMD's neighborhood reads.
    if (!p.history)
    {
        auto* copy_pass = SDL_BeginGPUCopyPass(c);
        auto copy_full = [&](SDL_GPUTexture* s, SDL_GPUTexture* d)
        {
            SDL_GPUTextureLocation from{};
            from.texture = s;
            SDL_GPUTextureLocation to{};
            to.texture = d;
            SDL_CopyGPUTextureToTexture(copy_pass, &from, &to, p.width, p.height, 1, false);
        };
        copy_full(p.raw, p.radiance_history[p.index]);
        copy_full(normals, p.normal_history);
        copy_full(material, p.material_history);
        copy_full(p.hierarchy, p.depth_history);
        SDL_EndGPUCopyPass(copy_pass);
        for (auto* t :
             {p.variance_history[p.index], p.samples_history[p.index], p.average_history[p.index]})
        {
            SDL_GPUColorTargetInfo target{};
            target.texture = t;
            target.load_op = SDL_GPU_LOADOP_CLEAR;
            target.store_op = SDL_GPU_STOREOP_STORE;
            auto* clear = SDL_BeginGPURenderPass(c, &target, 1, nullptr);
            check(clear != nullptr);
            SDL_EndGPURenderPass(clear);
        }
        mark("ssr.init_history");
    }
    p.dispatch(
        c, p.reproject,
        {p.hierarchy, material, normals, p.depth_history, p.material_history, p.normal_history,
         p.raw, p.radiance_history[p.index], velocity, p.average_history[p.index],
         p.variance_history[p.index], p.samples_history[p.index], p.noise},
        {p.reprojected, p.average_history[next], p.variance, p.samples_history[next]}, u, p.width, p.height);
    mark("ssr.reproject");
    p.dispatch(
        c, p.prefilter,
        {p.hierarchy, material, normals, p.average_history[next], p.raw, p.variance,
         p.samples_history[next]},
        {p.spatial, p.spatial_variance}, u, p.width, p.height);
    mark("ssr.prefilter");
    p.dispatch(c, p.temporal,
               {material, p.average_history[next], p.spatial, p.reprojected, p.spatial_variance,
                p.samples_history[next], p.hit_confidence},
               {p.radiance_history[next], p.variance_history[next]}, u, p.width, p.height);
    mark("ssr.temporal");
    {
        auto* copy_pass = SDL_BeginGPUCopyPass(c);
        auto copy_full = [&](SDL_GPUTexture* s, SDL_GPUTexture* d)
        {
            SDL_GPUTextureLocation from{};
            from.texture = s;
            SDL_GPUTextureLocation to{};
            to.texture = d;
            SDL_CopyGPUTextureToTexture(copy_pass, &from, &to, p.width, p.height, 1, false);
        };
        copy_full(p.hierarchy, p.depth_history);
        copy_full(normals, p.normal_history);
        copy_full(material, p.material_history);
        SDL_EndGPUCopyPass(copy_pass);
    }
    mark("ssr.history_copies");
    SDL_GPUTexture* composite_out = external_output ? external_output : p.output;
    SDL_GPUGraphicsPipeline* composite_pipeline =
        (external_output && external_output_format != SDL_GPU_TEXTUREFORMAT_INVALID)
            ? ensure_ssr_composite_cached(p.device, external_output_format)
            : p.composite;
    const unsigned cw = out_width ? out_width : p.width;
    const unsigned ch = out_height ? out_height : p.height;
    SDL_GPUColorTargetInfo target{};
    target.texture = composite_out;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto* pass = SDL_BeginGPURenderPass(c, &target, 1, nullptr);
    check(pass != nullptr);
    SDL_BindGPUGraphicsPipeline(pass, composite_pipeline);
    SDL_GPUTextureSamplerBinding in[] = {{color, p.point},
                                         {material, p.point},
                                         {p.radiance_history[next], p.point},
                                         {baseline, p.point},
                                         {p.hit_confidence, p.point}};
    SDL_BindGPUFragmentSamplers(pass, 0, in, 5);
    const std::array<float, 4> settings{float(cw), float(ch), camera.projection[3], 0};
    SDL_PushGPUFragmentUniformData(c, 0, settings.data(), sizeof(settings));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    mark("ssr.composite");
    p.index = next;
    p.history = true;
    p.previous = camera;
    ++p.frame;
    return composite_out;
}
} // namespace sgt::host
