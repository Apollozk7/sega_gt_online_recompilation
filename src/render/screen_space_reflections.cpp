#include "app/package_paths.h"
#include "render/screen_space_reflections.h"
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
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
    std::vector<SDL_GPUComputePipeline*> pipelines;
    SDL_GPUComputePipeline *reduce = nullptr, *intersect = nullptr, *reproject = nullptr,
                           *prefilter = nullptr, *temporal = nullptr;
    SDL_GPUGraphicsPipeline* composite = nullptr;
    SDL_GPUSampler *point = nullptr, *linear = nullptr;
    SDL_GPUTexture *hierarchy = nullptr, *noise = nullptr, *raw = nullptr, *reprojected = nullptr,
                   *variance = nullptr, *spatial = nullptr, *spatial_variance = nullptr,
                   *output = nullptr, *hit_confidence = nullptr;
    std::vector<SDL_GPUTexture*> depth_scratch;
    SDL_GPUTexture *radiance_history[2]{}, *variance_history[2]{}, *samples_history[2]{},
        *average_history[2]{};
    SDL_GPUTexture *current_depth = nullptr, *depth_history = nullptr, *normal_history = nullptr,
                   *material_history = nullptr;

    Impl(SDL_GPUDevice* d, unsigned w, unsigned h) : device(d), width(w), height(h)
    {
    }

    ~Impl()
    {
        for (auto* p : pipelines)
            SDL_ReleaseGPUComputePipeline(device, p);
        if (composite)
            SDL_ReleaseGPUGraphicsPipeline(device, composite);
        for (auto* t : textures)
            SDL_ReleaseGPUTexture(device, t);
        for (auto* s : {point, linear})
            if (s)
                SDL_ReleaseGPUSampler(device, s);
    }

    SDL_GPUTexture* texture(unsigned w, unsigned h, SDL_GPUTextureFormat format, unsigned mip = 1,
                            bool target = false)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.width = w;
        info.height = h;
        info.layer_count_or_depth = 1;
        info.num_levels = mip;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                     (target ? 0 : SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        auto* t = SDL_CreateGPUTexture(device, &info);
        check(t != nullptr);
        textures.push_back(t);
        return t;
    }

    SDL_GPUComputePipeline* compute(const char* name, unsigned inputs, unsigned outputs)
    {
        bool dxil = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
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
        info.threadcount_x = info.threadcount_y = 8;
        info.threadcount_z = 1;
        auto* p = SDL_CreateGPUComputePipeline(device, &info);
        check(p != nullptr);
        pipelines.push_back(p);
        return p;
    }

    void dispatch(SDL_GPUCommandBuffer* c, SDL_GPUComputePipeline* p,
                  const std::vector<SDL_GPUTexture*>& in, const std::vector<SDL_GPUTexture*>& out,
                  const Constants& constants, unsigned w, unsigned h)
    {
        std::vector<SDL_GPUStorageTextureReadWriteBinding> targets;
        for (auto* t : out)
            targets.push_back({t, 0, 0, false});
        auto* pass =
            SDL_BeginGPUComputePass(c, targets.data(), unsigned(targets.size()), nullptr, 0);
        check(pass != nullptr);
        SDL_BindGPUComputePipeline(pass, p);
        std::vector<SDL_GPUTextureSamplerBinding> inputs;
        for (auto* t : in)
            inputs.push_back({t, linear});
        SDL_BindGPUComputeSamplers(pass, 0, inputs.data(), unsigned(inputs.size()));
        SDL_PushGPUComputeUniformData(c, 0, &constants, sizeof(constants));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }

    void copy(SDL_GPUCommandBuffer* c, SDL_GPUTexture* src, SDL_GPUTexture* dst, unsigned w,
              unsigned h, unsigned src_mip = 0, unsigned dst_mip = 0)
    {
        auto* pass = SDL_BeginGPUCopyPass(c);
        SDL_GPUTextureLocation from{};
        from.texture = src;
        from.mip_level = src_mip;
        SDL_GPUTextureLocation to{};
        to.texture = dst;
        to.mip_level = dst_mip;
        SDL_CopyGPUTextureToTexture(pass, &from, &to, w, h, 1, false);
        SDL_EndGPUCopyPass(pass);
    }
};

