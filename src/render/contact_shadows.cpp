#include "render/contact_shadows.h"
#include "render/bend_sss_cpu.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace sgt::host
{
void render_contact_shadows(SDL_GPUCommandBuffer* command, SDL_GPUComputePipeline* pipeline,
                            SDL_GPUTexture* depth, SDL_GPUSampler* sampler,
                            SDL_GPUTexture* visibility, float light_projection[4],
                            int width, int height, const OcclusionSettings& occlusion, bool reversed_depth)
{
    // Clear uncovered pixels to fully lit, including sky and dispatch-boundary gaps.
    SDL_GPUColorTargetInfo clear{};
    clear.texture = visibility;
    clear.clear_color = {1, 1, 1, 1};
    clear.load_op = SDL_GPU_LOADOP_CLEAR;
    clear.store_op = SDL_GPU_STOREOP_STORE;
    auto* render = SDL_BeginGPURenderPass(command, &clear, 1, nullptr);
    SDL_EndGPURenderPass(render);

    // Invalid projections or dispatches must leave a fully lit mask rather than submit unbounded compute work.
    for (int axis = 0; axis < 4; ++axis)
    {
        if (!std::isfinite(light_projection[axis]))
            return;
    }
    if (width <= 0 || height <= 0)
        return;

    const float light_w = std::max(std::abs(light_projection[3]), 0.000128f);
    if (std::abs(light_projection[0] / light_w) * width > 100000000.f ||
        std::abs(light_projection[1] / light_w) * height > 100000000.f)
        return;

    int viewport[2]{width, height};
    int min_bounds[2]{0, 0};
    int max_bounds[2]{width, height};
    auto list = Bend::BuildDispatchList(light_projection, viewport, min_bounds, max_bounds);
    if (list.DispatchCount < 0 || list.DispatchCount > 8)
        return;

    Uint64 groups = 0;
    for (int i = 0; i < list.DispatchCount; ++i)
    {
        const auto& d = list.Dispatch[i];
        if (d.WaveCount[0] != 64 || d.WaveCount[1] <= 0 || d.WaveCount[2] <= 0 ||
            d.WaveCount[1] > (width + 63) / 64 + 4 || d.WaveCount[2] > (height + 63) / 64 + 4)
            return;
        groups += Uint64(d.WaveCount[0]) * d.WaveCount[1] * d.WaveCount[2];
    }
    if (groups > 8 * Uint64((width + 63) / 64 + 4) * ((height + 63) / 64 + 4) * 64)
        return;

    SDL_GPUStorageTextureReadWriteBinding output{};
    output.texture = visibility;
    auto* pass = SDL_BeginGPUComputePass(command, &output, 1, nullptr, 0);
    SDL_BindGPUComputePipeline(pass, pipeline);
    SDL_GPUTextureSamplerBinding input{depth, sampler};
    SDL_BindGPUComputeSamplers(pass, 0, &input, 1);

    struct ShadowUniforms
    {
        std::array<float, 4> light;
        std::array<int, 4> offset;
        std::array<float, 4> depth;
        std::array<float, 4> tuning;
        std::array<int, 4> samples;
    };

    const int flags =
        (occlusion.screen_space_shadows_ignore_edge_pixels ? 1 : 0) |
        (occlusion.screen_space_shadows_bilinear_sampling_offset ? 2 : 0) |
        (occlusion.screen_space_shadows_precision_offset ? 4 : 0);

    for (int i = 0; i < list.DispatchCount; ++i)
    {
        const auto& d = list.Dispatch[i];
        ShadowUniforms u{
            {list.LightCoordinate_Shader[0], list.LightCoordinate_Shader[1],
             list.LightCoordinate_Shader[2], list.LightCoordinate_Shader[3]},
            {d.WaveOffset_Shader[0], d.WaveOffset_Shader[1], 0, 0},
            {1.f / width, 1.f / height, reversed_depth ? 1.f : 0.f, reversed_depth ? 0.f : 1.f},
            {occlusion.screen_space_shadows_surface_thickness,
             occlusion.screen_space_shadows_bilinear_threshold,
             occlusion.screen_space_shadows_contrast, 0},
            {int(occlusion.screen_space_shadows_samples),
             int(occlusion.screen_space_shadows_hard_samples),
             int(occlusion.screen_space_shadows_fade_samples), flags},
        };
        SDL_PushGPUComputeUniformData(command, 0, &u, sizeof(u));
        SDL_DispatchGPUCompute(pass, Uint32(d.WaveCount[0]), Uint32(d.WaveCount[1]),
                               Uint32(d.WaveCount[2]));
    }
    SDL_EndGPUComputePass(pass);
}
} // namespace sgt::host