ScreenSpaceReflections::ScreenSpaceReflections(SDL_GPUDevice* d, unsigned w, unsigned h,
                                               bool own_output)
    : impl_(std::make_unique<Impl>(d, w, h))
{
    auto& p = *impl_;
    for (unsigned n = std::max(w, h); n > 1; n >>= 1)
        ++p.levels;
    const auto rgba = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    const auto r_half = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
    const auto r_depth = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    p.hierarchy = p.texture(w, h, r_depth, p.levels);
    for (unsigned mip = 1; mip < p.levels; ++mip)
        p.depth_scratch.push_back(p.texture(std::max(1u, w >> mip), std::max(1u, h >> mip), r_depth));
    p.raw = p.texture(w, h, rgba);
    p.hit_confidence = p.texture(w, h, r_half);
    p.reprojected = p.texture(w, h, rgba);
    p.variance = p.texture(w, h, r_half);
    p.spatial = p.texture(w, h, rgba);
    p.spatial_variance = p.texture(w, h, r_half);
    if (own_output)
        p.output = p.texture(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, true);
    p.current_depth = p.texture(w, h, r_depth);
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
    p.noise = p.texture(128, 128, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT);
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
    p.reduce = p.compute("depth", 1, 1);
    p.intersect = p.compute("intersect", 6, 2);
    p.reproject = p.compute("reproject", 13, 4);
    // The stock prefilter declares a sample count UAV but does not write it.
    p.prefilter = p.compute("prefilter", 7, 2);
    p.temporal = p.compute("temporal", 7, 2);
    auto shader = [&](const char* stage, SDL_GPUShaderStage kind)
    {
        bool dxil = (SDL_GetGPUShaderFormats(d) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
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
        auto* result = SDL_CreateGPUShader(d, &info);
        check(result != nullptr);
        return result;
    };
    auto* vs = shader("vert", SDL_GPU_SHADERSTAGE_VERTEX);
    auto* fs = shader("frag", SDL_GPU_SHADERSTAGE_FRAGMENT);
    SDL_GPUColorTargetDescription target{};
    target.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = vs;
    info.fragment_shader = fs;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.target_info.color_target_descriptions = &target;
    info.target_info.num_color_targets = 1;
    p.composite = SDL_CreateGPUGraphicsPipeline(d, &info);
    SDL_ReleaseGPUShader(d, vs);
    SDL_ReleaseGPUShader(d, fs);
    check(p.composite != nullptr);
    SDL_Log("FidelityFX SSSR + reflection denoiser ready: %ux%u, %u depth mips", w, h, p.levels);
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
                                               SDL_GPUTexture* external_output)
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
    // Seed mip zero by reducing D32 into a color-format R32 resource (no format reinterpretation).
    p.dispatch(c, p.reduce, {depth}, {p.current_depth}, u, p.width, p.height);
    p.copy(c, p.current_depth, p.hierarchy, p.width, p.height);
    for (unsigned mip = 1; mip < p.levels; ++mip)
    {
        u.source_mip = mip - 1;
        unsigned w = std::max(1u, p.width >> mip), h = std::max(1u, p.height >> mip);
        p.dispatch(c, p.reduce, {p.hierarchy}, {p.depth_scratch[mip - 1]}, u, w, h);
        p.copy(c, p.depth_scratch[mip - 1], p.hierarchy, w, h, 0, mip);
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
        p.copy(c, p.raw, p.radiance_history[p.index], p.width, p.height);
        p.copy(c, normals, p.normal_history, p.width, p.height);
        p.copy(c, material, p.material_history, p.width, p.height);
        p.copy(c, p.current_depth, p.depth_history, p.width, p.height);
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
    p.copy(c, p.hierarchy, p.depth_history, p.width, p.height);
    p.copy(c, normals, p.normal_history, p.width, p.height);
    p.copy(c, material, p.material_history, p.width, p.height);
    mark("ssr.history_copies");
    SDL_GPUTexture* composite_out = external_output ? external_output : p.output;
    const unsigned cw = out_width ? out_width : p.width;
    const unsigned ch = out_height ? out_height : p.height;
    SDL_GPUColorTargetInfo target{};
    target.texture = composite_out;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto* pass = SDL_BeginGPURenderPass(c, &target, 1, nullptr);
    check(pass != nullptr);
    SDL_BindGPUGraphicsPipeline(pass, p.composite);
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
