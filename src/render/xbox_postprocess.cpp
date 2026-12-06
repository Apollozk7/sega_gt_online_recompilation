// Xbox GPU post-processing: visibility queries, exposure, bloom, stage/sky IBL,
// temporal upscaling, shadow maps, headlights, SSR, AO, SSGI, shafts, and tone mapping.
#include "render/xbox_graphics.h"
#include "render/xbox_shaders.h"
#include "render/car_lights.h"
#include "render/inferred_materials.h"
#include "render/original_shadows.h"
#include "render/road_markings.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "xbox/runtime.h"
#include "xbox/memory.h"
#include "app/package_paths.h"

#include <DirectXMath.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>

using sgt::render::load_compute;
using sgt::render::load_shader;

namespace
{
std::string filter_pipeline_key(const char* name, SDL_GPUTextureFormat format, unsigned num_targets)
{
    return std::string(name) + "|" + std::to_string(unsigned(format)) + "|" + std::to_string(num_targets);
}
} // namespace

// Keep the guest counter on the GPU across draws. Only GET_REPORT (or a change
// of physical resolution) needs a CPU-visible total. Repeated reports reuse it.
void XboxGraphics::finish_visibility(Cpu& cpu, std::ostream& log, std::optional<uint32_t> address)
{
    retire_visibility(cpu, log, false);
    if (!visibility_bounds.w)
    {
        if (address)
        {
            // A repeated GET_REPORT inherits all preceding draws in this
            // counter, including reductions still executing on the GPU.
            const bool synchronous = cpu.rd32(*address + 12) != UINT32_MAX;
            VisibilityReadback report{nullptr, nullptr, address, visibility_epoch, 1, visibility_draws, 0};
            if (!pending_visibility_reports.empty())
            {
                pending_visibility_reports.push_back(std::move(report));
                if (synchronous)
                {
                    submit_draws(true, SubmitPurpose::visibility);
                    retire_visibility(cpu, log, true);
                }
            }
            else
            {
                visibility_reports.push_back(std::move(report));
                retire_visibility(cpu, log, synchronous);
            }
        }
        return;
    }
    const bool follows_draws = pending_draws != nullptr;
    const uint32_t pixels = check_geometry && (!reported_visibility || !reported_visible_samples) ?
                            visibility_width * visibility_height : 0;
    next_pass_end_reason = 6;
    end_mesh_pass();
    auto* reference = (!begin_occlusion || check_geometry) ? reduce_visibility(pixels) : nullptr;
    if (begin_occlusion && visibility_queries.empty())
        throw std::runtime_error("Xbox visibility counter has no hardware query");
    pending_visibility_reports.push_back({nullptr, reference, address, visibility_epoch, visibility_scale, visibility_draws,
                                          pixels, std::move(visibility_queries)});
    if (begin_occlusion && profile_end_ms) ++profile_hardware_reports;
    visibility_queries.clear();
    visibility_bounds = {};
    if (address && cpu.rd32(*address + 12) != UINT32_MAX)
    {
        submit_draws(true, SubmitPurpose::visibility);
        retire_visibility(cpu, log, true);
    }
    else if (profile_end_ms)
    {
        ++profile_async_reports;
        if (follows_draws) ++profile_visibility_shared_submissions;
        profile_visibility_depth = (std::max)(profile_visibility_depth, visibility_reports.size() + pending_visibility_reports.size());
    }
}

SDL_GPUTransferBuffer* XboxGraphics::reduce_visibility(uint32_t pixels)
{
    if (!visibility_reduce)
    {
        const auto pipeline = [&](const char* name, bool final) {
            SDL_GPUComputePipelineCreateInfo info{};
            info.num_samplers = info.num_uniform_buffers = final ? 0 : 1;
            info.num_readonly_storage_buffers = final ? 1 : 0;
            info.num_readwrite_storage_buffers = 1;
            info.threadcount_x = final ? 64 : 8;
            info.threadcount_y = final ? 1 : 8;
            info.threadcount_z = 1;
            return load_compute(device, name, info);
        };
        visibility_reduce = pipeline("xbox_visibility", false);
        visibility_total = pipeline("xbox_visibility_total", true);
        SDL_GPUBufferCreateInfo buffer{};
        buffer.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
        buffer.size = 64 * sizeof(uint64_t);
        visibility_groups = SDL_CreateGPUBuffer(device, &buffer);
        buffer.size = sizeof(uint64_t);
        visibility_count = SDL_CreateGPUBuffer(device, &buffer);
        if (!visibility_groups || !visibility_count) throw std::runtime_error(SDL_GetError());
        if (!screen_pipeline) create_screen_pipeline();
    }
    // The reduction reads the mask produced by the preceding draw. Record
    // both on one SDL command buffer and fence the copy that follows them.
    auto* cmd = draw_commands();
    const auto begin = [&](SDL_GPUBuffer* output) {
        SDL_GPUStorageBufferReadWriteBinding write{output, false};
        auto* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &write, 1);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        return pass;
    };
    auto* pass = begin(visibility_groups);
    SDL_BindGPUComputePipeline(pass, visibility_reduce);
    const SDL_GPUTextureSamplerBinding mask{visibility_target, screen_sampler};
    SDL_BindGPUComputeSamplers(pass, 0, &mask, 1);
    SDL_Rect region{};
    const SDL_Rect target{0, 0, int(visibility_width), int(visibility_height)};
    SDL_GetRectIntersection(&target, &visibility_bounds, &region);
    const uint32_t bounds[]{uint32_t(region.x), uint32_t(region.y), uint32_t(region.w), uint32_t(region.h)};
    SDL_PushGPUComputeUniformData(cmd, 0, bounds, sizeof(bounds));
    SDL_DispatchGPUCompute(pass, 8, 8, 1);
    SDL_EndGPUComputePass(pass);
    pass = begin(visibility_count);
    SDL_BindGPUComputePipeline(pass, visibility_total);
    SDL_BindGPUComputeStorageBuffers(pass, 0, &visibility_groups, 1);
    SDL_DispatchGPUCompute(pass, 1, 1, 1);
    SDL_EndGPUComputePass(pass);
    auto* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    // Verification downloads the same draw's full R32 mask alongside the
    // reduction, so it also exercises overlapping reports and deferred reads.
    const auto release = [this](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(device, p); };
    std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> allocated(nullptr, release);
    if (pixels || available_visibility_buffers.empty())
    {
        SDL_GPUTransferBufferCreateInfo transfer{};
        transfer.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        transfer.size = pixels ? visibility_mask_offset + 4 * pixels : sizeof(uint64_t);
        allocated.reset(SDL_CreateGPUTransferBuffer(device, &transfer));
        if (!allocated)
        {
            const std::string error = SDL_GetError();
            SDL_EndGPUCopyPass(copy);
            cancel_draws();
            throw std::runtime_error(error);
        }
    }
    const SDL_GPUBufferRegion from{visibility_count, 0, sizeof(uint64_t)};
    const SDL_GPUTransferBufferLocation to{allocated ? allocated.get() : available_visibility_buffers.back(), 0};
    SDL_DownloadFromGPUBuffer(copy, &from, &to);
    if (pixels)
    {
        const SDL_GPUTextureRegion mask_region{visibility_target, 0, 0, 0, 0, 0, visibility_width, visibility_height, 1};
        const SDL_GPUTextureTransferInfo mask_output{to.transfer_buffer, visibility_mask_offset, 0, 0};
        SDL_DownloadFromGPUTexture(copy, &mask_region, &mask_output);
    }
    SDL_EndGPUCopyPass(copy);
    if (allocated) allocated.release();
    else available_visibility_buffers.pop_back();
    return to.transfer_buffer;
}

void XboxGraphics::retire_visibility(Cpu& cpu, std::ostream& log, bool wait)
{
    if (wait && !pending_visibility_reports.empty())
        submit_draws(true, SubmitPurpose::visibility);
    while (!visibility_reports.empty())
    {
        const auto& report = visibility_reports.front();
        uint64_t hits = 0;
        if (report.fence)
        {
            if (wait)
            {
                if (!SDL_WaitForGPUFences(device, true, &report.fence->fence, 1)) throw std::runtime_error(SDL_GetError());
            }
            else if (!SDL_QueryGPUFence(device, report.fence->fence)) break;
            for (auto* query : report.queries)
            {
                const auto* data = SDL_MapGPUTransferBuffer(device, query, false);
                if (!data) throw std::runtime_error(SDL_GetError());
                uint64_t samples;
                std::memcpy(&samples, data, sizeof(samples));
                SDL_UnmapGPUTransferBuffer(device, query);
                hits += samples;
            }
            if (report.buffer)
            {
                const auto* data = SDL_MapGPUTransferBuffer(device, report.buffer, false);
                if (!data) throw std::runtime_error(SDL_GetError());
                uint64_t reduced;
                std::memcpy(&reduced, data, sizeof(reduced));
                uint64_t reference = 0;
                if (report.reference_pixels)
                {
                    const auto* mask = reinterpret_cast<const float*>(static_cast<const uint8_t*>(data) + visibility_mask_offset);
                    for (uint32_t i = 0; i < report.reference_pixels; ++i)
                        reference += uint64_t(mask[i]);
                }
                SDL_UnmapGPUTransferBuffer(device, report.buffer);
                if (!report.queries.empty() && hits != reduced)
                    throw std::runtime_error("DirectX occlusion count differs from the GPU mask reduction");
                hits = reduced;
                if (report.reference_pixels)
                {
                    if (!report.queries.empty() && (!reported_visibility || (hits && !reported_visible_samples)))
                        log << "DirectX occlusion query matched " << hits << " physical samples.\n" << std::flush;
                    if (reference != hits)
                        throw std::runtime_error("GPU visibility total differs from full mask readback");
                    if (!reported_visibility || (hits && !reported_visible_samples))
                        log << "GPU visibility reduction matched " << hits << " physical samples.\n" << std::flush;
                    SDL_ReleaseGPUTransferBuffer(device, report.buffer);
                }
                else available_visibility_buffers.push_back(report.buffer);
            }
            available_visibility_buffers.insert(available_visibility_buffers.end(), report.queries.begin(), report.queries.end());
        }
        // CLEAR starts a new count. Reports and partial sums arrive in GPU
        // order even if the game has already submitted several newer tests.
        if (completed_visibility_epoch != report.epoch)
        {
            completed_visibility_epoch = report.epoch;
            visibility_samples = 0;
        }
        visibility_samples += double(hits) / (report.scale * report.scale);
        const auto address = report.address;
        const unsigned draws = report.draws;
        visibility_reports.pop_front();
        if (address) publish_visibility(cpu, log, *address, visibility_samples, draws);
    }
}

void XboxGraphics::publish_visibility(Cpu& cpu, std::ostream& log, uint32_t address, double total, unsigned draws)
{
    const auto samples = uint32_t(uint64_t(total + 0.5));
    cpu.wr64(address, xbox_elapsed_ns());
    cpu.wr32(address + 8, samples);
    cpu.wr32(address + 12, 0);
    if (!reported_visibility || (samples && !reported_visible_samples))
    {
        log << "Xbox GPU completed visibility report with " << samples << " samples from " << draws << " draws.\n" << std::flush;
        reported_visibility = true;
        if (samples) reported_visible_samples = true;
    }
}

void XboxGraphics::create_screen_pipeline(bool replay_depth)
{
    const auto* name = replay_depth ? "xbox_replay_depth" : "xbox_screen";
    auto vertex = load_shader(device, name, SDL_GPU_SHADERSTAGE_VERTEX, 0);
    auto fragment = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, replay_depth ? 3 : 1);
    SDL_GPUSamplerCreateInfo sampler{};
    sampler.min_filter = sampler.mag_filter = SDL_GPU_FILTER_LINEAR;
    sampler.address_mode_u = sampler.address_mode_v = sampler.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    if (!screen_sampler) screen_sampler = SDL_CreateGPUSampler(device, &sampler);
    if (!screen_sampler) throw std::runtime_error(SDL_GetError());
    SDL_GPUColorTargetDescription color{};
    color.format = rgba_target_format;
    SDL_GPUGraphicsPipelineCreateInfo pipeline{};
    pipeline.vertex_shader = vertex.get();
    pipeline.fragment_shader = fragment.get();
    pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pipeline.target_info.color_target_descriptions = &color;
    pipeline.target_info.num_color_targets = 1;
    auto& handle = replay_depth ? replay_depth_pipeline : screen_pipeline;
    handle = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
    if (!handle) throw std::runtime_error(SDL_GetError());
}

void XboxGraphics::meter_scene(SDL_GPUTexture* source, unsigned width, unsigned height, bool extended_srgb)
{
    if (!histogram)
    {
        SDL_GPUComputePipelineCreateInfo info{};
        info.num_readwrite_storage_buffers = 1;
        info.threadcount_x = 128;
        info.threadcount_y = info.threadcount_z = 1;
        clear_histogram = take_prewarmed_compute("exposure_histogram_clear");
        if (!clear_histogram) clear_histogram = load_compute(device, "exposure_histogram_clear", info);
        info.num_samplers = info.num_uniform_buffers = 1;
        info.threadcount_x = info.threadcount_y = 16;
        build_histogram = take_prewarmed_compute("exposure_histogram");
        if (!build_histogram) build_histogram = load_compute(device, "exposure_histogram", info);
        SDL_GPUBufferCreateInfo buf{};
        buf.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
        buf.size = 128u * sizeof(uint32_t);
        histogram = SDL_CreateGPUBuffer(device, &buf);
        if (!histogram) throw std::runtime_error(SDL_GetError());
    }
    auto* cmd = draw_commands();
    SDL_GPUStorageBufferReadWriteBinding bins{histogram, false};
    for (auto* pipeline : {clear_histogram, build_histogram})
    {
        auto* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &bins, 1);
        if (!pass) throw std::runtime_error(SDL_GetError());
        SDL_BindGPUComputePipeline(pass, pipeline);
        if (pipeline == clear_histogram) SDL_DispatchGPUCompute(pass, 1, 1, 1);
        else
        {
            const SDL_GPUTextureSamplerBinding input{source, point_sampler()};
            SDL_BindGPUComputeSamplers(pass, 0, &input, 1);
            // 4x4 stride at >=1600px (576K samples at 3200x2880) gives identical 128-bin percentiles at 4x speed.
            const unsigned stride = (width >= 1600u || height >= 1600u) ? 4u : 2u;
            const float size[]{float(width), float(height), float(stride), float(extended_srgb)};
            SDL_PushGPUComputeUniformData(cmd, 0, size, sizeof(size));
            SDL_DispatchGPUCompute(pass, ((width + stride - 1u) / stride + 15u) / 16u,
                                   ((height + stride - 1u) / stride + 15u) / 16u, 1);
        }
        SDL_EndGPUComputePass(pass);
    }
}

SDL_GPUTexture* XboxGraphics::build_bloom_pyramid(SDL_GPUTexture* source, unsigned width, unsigned height, SDL_GPUTexture* exposure)
{
    const auto ensure_pipeline = [&](SceneFilter& filter, const char* name, unsigned samplers)
    {
        if (filter.pipeline) return;
        filter.pipeline = take_prewarmed_graphics(filter_pipeline_key(name, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1));
        if (filter.pipeline) return;
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1);
        SDL_GPUColorTargetDescription color{};
        color.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs.get();
        info.fragment_shader = fs.get();
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.target_info.color_target_descriptions = &color;
        info.target_info.num_color_targets = 1;
        filter.pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (!filter.pipeline) throw std::runtime_error(SDL_GetError());
    };
    ensure_pipeline(bloom_extract, "bloom_extract", 2);
    ensure_pipeline(bloom_filter, "bloom_filter", 2);

    std::array<std::array<unsigned, 2>, 6> sizes{};
    // Cap bloom pyramid base at <= 960px on the long edge (matching DoF's working cap) so
    // 4K/5K outputs don't waste bandwidth running a 6-level Gaussian pyramid at 1600x1440+.
    unsigned w = (std::max)(1u, (width + 1u) / 2u);
    unsigned h = (std::max)(1u, (height + 1u) / 2u);
    const unsigned long_edge = (std::max)(w, h);
    if (long_edge > 960u)
    {
        const double scale = 960.0 / double(long_edge);
        w = (std::max)(1u, unsigned(std::lround(double(w) * scale)));
        h = (std::max)(1u, unsigned(std::lround(double(h) * scale)));
    }
    sizes[0] = {w, h};
    for (size_t i = 1; i < sizes.size(); ++i)
    {
        w = (std::max)(1u, (w + 1u) / 2u);
        h = (std::max)(1u, (h + 1u) / 2u);
        sizes[i] = {w, h};
    }
    if (!bloom_down[0] || bloom_width != width || bloom_height != height)
    {
        for (auto*& texture : bloom_down)
        {
            if (texture) SDL_ReleaseGPUTexture(device, texture);
            texture = nullptr;
        }
        for (auto*& texture : bloom_up)
        {
            if (texture) SDL_ReleaseGPUTexture(device, texture);
            texture = nullptr;
        }
        for (size_t i = 0; i < bloom_down.size(); ++i)
        {
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
            desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            desc.width = sizes[i][0];
            desc.height = sizes[i][1];
            desc.layer_count_or_depth = desc.num_levels = 1;
            bloom_down[i] = SDL_CreateGPUTexture(device, &desc);
            if (!bloom_down[i]) throw std::runtime_error(SDL_GetError());
            if (i < bloom_up.size())
            {
                bloom_up[i] = SDL_CreateGPUTexture(device, &desc);
                if (!bloom_up[i]) throw std::runtime_error(SDL_GetError());
            }
        }
        bloom_width = width;
        bloom_height = height;
    }

    auto* cmd = draw_commands();
    const auto draw = [&](SDL_GPUGraphicsPipeline* pipeline, SDL_GPUTexture* target,
                          SDL_GPUTexture* first, SDL_GPUTexture* second,
                          unsigned src_w, unsigned src_h, float mode, unsigned samplers)
    {
        SDL_GPUColorTargetInfo dst{};
        dst.texture = target;
        dst.load_op = SDL_GPU_LOADOP_DONT_CARE;
        dst.store_op = SDL_GPU_STOREOP_STORE;
        dst.cycle = false;
        auto* pass = SDL_BeginGPURenderPass(cmd, &dst, 1, nullptr);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        SDL_BindGPUGraphicsPipeline(pass, pipeline);
        const SDL_GPUTextureSamplerBinding inputs[]{
            {first, screen_sampler},
            {second, pipeline == bloom_extract.pipeline ? point_sampler() : screen_sampler}};
        SDL_BindGPUFragmentSamplers(pass, 0, inputs, samplers);
        const float params[]{1.f / float(src_w), 1.f / float(src_h), mode, 0.f};
        SDL_PushGPUFragmentUniformData(cmd, 0, params, sizeof(params));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
    };

    draw(bloom_extract.pipeline, bloom_down[0], source, exposure ? exposure : source,
         sizes[0][0] * 2u, sizes[0][1] * 2u, exposure ? 1.f : 0.f, 2);
    for (size_t i = 1; i < bloom_down.size(); ++i)
        draw(bloom_filter.pipeline, bloom_down[i], bloom_down[i - 1], bloom_down[i - 1],
             sizes[i - 1][0], sizes[i - 1][1], 0.f, 2);
    SDL_GPUTexture* blurred = bloom_down.back();
    for (int i = int(bloom_down.size()) - 2; i >= 0; --i)
    {
        draw(bloom_filter.pipeline, bloom_up[size_t(i)], blurred, bloom_down[size_t(i)],
             sizes[size_t(i + 1)][0], sizes[size_t(i + 1)][1], 1.f, 2);
        blurred = bloom_up[size_t(i)];
    }
    return blurred;
}

XboxGraphics::DofState XboxGraphics::resolve_scene_dof(SDL_GPUTexture* source, bool parked) const
{
    if (interp.photo_active && photo_mode)
    {
        const auto ps = photo_mode->render_state();
        if (ps.dof_mode == sgt::host::PhotoDofMode::off)
        {
            return {};
        }
        float focus_m = ps.focus_distance;
        if (ps.dof_mode == sgt::host::PhotoDofMode::auto_car)
        {
            float car_z = 0.f;
            if (curr_car_worlds[0].valid && current_camera.valid)
            {
                const auto& w = curr_car_worlds[0].world;
                const auto& v = current_camera.view;
                const float vz = std::abs(w[12] * v[2] + w[13] * v[6] + w[14] * v[10] + v[14]);
                if (std::isfinite(vz) && vz > 0.25f && vz < 500.f)
                {
                    car_z = vz;
                }
            }
            else if (player_car_dof_target == source && player_car_dof_z > 0.25f)
            {
                car_z = player_car_dof_z;
            }
            if (car_z > 0.4f)
            {
                focus_m = car_z;
            }
        }
        const float d = std::clamp(focus_m, 0.5f, 150.0f);
        const float fstop = std::clamp(ps.aperture_fstop, 1.4f, 16.0f);
        const float aperture_norm = 1.4f / fstop; // 1.0 at f/1.4, 0.5 at f/2.8, 0.0875 at f/16
        const float inv_focus = 1.0f / d;
        // Scale focal band width smoothly with f-stop: tight portrait slice at f/1.4, deep focus at f/16.
        const float base_half = (ps.dof_mode == sgt::host::PhotoDofMode::auto_car) ? 0.018f : 0.009f;
        const float inv_half = base_half / (std::max)(aperture_norm, 0.05f);
        const float near_m = 1.0f / (inv_focus + inv_half);
        const float far_m = (inv_focus > inv_half * 1.06f) ? (1.0f / (inv_focus - inv_half)) : (d * 8.0f);
        const float radius_scale = std::clamp(aperture_norm * 1.65f * ps.bokeh_intensity, 0.08f, 2.6f);
        const float near_scale = (ps.dof_mode == sgt::host::PhotoDofMode::auto_car) ? 0.45f : 0.85f;
        return {true, near_m, far_m, near_scale, radius_scale};
    }

    if (pending_dof.active)
    {
        // Widen the original Xbox replay DoF focal band by 3x so the focused car and nearby
        // track remain tack-sharp while distant scenery still resolves into smooth bokeh.
        const float near_m = (std::max)(pending_dof.near_focus, 0.1f);
        const float far_m = (std::max)(pending_dof.far_focus, near_m + 0.5f);
        const float inv_mid = 0.5f * (1.f / near_m + 1.f / far_m);
        const float inv_half = (std::max)(0.5f * (1.f / near_m - 1.f / far_m), 1e-5f);
        const float wide_half = inv_half * 3.0f;
        const float wide_near = 1.f / (inv_mid + wide_half);
        const float wide_far = (inv_mid > wide_half * 1.08f) ? (1.f / (inv_mid - wide_half)) : (far_m * 3.0f);
        return {true, wide_near, wide_far, pending_dof.near_scale * 0.60f, pending_dof.radius_scale * 0.80f};
    }

    float car_z = (player_car_dof_target == source && player_car_dof_z > 0.25f) ? player_car_dof_z : 0.f;
    if (interp.replaying && curr_car_worlds[0].valid && current_camera.valid)
    {
        const auto& w = curr_car_worlds[0].world;
        const auto& v = current_camera.view;
        const float vz = std::abs(w[12] * v[2] + w[13] * v[6] + w[14] * v[10] + v[14]);
        if (std::isfinite(vz) && vz > 0.25f && vz < 500.f)
        {
            car_z = vz;
        }
    }

    if (parked)
    {
        if (car_z <= 0.5f)
        {
            return {};
        }
        // Studio / garage depth of field: keep the entire car, floor, and immediate
        // surroundings tack-sharp (near_scale = 0) and softly defocus the studio backdrop.
        const float far_m = (std::max)(car_z * 3.3f, car_z + 10.f);
        const float near_m = far_m * 0.36f;
        return {true, near_m, far_m, 0.0f, 0.65f};
    }

    if (car_z >= 2.2f)
    {
        // Chase / exterior / orbit driving camera: keep the car, road, corners, and rival cars
        // completely sharp (0..180m+) so only distant horizon scenery gently softens.
        const float far_m = (std::max)(car_z * 28.0f, 180.f);
        const float near_m = far_m * 0.42f;
        return {true, near_m, far_m, 0.0f, 0.32f};
    }

    // Hood / bumper camera: keep the entire track ahead tack-sharp out to 220m (near_scale = 0)
    // and softly defocus only far background scenery and horizon.
    return {true, 92.f, 220.f, 0.0f, 0.30f};
}

SDL_GPUTexture* XboxGraphics::apply_depth_of_field(SDL_GPUTexture* input, SDL_GPUTexture* depth,
                                                   const std::array<float, 4>& depth_proj,
                                                   const std::array<float, 4>& jitter_uv,
                                                   const DofState& dof,
                                                   unsigned width, unsigned height,
                                                   SDL_GPUTexture* out_target)
{
    const auto ensure_pipeline = [&](SceneFilter& filter, const char* name, SDL_GPUTextureFormat fmt,
                                     unsigned samplers, unsigned num_targets)
    {
        if (filter.pipeline) return;
        filter.pipeline = take_prewarmed_graphics(filter_pipeline_key(name, fmt, num_targets));
        if (filter.pipeline) return;
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1);
        SDL_GPUColorTargetDescription colors[2]{};
        colors[0].format = fmt;
        colors[1].format = fmt;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs.get();
        info.fragment_shader = fs.get();
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.target_info.color_target_descriptions = colors;
        info.target_info.num_color_targets = num_targets;
        filter.pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (!filter.pipeline) throw std::runtime_error(SDL_GetError());
    };
    const auto ensure_tex = [&](SDL_GPUTexture*& tex, unsigned& cur_w, unsigned& cur_h,
                                unsigned w, unsigned h, SDL_GPUTextureFormat fmt)
    {
        if (tex && cur_w == w && cur_h == h) return;
        if (tex) SDL_ReleaseGPUTexture(device, tex);
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = fmt;
        desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        desc.width = cur_w = w;
        desc.height = cur_h = h;
        desc.layer_count_or_depth = desc.num_levels = 1;
        tex = SDL_CreateGPUTexture(device, &desc);
        if (!tex) throw std::runtime_error(SDL_GetError());
    };

    // Cap DoF working resolution at half-1080p (<= 960x540 aspect-preserving) so 4x/5x
    // supersampling doesn't waste fill-rate on a low-frequency optical blur; sharp pixels
    // are always composited at 100% full native resolution from `input`.
    unsigned half_w = (std::max)(1u, (width + 1u) / 2u);
    unsigned half_h = (std::max)(1u, (height + 1u) / 2u);
    if (half_w > 960u || half_h > 540u)
    {
        const float down = (std::min)(960.f / float(half_w), 540.f / float(half_h));
        half_w = (std::max)(1u, unsigned(std::lround(float(half_w) * down)));
        half_h = (std::max)(1u, unsigned(std::lround(float(half_h) * down)));
    }
    const bool near_active = dof.near_scale > 0.001f;

    if (near_active)
    {
        ensure_pipeline(dof_prefilter, "dof_prefilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 2);
        ensure_pipeline(dof_dilate_h, "dof_dilate", SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, 2, 1);
        ensure_pipeline(dof_bokeh, "dof_bokeh", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 3, 2);
        ensure_pipeline(dof_postfilter, "dof_postfilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 2);
    }
    else
    {
        ensure_pipeline(dof_prefilter_far, "dof_prefilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 1);
        ensure_pipeline(dof_bokeh_far, "dof_bokeh_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1);
        ensure_pipeline(dof_postfilter_far, "dof_postfilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1);
    }
    ensure_pipeline(dof_composite, "dof_composite", rgba_target_format, 4, 1);

    unsigned dummy_w = dof_prefilter.width, dummy_h = dof_prefilter.height;
    ensure_tex(dof_prefilter.output, dof_prefilter.width, dof_prefilter.height, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    dummy_w = dof_bokeh.width; dummy_h = dof_bokeh.height;
    ensure_tex(dof_bokeh.output, dof_bokeh.width, dof_bokeh.height, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    dummy_w = dof_postfilter.width; dummy_h = dof_postfilter.height;
    ensure_tex(dof_postfilter.output, dof_postfilter.width, dof_postfilter.height, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);

    const unsigned quart_w = (std::max)(1u, (half_w + 1u) / 2u);
    const unsigned quart_h = (std::max)(1u, (half_h + 1u) / 2u);
    if (near_active)
    {
        unsigned nw = dof_near_width, nh = dof_near_height;
        ensure_tex(dof_near_pre, nw, nh, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        ensure_tex(dof_dilate_h.output, dof_dilate_h.width, dof_dilate_h.height, quart_w, quart_h, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT);
        ensure_tex(dof_dilate_v.output, dof_dilate_v.width, dof_dilate_v.height, quart_w, quart_h, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT);
        nw = dof_near_width; nh = dof_near_height;
        ensure_tex(dof_near_bokeh, nw, nh, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        nw = dof_near_width; nh = dof_near_height;
        ensure_tex(dof_near_smooth, nw, nh, half_w, half_h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
        dof_near_width = half_w;
        dof_near_height = half_h;
    }

    const float near_m = (std::max)(dof.near_focus, 0.1f);
    const float far_m = (std::max)(dof.far_focus, near_m + 0.5f);
    const float inv_near = 1.f / near_m;
    const float inv_far = 1.f / far_m;
    const float inv_focus = 0.5f * (inv_near + inv_far);
    const float inv_range = (std::max)(0.5f * (inv_near - inv_far), 1e-5f);
    const float max_half_radius = std::clamp(float(half_h) * 0.015f, 4.f, 12.f) * dof.radius_scale;

    struct DofUniforms
    {
        std::array<float, 4> dimensions;
        std::array<float, 4> focus_params;
        std::array<float, 4> projection;
        std::array<float, 4> jitter_and_dir;
    };
    DofUniforms cb{};
    cb.dimensions = {float(width), float(height), float(half_w), float(half_h)};
    cb.focus_params = {inv_focus, inv_range, max_half_radius, float(half_h) / float(half_w)};
    cb.projection = depth_proj;
    cb.jitter_and_dir = {jitter_uv[0], jitter_uv[1], near_active ? dof.near_scale : 0.f, 0.f};

    auto* cmd = draw_commands();
    const auto run_pass = [&](SDL_GPUGraphicsPipeline* pipe, SDL_GPUTexture* t0, SDL_GPUTexture* t1,
                              const SDL_GPUTextureSamplerBinding* bindings, unsigned binding_count,
                              const DofUniforms& uniforms)
    {
        SDL_GPUColorTargetInfo targets[2]{};
        targets[0].texture = t0;
        targets[0].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[0].store_op = SDL_GPU_STOREOP_STORE;
        targets[1].texture = t1;
        targets[1].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[1].store_op = SDL_GPU_STOREOP_STORE;
        auto* pass = SDL_BeginGPURenderPass(cmd, targets, t1 ? 2u : 1u, nullptr);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        SDL_BindGPUGraphicsPipeline(pass, pipe);
        SDL_BindGPUFragmentSamplers(pass, 0, bindings, binding_count);
        SDL_PushGPUFragmentUniformData(cmd, 0, &uniforms, sizeof(uniforms));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
    };

    if (near_active)
    {
        // Full near + far optical bokeh path (replays with foreground + background blur).
        const SDL_GPUTextureSamplerBinding prefilter_inputs[]{{input, screen_sampler}, {depth, point_sampler()}};
        run_pass(dof_prefilter.pipeline, dof_prefilter.output, dof_near_pre, prefilter_inputs, 2, cb);

        DofUniforms dilate_h_cb = cb;
        dilate_h_cb.jitter_and_dir = {0.f, 0.f, 1.f / float(quart_w), 0.f};
        const SDL_GPUTextureSamplerBinding dilate_h_inputs[]{{dof_near_pre, screen_sampler}, {dof_prefilter.output, screen_sampler}};
        run_pass(dof_dilate_h.pipeline, dof_dilate_h.output, nullptr, dilate_h_inputs, 2, dilate_h_cb);

        DofUniforms dilate_v_cb = cb;
        dilate_v_cb.jitter_and_dir = {1.f, 0.f, 0.f, 1.f / float(quart_h)};
        const SDL_GPUTextureSamplerBinding dilate_v_inputs[]{{dof_dilate_h.output, screen_sampler}, {dof_dilate_h.output, screen_sampler}};
        run_pass(dof_dilate_h.pipeline, dof_dilate_v.output, nullptr, dilate_v_inputs, 2, dilate_v_cb);

        const SDL_GPUTextureSamplerBinding bokeh_inputs[]{{dof_prefilter.output, screen_sampler}, {dof_near_pre, screen_sampler}, {dof_dilate_v.output, screen_sampler}};
        run_pass(dof_bokeh.pipeline, dof_bokeh.output, dof_near_bokeh, bokeh_inputs, 3, cb);

        const SDL_GPUTextureSamplerBinding post_inputs[]{{dof_bokeh.output, screen_sampler}, {dof_near_bokeh, screen_sampler}};
        run_pass(dof_postfilter.pipeline, dof_postfilter.output, dof_near_smooth, post_inputs, 2, cb);

        const SDL_GPUTextureSamplerBinding comp_inputs[]{{input, point_sampler()}, {depth, point_sampler()}, {dof_postfilter.output, screen_sampler}, {dof_near_smooth, screen_sampler}};
        run_pass(dof_composite.pipeline, out_target, nullptr, comp_inputs, 4, cb);
    }
    else
    {
        // Far-only fast path (live racing, Showroom, My Garage): skips dilation passes
        // and all near-field MRT writes/reads.
        const SDL_GPUTextureSamplerBinding prefilter_inputs[]{{input, screen_sampler}, {depth, point_sampler()}};
        run_pass(dof_prefilter_far.pipeline, dof_prefilter.output, nullptr, prefilter_inputs, 2, cb);

        const SDL_GPUTextureSamplerBinding bokeh_inputs[]{{dof_prefilter.output, screen_sampler}};
        run_pass(dof_bokeh_far.pipeline, dof_bokeh.output, nullptr, bokeh_inputs, 1, cb);

        const SDL_GPUTextureSamplerBinding post_inputs[]{{dof_bokeh.output, screen_sampler}};
        run_pass(dof_postfilter_far.pipeline, dof_postfilter.output, nullptr, post_inputs, 1, cb);

        const SDL_GPUTextureSamplerBinding comp_inputs[]{{input, point_sampler()}, {depth, point_sampler()}, {dof_postfilter.output, screen_sampler}, {dof_postfilter.output, screen_sampler}};
        run_pass(dof_composite.pipeline, out_target, nullptr, comp_inputs, 4, cb);
    }

    return out_target;
}

// Ensure persistent GPU resources exist for the Stage Lighting + Live Sky IBL buffer.
// Layout matches `shaders/xbox_stage_ibl.hlsli` (8 x float4 = 128 bytes):
//   [0..3] updated on GPU by `xbox_sky_ibl.comp.hlsl` (skyZenith, skyHorizon, skySunDir, skyGround)
//   [4..7] uploaded from CPU `stage_lighting` (sunEyeDir, sunDiffuseLin, sunSpecularLin, viewUpEye)
void XboxGraphics::ensure_stage_ibl_resources()
{
    bool created_buffer = false;
    if (!stage_ibl_buffer)
    {
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                     SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                     SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = 10 * 4 * sizeof(float);
        stage_ibl_buffer = SDL_CreateGPUBuffer(device, &info);
        if (!stage_ibl_buffer) throw std::runtime_error(SDL_GetError());
        created_buffer = true;
    }
    if (!stage_ibl_zero_buffer)
    {
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        info.size = 10 * 4 * sizeof(float);
        stage_ibl_zero_buffer = SDL_CreateGPUBuffer(device, &info);
        if (!stage_ibl_zero_buffer) throw std::runtime_error(SDL_GetError());
        created_buffer = true;
    }
    if (!stage_ibl_upload)
    {
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        info.size = 256;
        stage_ibl_upload = SDL_CreateGPUTransferBuffer(device, &info);
        if (!stage_ibl_upload) throw std::runtime_error(SDL_GetError());
    }
    bool created_dummy_cube = false;
    if (!dummy_ibl_cube)
    {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_CUBE;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        info.width = info.height = 1;
        info.layer_count_or_depth = 6;
        info.num_levels = 1;
        dummy_ibl_cube = SDL_CreateGPUTexture(device, &info);
        if (!dummy_ibl_cube) throw std::runtime_error(SDL_GetError());
        created_dummy_cube = true;
    }
    if (!stage_env_sampler)
    {
        SDL_GPUSamplerCreateInfo sinfo{};
        sinfo.min_filter = sinfo.mag_filter = SDL_GPU_FILTER_LINEAR;
        sinfo.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        sinfo.address_mode_u = sinfo.address_mode_v = sinfo.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        stage_env_sampler = SDL_CreateGPUSampler(device, &sinfo);
        if (!stage_env_sampler) throw std::runtime_error(SDL_GetError());
    }
    if (created_buffer || created_dummy_cube)
    {
        last_gpu_pass = "stage_ibl_init";
        end_mesh_pass();
        void* mapped = SDL_MapGPUTransferBuffer(device, stage_ibl_upload, true);
        if (!mapped) throw std::runtime_error(SDL_GetError());
        std::memset(mapped, 0, 256);
        SDL_UnmapGPUTransferBuffer(device, stage_ibl_upload);
        auto* cmd = draw_commands();
        auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
        if (!copy_pass)
        {
            cancel_draws();
            throw std::runtime_error(SDL_GetError());
        }
        if (created_buffer)
        {
            const SDL_GPUTransferBufferLocation src{stage_ibl_upload, 0};
            const SDL_GPUBufferRegion dst{stage_ibl_buffer, 0, 10 * 4 * sizeof(float)};
            const SDL_GPUBufferRegion dst_zero{stage_ibl_zero_buffer, 0, 10 * 4 * sizeof(float)};
            SDL_UploadToGPUBuffer(copy_pass, &src, &dst, false);
            SDL_UploadToGPUBuffer(copy_pass, &src, &dst_zero, false);
        }
        if (created_dummy_cube)
        {
            SDL_GPUTextureTransferInfo from{};
            from.transfer_buffer = stage_ibl_upload;
            from.pixels_per_row = 64; // 64 * 4B = 256B D3D12 row pitch alignment.
            from.rows_per_layer = 1;
            for (Uint32 face = 0; face < 6; ++face)
            {
                SDL_GPUTextureRegion to{};
                to.texture = dummy_ibl_cube;
                to.layer = face;
                to.w = to.h = to.d = 1;
                SDL_UploadToGPUTexture(copy_pass, &from, &to, false);
            }
        }
        SDL_EndGPUCopyPass(copy_pass);
    }
}

void XboxGraphics::upload_stage_lighting(bool seed_sky)
{
    last_gpu_pass = "stage_lighting";
    ensure_stage_ibl_resources();
    end_mesh_pass();
    const uint32_t flags = (stage_lighting.valid ? 1u : 0u) |
                           ((use_mirror && stage_lighting.from_course_table) ? 2u : 0u) |
                           (stage_lighting.is_night ? 4u : 0u) |
                           (stage_lighting.from_course_table ? 8u : 0u);
    std::array<std::array<float, 4>, 10> payload{};
    if (seed_sky)
    {
        const auto& sky = stage_lighting.fallback_sky_linear;
        const auto& gnd = stage_lighting.fallback_ground_linear;
        const float sky_luma = xbox_stage_lighting_detail::luma_rgb(sky);
        payload[0] = {sky[0], sky[1], sky[2], sky_luma};
        payload[1] = {sky[0], sky[1], sky[2], sky_luma};
        payload[2] = {sky[0], sky[1], sky[2], 0.0f};
        payload[3] = {gnd[0], gnd[1], gnd[2], 0.0f};
        stage_ibl_seeded = true;
    }
    payload[4] = {stage_lighting.sun_eye_dir[0], stage_lighting.sun_eye_dir[1], stage_lighting.sun_eye_dir[2], stage_lighting.sun_strength};
    payload[5] = {stage_lighting.sun_diffuse_linear[0], stage_lighting.sun_diffuse_linear[1], stage_lighting.sun_diffuse_linear[2], stage_lighting.direct_share};
    payload[6] = {stage_lighting.sun_specular_linear[0], stage_lighting.sun_specular_linear[1], stage_lighting.sun_specular_linear[2], stage_lighting.shadow_strength};
    payload[7] = {stage_lighting.view_up_eye[0], stage_lighting.view_up_eye[1], stage_lighting.view_up_eye[2], float(flags)};
    payload[8] = {stage_lighting.view_right_eye[0], stage_lighting.view_right_eye[1], stage_lighting.view_right_eye[2], has_live_stage_env_cube() ? 1.0f : 0.0f};
    payload[9] = {stage_lighting.view_fwd_eye[0], stage_lighting.view_fwd_eye[1], stage_lighting.view_fwd_eye[2], 0.0f};

    const uint32_t byte_offset = seed_sky ? 0u : uint32_t(4 * 4 * sizeof(float));
    const uint32_t byte_size = seed_sky ? uint32_t(10 * 4 * sizeof(float)) : uint32_t(6 * 4 * sizeof(float));
    void* mapped = SDL_MapGPUTransferBuffer(device, stage_ibl_upload, true);
    if (!mapped) throw std::runtime_error(SDL_GetError());
    std::memcpy(mapped, reinterpret_cast<const uint8_t*>(payload.data()) + byte_offset, byte_size);
    SDL_UnmapGPUTransferBuffer(device, stage_ibl_upload);

    auto* cmd = draw_commands();
    auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
    if (!copy_pass)
    {
        cancel_draws();
        throw std::runtime_error(SDL_GetError());
    }
    const SDL_GPUTransferBufferLocation src{stage_ibl_upload, 0};
    const SDL_GPUBufferRegion dst{stage_ibl_buffer, byte_offset, byte_size};
    SDL_UploadToGPUBuffer(copy_pass, &src, &dst, false);
    SDL_EndGPUCopyPass(copy_pass);
}

void XboxGraphics::update_stage_sky_ibl(SDL_GPUTexture* scene_color, SDL_GPUTexture* depth_tex, bool race_depth,
                                        const std::array<float, 4>& clip_zw, unsigned motion_w, unsigned motion_h)
{
    ensure_stage_ibl_resources();
    if (!sky_ibl_pipeline)
    {
        sky_ibl_pipeline = take_prewarmed_compute("xbox_sky_ibl");
        if (!sky_ibl_pipeline)
        {
            SDL_GPUComputePipelineCreateInfo info{};
            info.num_samplers = 3;
            info.num_readwrite_storage_buffers = 1;
            info.num_uniform_buffers = 1;
            info.threadcount_x = 64;
            info.threadcount_y = info.threadcount_z = 1;
            sky_ibl_pipeline = load_compute(device, "xbox_sky_ibl", info);
        }
    }
    if (!screen_pipeline) create_screen_pipeline();
    const uint64_t effective_guest_frame = interp.replaying ? interp.replay_guest_frame : guest_frame;
    const uint64_t env_cube_age = effective_guest_frame >= active_stage_env_cube_frame
        ? (effective_guest_frame - active_stage_env_cube_frame)
        : (active_stage_env_cube_frame - effective_guest_frame);
    const bool has_env_cube = active_stage_env_cube != nullptr && env_cube_age <= 30;
    const auto& m = current_camera.projection;
    const float sx = std::copysign(1.f, m[0]);
    const float sy = std::copysign(1.f, m[5]);
    const float sz = std::copysign(1.f, m[11]);
    const uint64_t now_ns = SDL_GetTicksNS();
    const float ibl_dt = stage_ibl_last_update_ns && now_ns > stage_ibl_last_update_ns
        ? std::clamp(float(double(now_ns - stage_ibl_last_update_ns) / 1e9), 0.002f, 0.1f)
        : (1.0f / 60.0f);
    stage_ibl_last_update_ns = now_ns;
    // Hard-reset IBL only on stage/course change or the first frame a stage's 360-degree cubemap arrives;
    // never snap on camera orbit rotations or camera angle cuts within the same stage.
    const bool hard_reset = !stage_ibl_seeded || stage_ibl_reset_pending || (has_env_cube && !stage_ibl_cube_seeded);
    const float blend_alpha = hard_reset ? 1.0f : (1.0f - std::exp(-1.5f * ibl_dt));
    stage_ibl_reset_pending = false;
    if (has_env_cube) stage_ibl_cube_seeded = true;
    std::array<float, 4> mirror_rect{0, 0, 0, 0};
    if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0 && motion_w > 0 && motion_h > 0)
    {
        mirror_rect = {float(frame_mirror_view.x) / float(motion_w), float(frame_mirror_view.y) / float(motion_h),
                       float(frame_mirror_view.x + frame_mirror_view.w) / float(motion_w), float(frame_mirror_view.y + frame_mirror_view.h) / float(motion_h)};
    }
    const std::array<float, 4> params[]{
        {stage_lighting.sun_world_dir[0], stage_lighting.sun_world_dir[1], stage_lighting.sun_world_dir[2], has_env_cube ? 1.0f : 0.0f},
        {stage_lighting.sun_eye_dir[0] * sx, stage_lighting.sun_eye_dir[1] * sy, stage_lighting.sun_eye_dir[2] * sz, blend_alpha},
        {stage_lighting.fallback_sky_linear[0], stage_lighting.fallback_sky_linear[1], stage_lighting.fallback_sky_linear[2], stage_lighting.sun_strength},
        {stage_lighting.fallback_ground_linear[0], stage_lighting.fallback_ground_linear[1], stage_lighting.fallback_ground_linear[2], float(extended_scene_active())},
        mirror_rect,
        {std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), (scene_color && depth_tex && race_depth) ? (display_reversed_depth() ? 2.0f : 1.0f) : 0.0f, stage_lighting.is_night ? 1.0f : 0.0f},
        clip_zw,
        {stage_lighting.view_up_eye[0] * sx, stage_lighting.view_up_eye[1] * sy, stage_lighting.view_up_eye[2] * sz, 0.0f}};

    auto* cmd = draw_commands();
    const SDL_GPUStorageBufferReadWriteBinding output{stage_ibl_buffer, false};
    auto* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &output, 1);
    if (!pass)
    {
        cancel_draws();
        throw std::runtime_error(SDL_GetError());
    }
    SDL_BindGPUComputePipeline(pass, sky_ibl_pipeline);
    const SDL_GPUTextureSamplerBinding inputs[]{
        {has_env_cube ? active_stage_env_cube : dummy_ibl_cube, screen_sampler},
        {scene_color, screen_sampler},
        {depth_tex, point_sampler()}};
    SDL_BindGPUComputeSamplers(pass, 0, inputs, 3);
    SDL_PushGPUComputeUniformData(cmd, 0, params, sizeof(params));
    SDL_DispatchGPUCompute(pass, 1, 1, 1);
    SDL_EndGPUComputePass(pass);
}

void XboxGraphics::record_radial_wheel_hub(unsigned slot, uint32_t motion_layer, float delta_spin,
                                           const std::array<float, 16>& mv,
                                           const std::array<float, 4>& curr_uv0, const std::array<float, 4>& curr_uv1,
                                           const std::array<float, 4>& curr_w,
                                           bool has_prev_uv,
                                           const std::array<float, 4>& prev_uv0, const std::array<float, 4>& prev_uv1,
                                           const std::array<float, 4>& prev_w,
                                           bool has_bounds,
                                           const std::array<float, 3>& local_min, const std::array<float, 3>& local_max)
{
    if (slot >= frame_wheel_hubs.size() || !std::isfinite(delta_spin))
        return;
    auto& hub = frame_wheel_hubs[slot];
    if (!hub.active)
    {
        hub.active = true;
        hub.motion_layer = motion_layer;
        hub.delta_spin = delta_spin;
        hub.model_view = mv;
        hub.curr_uv_row0 = curr_uv0;
        hub.curr_uv_row1 = curr_uv1;
        hub.curr_w_row = curr_w;
        hub.has_prev_uv = has_prev_uv;
        hub.prev_uv_row0 = prev_uv0;
        hub.prev_uv_row1 = prev_uv1;
        hub.prev_w_row = prev_w;
        hub.has_bounds = false;
        hub.local_min = {FLT_MAX, FLT_MAX, FLT_MAX};
        hub.local_max = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    }
    else if (has_prev_uv && !hub.has_prev_uv)
    {
        hub.has_prev_uv = true;
        hub.prev_uv_row0 = prev_uv0;
        hub.prev_uv_row1 = prev_uv1;
        hub.prev_w_row = prev_w;
    }
    if (has_bounds)
    {
        for (int k = 0; k < 3; ++k)
        {
            if (local_min[k] < hub.local_min[k]) hub.local_min[k] = local_min[k];
            if (local_max[k] > hub.local_max[k]) hub.local_max[k] = local_max[k];
        }
        hub.has_bounds = true;
    }
}

// Filter a rendered 3D source before the Xbox composites it with the interface.
// Keep the original surface intact for later draws and guest readback.
void XboxGraphics::sample_scene_camera(Cpu& cpu, bool race)
{
    if (current_camera.valid) return;
    const auto actor = race ? cpu.rd32(0x4aad78) : 0;
    if (race && !actor && cpu.rd32(0x51fc60) == 3u) return;
    // D3DDevice_GetTransform reads adjacent row-vector VIEW and PROJECTION slots.
    const auto dev = cpu.rd32(0x214f88);
    const auto view = dev + 0xc60;
    const auto proj980_addr = dev + 0x980;
    auto& camera = current_camera;
    std::array<float, 16> proj980{};
    for (unsigned i = 0; i < 16; ++i)
    {
        camera.view[i] = cpu.rdf32(view + 4*i);
        camera.projection[i] = cpu.rdf32(view + 64 + 4*i);
        proj980[i] = cpu.rdf32(proj980_addr + 4*i);
    }
    if (!camera.projection[11] || camera.projection[15]) return;
    camera.tick_rate = cpu.rd32(0x4e4320);
    camera.proj980 = proj980;
    camera.actor = actor;
    camera.mode = actor ? cpu.rd32(actor + 0x770) : 0;
    camera.slot = actor ? cpu.rd32(actor + 0x774) : 0;
    camera.width = surface_clip.w;
    camera.height = surface_clip.h;
    camera.view_det = matrix_det3(camera.view);
    camera.valid = true;
    // Sample authoritative per-stage lighting from guest RAM and push to GPU StageIbl buffer.
    stage_lighting = read_xbox_stage_lighting(cpu, &camera.view);
    const bool stage_changed = !stage_ibl_seeded || stage_lighting.scene_id != stage_ibl_last_scene ||
                               stage_lighting.course_id != stage_ibl_last_course;
    if (stage_changed)
    {
        active_stage_env_cube = nullptr;
        stage_ibl_last_scene = stage_lighting.scene_id;
        stage_ibl_last_course = stage_lighting.course_id;
        stage_ibl_reset_pending = true;
        stage_ibl_cube_seeded = false;
        stage_ibl_last_update_ns = 0;
    }
    upload_stage_lighting(stage_changed);
    using namespace DirectX;
    const auto matrix = [](const std::array<float, 16>& source) {
        XMFLOAT4X4 m(source.data());
        return XMLoadFloat4x4(&m);
    };
    const auto curr_view_m = matrix(camera.view);
    const auto curr_inv_view_m = XMMatrixInverse(nullptr, curr_view_m);
    if (!XMMatrixIsNaN(curr_inv_view_m) && !XMMatrixIsInfinite(curr_inv_view_m))
    {
        XMFLOAT4X4 inv_v;
        XMStoreFloat4x4(&inv_v, curr_inv_view_m);
        std::memcpy(current_inv_view.data(), &inv_v, sizeof(inv_v));
    }
    else current_inv_view = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    if (race) sample_race_headlights(cpu);
    else sampled_headlights = {};
    const auto curr_vp980_m = curr_view_m * matrix(proj980);
    if (!XMMatrixIsNaN(curr_vp980_m) && !XMMatrixIsInfinite(curr_vp980_m))
    {
        XMFLOAT4X4 vp;
        XMStoreFloat4x4(&vp, curr_vp980_m);
        std::memcpy(current_vp980.data(), &vp, sizeof(vp));
        current_vp980_valid = true;
    }
    const auto& old = previous_camera;
    const auto projection_continuous = [](const std::array<float, 16>& a, const std::array<float, 16>& b)
    {
        if (a == b) return true;
        if (a[11] != b[11] || a[15] != b[15] || a[0] * b[0] <= 0.f || a[5] * b[5] <= 0.f) return false;
        const float dx = std::fabs(a[0] - b[0]) / (std::max)(std::fabs(a[0]), std::fabs(b[0]));
        const float dy = std::fabs(a[5] - b[5]) / (std::max)(std::fabs(a[5]), std::fabs(b[5]));
        if (dx > 0.25f || dy > 0.25f) return false;
        if (std::fabs(a[10] - b[10]) > 0.05f || std::fabs(a[14] - b[14]) > 0.1f) return false;
        if (std::fabs(a[8] - b[8]) > 0.1f || std::fabs(a[9] - b[9]) > 0.1f) return false;
        return true;
    };
    if (!old.valid || old.actor != actor || old.mode != camera.mode || old.slot != camera.slot ||
        old.width != camera.width || old.height != camera.height || !projection_continuous(old.projection, camera.projection))
    {
        if (race) exposure_cut_pending = true;
        return;
    }
    const auto nearly_equal_16 = [](const std::array<float, 16>& a, const std::array<float, 16>& b)
    {
        for (size_t i = 0; i < 16; ++i)
            if (std::fabs(a[i] - b[i]) > 1e-6f) return false;
        return true;
    };
    if (nearly_equal_16(old.view, camera.view) && nearly_equal_16(old.projection, camera.projection))
    {
        camera_continuous = true;
        previous_clip = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        if (current_vp980_valid && previous_vp980_valid)
        {
            const auto static_m = XMMatrixInverse(nullptr, curr_vp980_m) * matrix(previous_vp980);
            if (!XMMatrixIsNaN(static_m) && !XMMatrixIsInfinite(static_m))
            {
                XMFLOAT4X4 s;
                XMStoreFloat4x4(&s, static_m);
                std::memcpy(static_prev_clip.data(), &s, sizeof(s));
                static_prev_clip_valid = true;
            }
        }
        return;
    }
    const auto proj_for_depth = [&](const std::array<float, 16>& p) {
        auto out = p;
        if (display_reversed_depth())
        {
            out[2]  = float(double(p[3])  - double(p[2]));
            out[6]  = float(double(p[7])  - double(p[6]));
            out[10] = float(double(p[11]) - double(p[10]));
            out[14] = float(double(p[15]) - double(p[14]));
        }
        return matrix(out);
    };
    const auto projection = proj_for_depth(camera.projection);
    const auto view_to_old = curr_inv_view_m * matrix(old.view);
    // A discontinuous camera cut has no exposure connecting the two shots.
    if (XMVectorGetX(XMVector3Length(view_to_old.r[3])) > 10.f || XMVectorGetZ(view_to_old.r[2]) < .9f)
    {
        if (race) exposure_cut_pending = true;
        return;
    }
    if (!use_motion_blur && !use_gtao && !use_ssgi && !use_rtgi && !use_ssr && !check_geometry && temporal_provider == "off" && !sgt::host::frame_generation::active() && !interp_recording_active()) return;
    const auto transform = XMMatrixInverse(nullptr, projection) * view_to_old * proj_for_depth(old.projection);
    if (XMMatrixIsNaN(transform) || XMMatrixIsInfinite(transform)) return;
    XMFLOAT4X4 values;
    XMStoreFloat4x4(&values, transform);
    std::memcpy(previous_clip.data(), &values, sizeof(values));
    if (current_vp980_valid && previous_vp980_valid)
    {
        const auto static_m = XMMatrixInverse(nullptr, curr_vp980_m) * matrix(previous_vp980);
        if (!XMMatrixIsNaN(static_m) && !XMMatrixIsInfinite(static_m))
        {
            XMFLOAT4X4 s;
            XMStoreFloat4x4(&s, static_m);
            std::memcpy(static_prev_clip.data(), &s, sizeof(s));
            static_prev_clip_valid = true;
        }
    }
    camera_continuous = camera_moved = true;
}

SDL_GPUComputePipeline* XboxGraphics::take_prewarmed_compute(const std::string& key)
{
    std::lock_guard<std::mutex> lock(warmup_mutex);
    const auto it = prewarmed_compute.find(key);
    if (it == prewarmed_compute.end()) return nullptr;
    auto* pipeline = it->second;
    prewarmed_compute.erase(it);
    return pipeline;
}

SDL_GPUGraphicsPipeline* XboxGraphics::take_prewarmed_graphics(const std::string& key)
{
    std::lock_guard<std::mutex> lock(warmup_mutex);
    const auto it = prewarmed_graphics.find(key);
    if (it == prewarmed_graphics.end()) return nullptr;
    auto* pipeline = it->second;
    prewarmed_graphics.erase(it);
    return pipeline;
}

void XboxGraphics::reap_retired_temporal()
{
    for (auto it = retired_temporal_tasks.begin(); it != retired_temporal_tasks.end();)
    {
        if (it->valid() && it->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            try
            {
                (void)it->get();
            }
            catch (...)
            {
            }
            it = retired_temporal_tasks.erase(it);
        }
        else if (!it->valid())
        {
            it = retired_temporal_tasks.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void XboxGraphics::start_temporal_async(unsigned width, unsigned height)
{
    if (!device || !width || !height || temporal_provider == "off") return;
    const bool rev_z = display_reversed_depth();
    if (pending_temporal &&
        pending_temporal->width == width && pending_temporal->height == height &&
        pending_temporal->provider == temporal_provider &&
        pending_temporal->mode == temporal_mode &&
        pending_temporal->reversed_depth == rev_z)
    {
        return;
    }
    if (pending_temporal && pending_temporal->future.valid())
    {
        retired_temporal_tasks.push_back(std::move(pending_temporal->future));
    }
    pending_temporal.reset();
    reap_retired_temporal();

    SDL_GPUDevice* const gpu = device;
    const std::string provider = temporal_provider;
    const std::string mode = temporal_mode;
    PendingTemporal task{};
    task.width = width;
    task.height = height;
    task.provider = provider;
    task.mode = mode;
    task.reversed_depth = rev_z;
    task.future = std::async(std::launch::async, [gpu, width, height, provider, mode, rev_z]() -> AsyncTemporalResult
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        AsyncTemporalResult result{};
        result.width = width;
        result.height = height;
        result.provider = provider;
        result.mode = mode;
        result.reversed_depth = rev_z;
        try
        {
            result.upscaler = std::make_unique<sgt::host::TemporalUpscaler>(
                gpu, int(width), int(height), true, provider, mode, rev_z, false);
        }
        catch (...)
        {
        }
        return result;
    });
    pending_temporal = std::move(task);
}

void XboxGraphics::start_pipeline_warmup()
{
    if (!device) return;
    stop_background_warmup();
    warmup_cancel.store(false, std::memory_order_release);

    SDL_GPUDevice* const gpu = device;
    const SDL_GPUTextureFormat color_fmt = rgba_target_format;
    const SDL_GPUTextureFormat depth_fmt = SDL_GPUTextureSupportsFormat(
        gpu, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)
        ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT
        : SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    const bool enable_gtao = sgt::host::renderer_gtao(renderer);
    const bool enable_ssgi = sgt::host::renderer_ssgi(renderer);
    const bool enable_ssr = sgt::host::renderer_ssr(renderer);
    const bool enable_shadows = sgt::host::renderer_shadows(renderer);
    const bool enable_shafts = sgt::host::renderer_volumetric_lighting(renderer);
    const bool enable_bloom = use_bloom;
    const bool enable_exposure = use_exposure;
    const bool enable_tonemap = use_tonemap;
    const bool enable_cas = use_cas;
    const bool enable_fxaa = use_fxaa;
    const bool enable_blur = use_motion_blur;
    const bool enable_dof = use_dof;
    const bool enable_temporal = use_mirror && temporal_provider != "off";

    auto jobs = std::make_shared<std::vector<std::function<void()>>>();
    const auto add_compute = [&](const char* name, SDL_GPUComputePipelineCreateInfo info)
    {
        std::string key(name);
        jobs->push_back([this, gpu, key, info]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                auto* p = load_compute(gpu, key.c_str(), info);
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire) || !prewarmed_compute.emplace(key, p).second)
                    SDL_ReleaseGPUComputePipeline(gpu, p);
            }
            catch (...)
            {
            }
        });
    };
    const auto add_filter = [&](const char* name, SDL_GPUTextureFormat format, unsigned samplers,
                                unsigned storage = 0, unsigned num_targets = 1)
    {
        std::string shader_name(name);
        std::string key = filter_pipeline_key(name, format, num_targets);
        jobs->push_back([this, gpu, shader_name, key, format, samplers, storage, num_targets]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                auto vs = load_shader(gpu, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
                auto fs = load_shader(gpu, shader_name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1, storage);
                SDL_GPUColorTargetDescription colors[2]{};
                colors[0].format = format;
                colors[1].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                SDL_GPUGraphicsPipelineCreateInfo pipeline{};
                pipeline.vertex_shader = vs.get();
                pipeline.fragment_shader = fs.get();
                pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                pipeline.target_info.color_target_descriptions = colors;
                pipeline.target_info.num_color_targets = num_targets;
                auto* p = SDL_CreateGPUGraphicsPipeline(gpu, &pipeline);
                if (!p) return;
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire) || !prewarmed_graphics.emplace(key, p).second)
                    SDL_ReleaseGPUGraphicsPipeline(gpu, p);
            }
            catch (...)
            {
            }
        });
    };
    enum class DrawWarmLayout { unpacked_table, static_table, normal, textured };
    const auto add_draw_driver_warm = [&](DrawWarmLayout layout, const char* vs_name, const char* fs_name,
                                          unsigned fs_samplers, unsigned fs_uniforms, unsigned fs_storage,
                                          unsigned num_color_targets, bool spec_out)
    {
        std::string vs_str(vs_name), fs_str(fs_name);
        jobs->push_back([this, gpu, layout, vs_str, fs_str, fs_samplers, fs_uniforms, fs_storage,
                         num_color_targets, spec_out, color_fmt, depth_fmt]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                const bool draw_table_vs = layout == DrawWarmLayout::unpacked_table || layout == DrawWarmLayout::static_table;
                auto vs = load_shader(gpu, vs_str, SDL_GPU_SHADERSTAGE_VERTEX, 0,
                                      draw_table_vs ? 0u : 1u, draw_table_vs ? 2u : 0u);
                auto fs = load_shader(gpu, fs_str, SDL_GPU_SHADERSTAGE_FRAGMENT, fs_samplers, fs_uniforms, fs_storage);
                SDL_GPUVertexAttribute attributes[9]{};
                unsigned num_attributes = 8u;
                uint32_t stride = 8u * 16u;
                if (layout == DrawWarmLayout::static_table)
                {
                    stride = uint32_t(sizeof(StaticVertex));
                    attributes[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(StaticVertex, position)};
                    attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UINT, offsetof(StaticVertex, normal)};
                    attributes[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(StaticVertex, color)};
                    attributes[3] = {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(StaticVertex, secondary)};
                    attributes[4] = {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(StaticVertex, uv)};
                    attributes[5] = {5, 1, SDL_GPU_VERTEXELEMENTFORMAT_UINT, 0};
                    num_attributes = 6u;
                }
                else if (layout == DrawWarmLayout::unpacked_table)
                {
                    for (unsigned i = 0; i < 8; ++i)
                        attributes[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16u};
                    attributes[8] = {8, 1, SDL_GPU_VERTEXELEMENTFORMAT_UINT, 0};
                    num_attributes = 9u;
                }
                else if (layout == DrawWarmLayout::normal)
                {
                    stride = uint32_t(sizeof(NormalVertex));
                    attributes[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(NormalVertex, position)};
                    attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UINT, offsetof(NormalVertex, normal)};
                    attributes[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(NormalVertex, uv)};
                    num_attributes = 3u;
                }
                else
                {
                    for (unsigned i = 0; i < 8; ++i)
                        attributes[i] = {i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, i * 16u};
                    num_attributes = 8u;
                }
                SDL_GPUVertexBufferDescription streams[]{
                    {0, stride, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0},
                    {1, sizeof(uint32_t), SDL_GPU_VERTEXINPUTRATE_INSTANCE, 0}};
                SDL_GPUColorTargetDescription targets[4]{};
                targets[0].format = color_fmt;
                for (unsigned i = 1; i < num_color_targets && i < 4; ++i)
                    targets[i].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
                (void)spec_out;
                SDL_GPUGraphicsPipelineCreateInfo p{};
                p.vertex_shader = vs.get();
                p.fragment_shader = fs.get();
                p.vertex_input_state = {streams, draw_table_vs ? 2u : 1u, attributes, num_attributes};
                p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
                p.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
                p.depth_stencil_state.enable_depth_test = true;
                p.depth_stencil_state.enable_depth_write = true;
                p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
                p.target_info.color_target_descriptions = targets;
                p.target_info.num_color_targets = num_color_targets;
                p.target_info.has_depth_stencil_target = depth_fmt != SDL_GPU_TEXTUREFORMAT_INVALID;
                p.target_info.depth_stencil_format = depth_fmt;
                auto* pipeline = SDL_CreateGPUGraphicsPipeline(gpu, &p);
                if (!pipeline) return;
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire))
                    SDL_ReleaseGPUGraphicsPipeline(gpu, pipeline);
                else
                    driver_warm_pipelines.push_back(pipeline);
            }
            catch (...)
            {
            }
        });
    };

    // Priority 1: heavy 3D draw shaders (heaviest first so parallel compilation finishes ASAP,
    // starting with xbox_unpacked_table + xbox_track_texture_table which is hit during boot).
    add_draw_driver_warm(DrawWarmLayout::unpacked_table, "xbox_unpacked_table", "xbox_track_texture_table", 16, 0, 3, 1, false);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_track_texture_table_ao", 16, 0, 3, 4, true);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_reflections_table_vel", 3, 0, 3, 2, false);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_masked_reflections_table_vel", 4, 0, 3, 2, false);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_reflections_table_ao", 3, 0, 3, 4, true);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_masked_reflections_table_ao", 4, 0, 3, 4, true);
    add_draw_driver_warm(DrawWarmLayout::static_table, "xbox_static_table", "xbox_track_texture_table_vel", 16, 0, 3, 2, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_single_reflection", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_triple_cube", 3, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_single_cube", 1, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_cube_pair", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_textured_three_cubes", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_blended_base_cube", 3, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_detail_reflections", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_planar_reflections", 3, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_planar_pair", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::normal, "xbox_normal", "xbox_textured_three_planar", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_texture_mix", 2, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_four_tap", 4, 1, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_track_textured", 1, 2, 0, 1, false);
    add_draw_driver_warm(DrawWarmLayout::textured, "xbox_textured", "xbox_track_diffuse", 0, 2, 0, 1, false);

    // Priority 2: heaviest post-processing and SSR shaders.
    if (enable_gtao)
    {
        for (unsigned i = 0; i < sgt::host::Cortao::prewarm_pipeline_count; ++i)
        {
            jobs->push_back([this, gpu, i]()
            {
                if (warmup_cancel.load(std::memory_order_acquire)) return;
                try
                {
                    sgt::host::Cortao::prewarm_pipeline(gpu, i);
                }
                catch (...)
                {
                }
            });
        }
        add_filter("xbox_ao_apply", color_fmt, 6, 1);
    }
    if (enable_shadows)
    {
        add_filter("xbox_contact_apply", color_fmt, 11, 1);
        SDL_GPUComputePipelineCreateInfo sss{};
        sss.num_samplers = sss.num_readwrite_storage_textures = sss.num_uniform_buffers = 1;
        sss.threadcount_x = 64;
        sss.threadcount_y = sss.threadcount_z = 1;
        add_compute("screen_space_shadows", sss);
        for (const bool alpha_tested : {false, true})
        {
            jobs->push_back([this, gpu, alpha_tested]()
            {
                if (warmup_cancel.load(std::memory_order_acquire)) return;
                try
                {
                    const char* name = alpha_tested ? "xbox_shadow_depth_alpha" : "xbox_shadow_depth";
                    auto vs = load_shader(gpu, name, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
                    auto fs = load_shader(gpu, name, SDL_GPU_SHADERSTAGE_FRAGMENT, alpha_tested ? 1u : 0u, alpha_tested ? 1u : 0u);
                    SDL_GPUVertexBufferDescription stream{0, uint32_t(sizeof(StaticVertex)), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
                    SDL_GPUVertexAttribute attributes[2]{
                        {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0},
                        {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(StaticVertex, uv)}};
                    SDL_GPUGraphicsPipelineCreateInfo p{};
                    p.vertex_shader = vs.get();
                    p.fragment_shader = fs.get();
                    p.vertex_input_state = {&stream, 1, attributes, alpha_tested ? 2u : 1u};
                    p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                    p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
                    p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
                    p.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
                    p.rasterizer_state.enable_depth_bias = true;
                    p.rasterizer_state.depth_bias_constant_factor = 1.5f;
                    p.rasterizer_state.depth_bias_slope_factor = 2.0f;
                    p.rasterizer_state.depth_bias_clamp = 0.0015f;
                    p.rasterizer_state.enable_depth_clip = false;
                    p.depth_stencil_state.enable_depth_test = true;
                    p.depth_stencil_state.enable_depth_write = true;
                    p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
                    p.target_info.num_color_targets = 0;
                    p.target_info.has_depth_stencil_target = true;
                    p.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
                    auto* pipeline = SDL_CreateGPUGraphicsPipeline(gpu, &p);
                    if (!pipeline) return;
                    std::lock_guard<std::mutex> lock(warmup_mutex);
                    if (warmup_cancel.load(std::memory_order_acquire))
                        SDL_ReleaseGPUGraphicsPipeline(gpu, pipeline);
                    else
                        driver_warm_pipelines.push_back(pipeline);
                }
                catch (...)
                {
                }
            });
        }
    }
    if (enable_ssgi)
    {
        add_filter("xbox_ssgi_trace", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 3);
        add_filter("xbox_ssgi_resolve", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
        add_filter("xbox_ssgi_temporal", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 5);
        add_filter("xbox_ssgi_apply", color_fmt, 6);
    }
    if (enable_ssr)
    {
        for (unsigned i = 0; i < sgt::host::ScreenSpaceReflections::prewarm_pipeline_count; ++i)
        {
            jobs->push_back([this, gpu, i, color_fmt]()
            {
                if (warmup_cancel.load(std::memory_order_acquire)) return;
                try
                {
                    sgt::host::ScreenSpaceReflections::prewarm_pipeline(gpu, i, color_fmt);
                }
                catch (...)
                {
                }
            });
        }
        SDL_GPUComputePipelineCreateInfo ssr_prep{};
        ssr_prep.num_samplers = 6;
        ssr_prep.num_readwrite_storage_textures = 4;
        ssr_prep.num_uniform_buffers = 1;
        ssr_prep.threadcount_x = ssr_prep.threadcount_y = 8;
        ssr_prep.threadcount_z = 1;
        add_compute("xbox_ssr_prepare", ssr_prep);
    }
    if (enable_gtao || enable_shadows || enable_ssgi || enable_ssr)
        add_filter("xbox_ao_geometry", SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 2);
    {
        SDL_GPUComputePipelineCreateInfo ibl{};
        ibl.num_samplers = 3;
        ibl.num_readwrite_storage_buffers = 1;
        ibl.num_uniform_buffers = 1;
        ibl.threadcount_x = 64;
        ibl.threadcount_y = ibl.threadcount_z = 1;
        add_compute("xbox_sky_ibl", ibl);
    }
    if (enable_shafts)
    {
        add_filter("xbox_shafts_trace", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 3);
        add_filter("xbox_shafts_apply", color_fmt, 3, 1);
    }
    add_filter("xbox_headlights_apply", color_fmt, 5, 1);
    if (enable_temporal)
    {
        add_filter("xbox_temporal_output", color_fmt, 2);
        jobs->push_back([this, gpu]()
        {
            if (warmup_cancel.load(std::memory_order_acquire)) return;
            try
            {
                constexpr SDL_GPUTextureFormat formats[]{SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                    SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                    SDL_GPU_TEXTUREFORMAT_R8_UNORM};
                auto vs = load_shader(gpu, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
                auto fs = load_shader(gpu, "xbox_temporal_prepare", SDL_GPU_SHADERSTAGE_FRAGMENT, 3);
                SDL_GPUColorTargetDescription targets[4]{};
                for (unsigned i = 0; i < 4; ++i) targets[i].format = formats[i];
                SDL_GPUGraphicsPipelineCreateInfo pipeline{};
                pipeline.vertex_shader = vs.get();
                pipeline.fragment_shader = fs.get();
                pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                pipeline.target_info.color_target_descriptions = targets;
                pipeline.target_info.num_color_targets = 4;
                auto* p = SDL_CreateGPUGraphicsPipeline(gpu, &pipeline);
                if (!p) return;
                std::lock_guard<std::mutex> lock(warmup_mutex);
                if (warmup_cancel.load(std::memory_order_acquire) ||
                    !prewarmed_graphics.emplace("xbox_temporal_prepare", p).second)
                    SDL_ReleaseGPUGraphicsPipeline(gpu, p);
            }
            catch (...)
            {
            }
        });
    }
    if (enable_blur)
    {
        SDL_GPUComputePipelineCreateInfo mt{};
        mt.num_samplers = 1;
        mt.num_readwrite_storage_textures = 1;
        mt.num_uniform_buffers = 1;
        mt.threadcount_x = mt.threadcount_y = 8;
        mt.threadcount_z = 1;
        add_compute("motion_tile", mt);
        add_filter("motion_neighbor", SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, 1);
        add_filter("xbox_camera_blur", color_fmt, 5);
    }
    if (color_fmt == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT)
    {
        SDL_GPUComputePipelineCreateInfo gt7_cas{};
        gt7_cas.num_samplers = 3;
        gt7_cas.num_readwrite_storage_textures = 1;
        gt7_cas.num_uniform_buffers = 1;
        gt7_cas.threadcount_x = gt7_cas.threadcount_y = 16;
        gt7_cas.threadcount_z = 1;
        add_compute("gt7_cas_fused", gt7_cas);
    }
    if (enable_dof)
    {
        add_filter("dof_prefilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 0, 2);
        add_filter("dof_prefilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
        add_filter("dof_dilate", SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, 2);
        add_filter("dof_bokeh", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 3, 0, 2);
        add_filter("dof_bokeh_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1);
        add_filter("dof_postfilter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2, 0, 2);
        add_filter("dof_postfilter_far", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1);
        add_filter("dof_composite", color_fmt, 4);
    }
    if (enable_blur || enable_gtao || enable_ssgi)
        add_filter("xbox_camera_velocity", SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 1);
    if (enable_exposure)
    {
        SDL_GPUComputePipelineCreateInfo clear_h{};
        clear_h.num_readwrite_storage_buffers = 1;
        clear_h.threadcount_x = 128;
        clear_h.threadcount_y = clear_h.threadcount_z = 1;
        add_compute("exposure_histogram_clear", clear_h);
        SDL_GPUComputePipelineCreateInfo build_h{};
        build_h.num_readwrite_storage_buffers = 1;
        build_h.num_samplers = build_h.num_uniform_buffers = 1;
        build_h.threadcount_x = build_h.threadcount_y = 16;
        build_h.threadcount_z = 1;
        add_compute("exposure_histogram", build_h);
        add_filter("exposure_percentile", SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 0, 1);
        add_filter("exposure_adapt", SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 2);
        if (!enable_tonemap)
            add_filter("exposure_output", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
    }
    if (enable_bloom)
    {
        add_filter("bloom_extract", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
        add_filter("bloom_filter", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
        if (!enable_tonemap)
            add_filter("bloom_composite", SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 2);
    }
    if (enable_tonemap)
        add_filter("gt7_output", color_fmt, 3);
    if (enable_cas)
        add_filter("cas", color_fmt, 1);
    if (enable_fxaa)
        add_filter("fxaa", color_fmt, 1);

    if (jobs->empty()) return;
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned workers = (std::min)(4u, (std::max)(2u, hw ? hw / 2u : 2u));
    auto next_index = std::make_shared<std::atomic<size_t>>(0);
    warmup_threads.reserve(workers);
    for (unsigned w = 0; w < workers; ++w)
    {
        warmup_threads.emplace_back([this, jobs, next_index]()
        {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
            while (!warmup_cancel.load(std::memory_order_acquire))
            {
                const size_t idx = next_index->fetch_add(1, std::memory_order_relaxed);
                if (idx >= jobs->size()) break;
                (*jobs)[idx]();
            }
        });
    }
}

void XboxGraphics::stop_background_warmup()
{
    warmup_cancel.store(true, std::memory_order_release);
    for (auto& worker : warmup_threads)
    {
        if (worker.joinable()) worker.join();
    }
    warmup_threads.clear();

    if (pending_temporal)
    {
        if (pending_temporal->future.valid())
        {
            try
            {
                (void)pending_temporal->future.get();
            }
            catch (...)
            {
            }
        }
        pending_temporal.reset();
    }
    for (auto& f : retired_temporal_tasks)
    {
        if (f.valid())
        {
            try
            {
                (void)f.get();
            }
            catch (...)
            {
            }
        }
    }
    retired_temporal_tasks.clear();

    if (device)
    {
        std::lock_guard<std::mutex> lock(warmup_mutex);
        for (const auto& entry : prewarmed_compute)
            if (entry.second) SDL_ReleaseGPUComputePipeline(device, entry.second);
        prewarmed_compute.clear();
        for (const auto& entry : prewarmed_graphics)
            if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
        prewarmed_graphics.clear();
        for (auto* p : driver_warm_pipelines)
            if (p) SDL_ReleaseGPUGraphicsPipeline(device, p);
        driver_warm_pipelines.clear();
        sgt::host::ScreenSpaceReflections::release_cached_pipelines(device);
        sgt::host::Cortao::release_cached_pipelines(device);
    }
}

bool XboxGraphics::ensure_temporal(unsigned width, unsigned height, std::ostream& log)
{
    constexpr SDL_GPUTextureFormat formats[]{SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT};
    reap_retired_temporal();
    if (width != temporal_width || height != temporal_height || !temporal)
    {
        if (temporal_provider == "off") return false;
        const bool rev_z = display_reversed_depth();
        if (!pending_temporal ||
            pending_temporal->width != width || pending_temporal->height != height ||
            pending_temporal->provider != temporal_provider ||
            pending_temporal->mode != temporal_mode ||
            pending_temporal->reversed_depth != rev_z)
        {
            start_temporal_async(width, height);
        }
        if (!pending_temporal || !pending_temporal->future.valid() ||
            pending_temporal->future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        {
            // Keep the main loop and loading screen responsive while DLSS/FSR/XeSS initializes asynchronously.
            return false;
        }
        auto completed = pending_temporal->future.get();
        pending_temporal.reset();
        if (temporal)
        {
            submit_draws();
            SDL_WaitForGPUIdle(device);
        }
        temporal.reset();
        for (auto*& texture : temporal_textures)
        {
            if (texture) SDL_ReleaseGPUTexture(device, texture);
            texture = nullptr;
        }
        temporal_width = width;
        temporal_height = height;
        temporal_frame = 0;
        last_gpu_pass = "ensure_temporal";
        temporal = std::move(completed.upscaler);
        if (!temporal || !temporal->active())
        {
            log << temporal_provider << " unavailable. Using configured spatial filtering.\n" << std::flush;
            temporal_provider = "off";
            temporal.reset();
            return false;
        }
        for (unsigned i = 0; i < temporal_textures.size(); ++i)
        {
            const bool output = i == 4;
            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = formats[i];
            info.width = output ? width : temporal->render_width();
            info.height = output ? height : temporal->render_height();
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | (output ? SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE : SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
            info.layer_count_or_depth = info.num_levels = 1;
            temporal_textures[i] = SDL_CreateGPUTexture(device, &info);
            if (!temporal_textures[i]) throw std::runtime_error(SDL_GetError());
        }
    }
    return temporal && temporal->active();
}

SDL_GPUTexture* XboxGraphics::reconstruct_scene(SDL_GPUTexture* color, SDL_GPUTexture* depth,
    unsigned width, unsigned height, const std::array<float, 4>& mirror_rect, std::ostream& log,
    const sgt::host::ScreenSpaceReflections::PassCheckpoint& checkpoint)
{
    constexpr SDL_GPUTextureFormat formats[]{SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
        SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT};
    if (!ensure_temporal(width, height, log)) return nullptr;
    if (!temporal_prepare)
    {
        temporal_prepare = take_prewarmed_graphics("xbox_temporal_prepare");
        if (!temporal_prepare)
        {
            auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
            auto fs = load_shader(device, "xbox_temporal_prepare", SDL_GPU_SHADERSTAGE_FRAGMENT, 3);
            SDL_GPUColorTargetDescription targets[4]{};
            for (unsigned i = 0; i < 4; ++i) targets[i].format = formats[i];
            SDL_GPUGraphicsPipelineCreateInfo pipeline{};
            pipeline.vertex_shader = vs.get();
            pipeline.fragment_shader = fs.get();
            pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            pipeline.target_info.color_target_descriptions = targets;
            pipeline.target_info.num_color_targets = 4;
            temporal_prepare = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
            if (!temporal_prepare) throw std::runtime_error(SDL_GetError());
        }
    }
    std::array<float, 2> jitter{};
    if (jitter_frame == guest_frame)
    {
        jitter = current_jitter;
    }
    else
    {
        if (temporal_frame + 1 != guest_frame || !camera_continuous) temporal->reset();
        jitter = temporal->jitter();
    }
    const bool has_velocity = scene_velocity && velocity_depth == depth &&
        ((velocity_width == width && velocity_height == height) ||
         (velocity_width == unsigned(temporal->render_width()) && velocity_height == unsigned(temporal->render_height())));
    const bool dilate_velocity = temporal->provider() == "dlss";
    const std::array<float, 16> identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    struct { std::array<float,16> transform; std::array<float,4> dimensions; std::array<float,4> mirror_rect; } constants{
        camera_continuous ? previous_clip : identity,
        {float(temporal->render_width()), float(temporal->render_height()),
         dilate_velocity ? (display_reversed_depth() ? -1.f : 1.f) : 0.f, has_velocity ? 1.f : 0.f},
        mirror_rect};
    auto* command = draw_commands();
    SDL_GPUColorTargetInfo targets[4]{};
    for (unsigned i = 0; i < 4; ++i)
    {
        targets[i].texture = temporal_textures[i];
        targets[i].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[i].store_op = SDL_GPU_STOREOP_STORE;
        targets[i].cycle = false;
    }
    auto* pass = SDL_BeginGPURenderPass(command, targets, 4, nullptr);
    if (!pass) throw std::runtime_error(SDL_GetError());
    const SDL_GPUTextureSamplerBinding bindings[]{
        {color, point_sampler()},
        {depth, point_sampler()},
        {has_velocity ? scene_velocity : color, point_sampler()}};
    SDL_BindGPUGraphicsPipeline(pass, temporal_prepare);
    SDL_BindGPUFragmentSamplers(pass, 0, bindings, 3);
    SDL_PushGPUFragmentUniformData(command, 0, &constants, sizeof(constants));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    if (checkpoint) command = checkpoint("temporal.prepare");
    const auto& m = current_camera.projection;
    const float fov = 2.f * std::atan(std::abs(m[11] / m[5]));
    float near_z = std::abs(m[10]) > 1e-6f ? std::abs(m[14] / m[10]) : .1f;
    float far_z = std::abs(m[10] - m[11]) > 1e-6f ? std::abs(m[14] / (m[10] - m[11])) : 1000.f;
    if (!(near_z > 0.f) || !(far_z > near_z) || !std::isfinite(near_z) || !std::isfinite(far_z))
    {
        near_z = .1f;
        far_z = 1000.f;
    }
    if (!temporal->evaluate(command, temporal_textures[0], temporal_textures[1], temporal_textures[2],
                            temporal_textures[3], temporal_textures[4], jitter, fov, near_z, far_z))
    {
        log << temporal_provider << " evaluation failed. Using configured spatial filtering.\n" << std::flush;
        temporal_provider = "off";
        return nullptr;
    }
    if (!temporal_frame)
        log << "Xbox scene reconstructed with " << temporal_provider << " " << temporal_mode << ": "
            << temporal->render_width() << "x" << temporal->render_height() << " -> "
            << width << "x" << height << ".\n" << std::flush;
    temporal_frame = guest_frame;
    return temporal_textures[4];
}

SDL_GPUGraphicsPipeline* XboxGraphics::shadow_depth_pipeline(uint32_t stride, uint32_t uv_offset, bool strip, bool alpha_tested)
{
    const uint32_t key = (stride & 0xfffu) | ((uv_offset & 0xfffu) << 12) | (uint32_t(strip) << 24) | (uint32_t(alpha_tested) << 25);
    if (shadow_depth_last_key == key && shadow_depth_last_pipeline)
        return shadow_depth_last_pipeline;
    if (const auto it = shadow_depth_pipelines.find(key); it != shadow_depth_pipelines.end())
    {
        shadow_depth_last_key = key;
        shadow_depth_last_pipeline = it->second;
        return it->second;
    }
    const char* name = alpha_tested ? "xbox_shadow_depth_alpha" : "xbox_shadow_depth";
    auto vs = load_shader(device, name, SDL_GPU_SHADERSTAGE_VERTEX, 0, 1);
    auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, alpha_tested ? 1u : 0u, alpha_tested ? 1u : 0u);
    SDL_GPUVertexBufferDescription stream{0, stride, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    SDL_GPUVertexAttribute attributes[2]{
        {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0},
        {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, uv_offset}};
    SDL_GPUGraphicsPipelineCreateInfo p{};
    p.vertex_shader = vs.get();
    p.fragment_shader = fs.get();
    p.vertex_input_state = {&stream, 1, attributes, alpha_tested ? 2u : 1u};
    p.primitive_type = strip ? SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP : SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    p.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    p.rasterizer_state.enable_depth_bias = true;
    p.rasterizer_state.depth_bias_constant_factor = 1.5f;
    p.rasterizer_state.depth_bias_slope_factor = 2.0f;
    p.rasterizer_state.depth_bias_clamp = 0.0015f;
    p.rasterizer_state.enable_depth_clip = false;
    p.depth_stencil_state.enable_depth_test = true;
    p.depth_stencil_state.enable_depth_write = true;
    p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
    p.target_info.num_color_targets = 0;
    p.target_info.has_depth_stencil_target = true;
    p.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    auto* pipeline = SDL_CreateGPUGraphicsPipeline(device, &p);
    if (!pipeline)
    {
        throw std::runtime_error(std::string(SDL_GetError()) +
            " [shadow_depth stride=" + std::to_string(stride) +
            " uv_off=" + std::to_string(uv_offset) +
            " strip=" + std::to_string(int(strip)) +
            " alpha=" + std::to_string(int(alpha_tested)) + "]");
    }
    shadow_depth_pipelines.emplace(key, pipeline);
    shadow_depth_last_key = key;
    shadow_depth_last_pipeline = pipeline;
    return pipeline;
}

void XboxGraphics::release_course_shadow_cache()
{
    invalidate_interpolation();
    if (course_shadow_cache.opaque_vb) SDL_ReleaseGPUBuffer(device, course_shadow_cache.opaque_vb);
    if (course_shadow_cache.opaque_ib) SDL_ReleaseGPUBuffer(device, course_shadow_cache.opaque_ib);
    if (course_shadow_cache.alpha_vb) SDL_ReleaseGPUBuffer(device, course_shadow_cache.alpha_vb);
    if (course_shadow_cache.alpha_ib) SDL_ReleaseGPUBuffer(device, course_shadow_cache.alpha_ib);
    course_shadow_cache = {};
    rtgi_uploaded_course_revision = 0;
    if (rtgi) rtgi->set_static_course(nullptr);
}

void XboxGraphics::observe_course_draw(Cpu& cpu)
{
    course_renderer_entered = true;
    if ((!use_shadows && !use_shafts && !use_rtgi) || !guest_memory) return;
    if (cpu.rd32(0x5230d0u) != 3u) return;
    build_course_shadow_cache(cpu);
}

void XboxGraphics::build_course_shadow_cache(Cpu& cpu)
{
    const auto readable = [&](uint32_t addr, uint32_t bytes) -> bool
    {
        if (addr < 0x10000u || addr >= 0xf0000000u || uint64_t(addr) + bytes > 0xf0000000ull)
            return false;
        if (addr >= 0x80000000u && addr < 0x84000000u)
        {
            uint32_t checked = 0;
            return uint64_t(addr) + bytes <= 0x84000000ull &&
                   guest_memory->try_dma_address(addr - 0x80000000u, bytes, checked);
        }
        return true;
    };
    const uint32_t obj = cpu.r[1];
    if (!readable(obj + 0x34u, 4u)) return;
    const uint32_t course_id = cpu.rd32(obj + 0x34u);
    if (course_id >= 64u) return;
    const uint32_t course_desc = cpu.rd32(0x447ea8u + course_id * 0x1cu);
    const uint8_t night_flag = cpu.rd8(0x59cf18u);

    // Quick fingerprint of loaded course model slots so course reloads always rebuild cleanly.
    const uint32_t pvs_entry = 0x3e18d0u + course_id * 0x24u;
    const bool pvs_readable = readable(pvs_entry, 0x24u);
    const uint32_t range_array = pvs_readable ? cpu.rd32(pvs_entry) : 0u;
    const uint32_t pvs_grid = pvs_readable ? cpu.rd32(pvs_entry + 4u) : 0u;
    const uint32_t pvs_lists = pvs_readable ? cpu.rd32(pvs_entry + 8u) : 0u;

    // O(64) zero-allocation fast path: if the cached course, night flag, and PVS table pointers
    // match, verify only the 64 sampled guest model slots instead of rescanning the full PVS grid.
    if (course_shadow_cache.valid && course_shadow_cache.course_id == course_id &&
        course_shadow_cache.course_desc == course_desc && course_shadow_cache.night_flag == night_flag &&
        course_shadow_cache.pvs_range_array == range_array && course_shadow_cache.pvs_grid == pvs_grid &&
        course_shadow_cache.pvs_lists == pvs_lists)
    {
        bool unchanged = true;
        for (uint32_t i = 0; i < course_shadow_cache.sample_count; ++i)
        {
            const auto [idx, expected_ptr] = course_shadow_cache.sample_slots[i];
            if (cpu.rd32(0x55d8f8u + idx * 8u) != expected_ptr)
            {
                unchanged = false;
                break;
            }
        }
        if (unchanged) return;
    }

    std::vector<uint32_t> static_model_indices;
    std::unordered_set<uint32_t> seen_models;
    const auto collect_range = [&](uint32_t first, uint32_t last, uint32_t flags)
    {
        // Match 0x2cf90 flags: bit 1 (0x2) = fog-off distant backdrop,
        // bit 2 (0x4) = depth-ALWAYS overlay, bit 3 (0x8) = camera-follow skybox,
        // bit 5 (0x20) = hidden when night_flag != 0.
        // Bit 0 (0x1) marks normal kind-2 course models and must stay enabled.
        if (flags & 0x0eu) return;
        if ((flags & 0x20u) && night_flag != 0u) return;
        if (first > last || last >= 0x8000u) return;
        for (uint32_t idx = first; idx <= last; ++idx)
        {
            if (seen_models.insert(idx).second) static_model_indices.push_back(idx);
        }
    };

    if (pvs_grid && pvs_lists && range_array && readable(pvs_grid, 4u) && readable(pvs_lists, 4u))
    {
        const uint32_t gx = cpu.rd32(pvs_entry + 0x1cu);
        const uint32_t gz = cpu.rd32(pvs_entry + 0x20u);
        int max_sector = 0;
        std::unordered_set<int> sectors;
        if (gx > 0u && gz > 0u && gx <= 512u && gz <= 512u && readable(pvs_grid, gx * gz))
        {
            for (uint32_t i = 0; i < gx * gz; ++i)
            {
                const int8_t s = static_cast<int8_t>(cpu.rd8(pvs_grid + i));
                if (s >= 0)
                {
                    sectors.insert(int(s));
                    if (int(s) > max_sector) max_sector = int(s);
                }
            }
        }
        // Include diagonal/split sub-sectors returned by 0x2c100 for negative grid cells.
        int special_max = 0;
        switch (course_id)
        {
        case 4: case 0x15: special_max = 24; break;
        case 7: case 0x18: special_max = 16; break;
        case 9: case 0x1a: special_max = 17; break;
        case 10: case 0x1b: special_max = 5; break;
        case 0xc: case 0x1d: special_max = 16; break;
        case 0xf: case 0x20: special_max = 16; break;
        case 0x13: special_max = 13; break;
        case 0x14: case 0x22: special_max = 12; break;
        default: break;
        }
        if (special_max > max_sector) max_sector = special_max;
        for (int s = 0; s <= max_sector; ++s) sectors.insert(s);

        std::unordered_set<uint16_t> seen_ranges;
        for (int s : sectors)
        {
            if (!readable(pvs_lists + uint32_t(s) * 4u, 4u)) continue;
            const uint32_t list_ptr = cpu.rd32(pvs_lists + uint32_t(s) * 4u);
            if (!readable(list_ptr, 2u)) continue;
            for (uint32_t k = 0; k < 512u; ++k)
            {
                if (!readable(list_ptr + k * 2u, 2u)) break;
                const int16_t ridx = static_cast<int16_t>(cpu.rd16(list_ptr + k * 2u));
                if (ridx < 0) break;
                if (!seen_ranges.insert(uint16_t(ridx)).second) continue;
                const uint32_t rec = range_array + uint32_t(ridx) * 16u;
                if (!readable(rec, 16u)) continue;
                collect_range(cpu.rd16(rec), cpu.rd16(rec + 2u), cpu.rd32(rec + 12u));
            }
        }
    }
    else if (course_desc && readable(course_desc, 0x30u) && cpu.rd32(course_desc + 0x10u))
    {
        uint32_t group = course_desc + 0x24u;
        for (uint32_t g = 0; g < 64u; ++g)
        {
            if (!readable(group - 0x14u, 4u)) break;
            const uint32_t pu = cpu.rd32(group - 0x14u);
            if (!pu || !readable(pu, 16u)) break;
            for (uint32_t k = 0; k < 512u; ++k)
            {
                const uint32_t rec = pu + k * 16u;
                if (!readable(rec, 16u)) break;
                const uint16_t first = cpu.rd16(rec);
                if (first == 0xffffu) break;
                collect_range(first, cpu.rd16(rec + 2u), cpu.rd32(rec + 12u));
            }
            if (!readable(group + 0x1cu, 4u) || cpu.rd32(group + 0x1cu) == 0u) break;
            group += 0x30u;
        }
    }

    uint64_t fp = 14695981039346656037ull;
    const auto mix = [&](uint64_t v) { fp ^= v; fp *= 1099511628211ull; };
    mix(course_id);
    mix(course_desc);
    mix(night_flag);
    mix(static_model_indices.size());
    std::array<std::pair<uint32_t, uint32_t>, 64> sampled_slots{};
    uint32_t sampled_count = 0;
    const size_t sample_stride = (std::max<size_t>)(1, (static_model_indices.size() + 63u) / 64u);
    for (size_t i = 0; i < static_model_indices.size(); i += sample_stride)
    {
        const uint32_t idx = static_model_indices[i];
        const uint32_t ptr = cpu.rd32(0x55d8f8u + idx * 8u);
        mix(idx);
        mix(ptr);
        if (sampled_count < sampled_slots.size())
            sampled_slots[sampled_count++] = {idx, ptr};
    }
    if (course_shadow_cache.valid && course_shadow_cache.course_id == course_id &&
        course_shadow_cache.course_desc == course_desc && course_shadow_cache.night_flag == night_flag &&
        course_shadow_cache.fingerprint == fp)
    {
        course_shadow_cache.pvs_range_array = range_array;
        course_shadow_cache.pvs_grid = pvs_grid;
        course_shadow_cache.pvs_lists = pvs_lists;
        course_shadow_cache.sample_slots = sampled_slots;
        course_shadow_cache.sample_count = sampled_count;
        return;
    }

    release_course_shadow_cache();
    stable_cascade_radius = {};
    stable_player_radius = 0.f;

    struct OpaqueVert { float x, y, z; };
    struct AlphaVert { float x, y, z, u, v; };
    struct ShadowBucket
    {
        std::vector<uint32_t> indices;
        std::array<float, 3> wmin{FLT_MAX, FLT_MAX, FLT_MAX};
        std::array<float, 3> wmax{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    };
    struct AlphaBucketKey
    {
        SDL_GPUTexture* tex = nullptr;
        SDL_GPUSampler* smp = nullptr;
        int tile_x = 0;
        int tile_z = 0;
        bool operator<(const AlphaBucketKey& o) const
        {
            if (tex != o.tex) return tex < o.tex;
            if (smp != o.smp) return smp < o.smp;
            if (tile_x != o.tile_x) return tile_x < o.tile_x;
            return tile_z < o.tile_z;
        }
    };
    constexpr float shadow_tile_size = 64.f;
    constexpr float inv_shadow_tile = 1.f / shadow_tile_size;
    std::vector<OpaqueVert> opaque_verts;
    std::vector<uint32_t> opaque_indices;
    std::vector<AlphaVert> alpha_verts;
    std::vector<uint32_t> alpha_indices;
    std::map<std::pair<int, int>, ShadowBucket> opaque_buckets;
    std::map<AlphaBucketKey, ShadowBucket> alpha_buckets;
    opaque_verts.reserve(131072);
    opaque_indices.reserve(262144);

    const float yaw_scale = cpu.rdf32(0x29ac8cu);
    std::unordered_map<uint64_t, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>> resolved_alpha_tex;
    std::unordered_map<uint32_t, std::array<float, 3>> resolved_tex_avg_rgb;
    std::unordered_map<uint32_t, uint32_t> resolved_mat_rt_albedo;
    sgt::host::RtStaticCourseMesh rt_mesh;
    rt_mesh.positions.reserve(131072);
    rt_mesh.indices.reserve(262144);
    rt_mesh.tri_attrs.reserve(98304);

    const auto resolve_mat_rt_albedo = [&](uint32_t mat) -> uint32_t
    {
        if (const auto it = resolved_mat_rt_albedo.find(mat); it != resolved_mat_rt_albedo.end())
            return it->second;
        auto srgb_lin = [](float c) -> float {
            c = std::clamp(c, 0.0f, 1.0f);
            return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        };
        auto rgb565_lin = [&](uint16_t c) -> std::array<float, 3> {
            return {
                srgb_lin(float((c >> 11) & 31u) * (1.0f / 31.0f)),
                srgb_lin(float((c >> 5) & 63u) * (1.0f / 63.0f)),
                srgb_lin(float(c & 31u) * (1.0f / 31.0f))
            };
        };
        float mr = 1.0f, mg = 1.0f, mb = 1.0f, em = 0.0f;
        if (readable(mat + 0x34u, 0x40u))
        {
            const float dr = cpu.rdf32(mat + 0x34u);
            const float dg = cpu.rdf32(mat + 0x38u);
            const float db = cpu.rdf32(mat + 0x3cu);
            if (std::isfinite(dr) && std::isfinite(dg) && std::isfinite(db) &&
                (dr > 0.02f || dg > 0.02f || db > 0.02f))
            {
                mr = srgb_lin(dr);
                mg = srgb_lin(dg);
                mb = srgb_lin(db);
            }
            // D3DMATERIAL8 layout at +0x34: Diffuse(+0x34), Ambient(+0x44), Specular(+0x54), Emissive(+0x64).
            const float er = cpu.rdf32(mat + 0x64u);
            const float eg = cpu.rdf32(mat + 0x68u);
            const float eb = cpu.rdf32(mat + 0x6cu);
            if (std::isfinite(er) && std::isfinite(eg) && std::isfinite(eb))
                em = std::clamp((std::max)({er, eg, eb}) * 0.5f, 0.0f, 1.0f);
        }
        std::array<float, 3> tex_rgb{0.38f, 0.38f, 0.38f};
        bool got_tex = false;
        if (readable(mat + 0xa0u, 4u))
        {
            const uint32_t tex_wrapper = cpu.rd32(mat + 0xa0u);
            if (tex_wrapper && readable(tex_wrapper, 0x3cu))
            {
                const bool mipmapped = (cpu.rd8(tex_wrapper + 12u) & 3u) == 1u;
                const uint32_t handle_off = mipmapped ? 0x114u : 0x38u;
                if (readable(tex_wrapper, handle_off + 4u))
                {
                    const uint32_t tex_obj = cpu.rd32(tex_wrapper + handle_off);
                    if (tex_obj && readable(tex_obj, 20u))
                    {
                        if (const auto tit = resolved_tex_avg_rgb.find(tex_obj); tit != resolved_tex_avg_rgb.end())
                        {
                            tex_rgb = tit->second;
                            got_tex = true;
                        }
                        else
                        {
                            const uint32_t offset = cpu.rd32(tex_obj + 4u);
                            const uint32_t format = cpu.rd32(tex_obj + 12u);
                            const uint32_t extent = cpu.rd32(tex_obj + 16u);
                            const unsigned fmt_code = (format >> 8) & 255u;
                            const bool cube = ((format >> 2) & 1u) != 0u;
                            const bool volume = ((format >> 4) & 15u) == 3u;
                            const bool pitched = (fmt_code == 0x11u || fmt_code == 0x12u || fmt_code == 0x1eu);
                            const unsigned tw = pitched ? ((extent & 4095u) + 1u) : (1u << ((format >> 20) & 15u));
                            const unsigned th = pitched ? (((extent >> 12) & 4095u) + 1u) : (1u << ((format >> 24) & 15u));
                            if (offset && !cube && !volume && tw >= 4u && th >= 4u && tw <= 2048u && th <= 2048u)
                            {
                                double sr = 0.0, sg = 0.0, sb = 0.0;
                                unsigned samples = 0;
                                if (fmt_code == 0x0cu || fmt_code == 0x0eu || fmt_code == 0x0fu) // BC1 / BC2 / BC3
                                {
                                    const unsigned blk = (fmt_code == 0x0cu) ? 8u : 16u;
                                    const unsigned coff = (fmt_code == 0x0cu) ? 0u : 8u;
                                    const unsigned bx_n = (std::max)(1u, (tw + 3u) / 4u);
                                    const unsigned by_n = (std::max)(1u, (th + 3u) / 4u);
                                    const uint32_t mip0_bytes = bx_n * by_n * blk;
                                    uint32_t guest_addr = 0;
                                    if (guest_memory->try_dma_address(offset, mip0_bytes, guest_addr) && readable(guest_addr, mip0_bytes))
                                    {
                                        const uint8_t* src = cpu.host(guest_addr);
                                        const unsigned sx = (std::max)(1u, bx_n / 8u);
                                        const unsigned sy = (std::max)(1u, by_n / 8u);
                                        for (unsigned by = 0; by < by_n; by += sy)
                                        {
                                            for (unsigned bx = 0; bx < bx_n; bx += sx)
                                            {
                                                const size_t boff = (size_t(by) * bx_n + bx) * blk + coff;
                                                uint16_t c0 = 0, c1 = 0;
                                                std::memcpy(&c0, src + boff, 2);
                                                std::memcpy(&c1, src + boff + 2, 2);
                                                const auto a0 = rgb565_lin(c0);
                                                const auto a1 = rgb565_lin(c1);
                                                sr += 0.5 * (a0[0] + a1[0]);
                                                sg += 0.5 * (a0[1] + a1[1]);
                                                sb += 0.5 * (a0[2] + a1[2]);
                                                ++samples;
                                            }
                                        }
                                    }
                                }
                                else if (fmt_code == 0x06u || fmt_code == 0x07u || fmt_code == 0x12u || fmt_code == 0x1eu) // 32-bit BGRA
                                {
                                    const uint32_t mip0_bytes = tw * th * 4u;
                                    uint32_t guest_addr = 0;
                                    if (guest_memory->try_dma_address(offset, mip0_bytes, guest_addr) && readable(guest_addr, mip0_bytes))
                                    {
                                        const uint8_t* src = cpu.host(guest_addr);
                                        const unsigned total_px = tw * th;
                                        const unsigned step = (std::max)(1u, total_px / 64u);
                                        for (unsigned pi = 0; pi < total_px; pi += step)
                                        {
                                            const uint8_t* p = src + size_t(pi) * 4u;
                                            sr += srgb_lin(float(p[2]) * (1.0f / 255.0f));
                                            sg += srgb_lin(float(p[1]) * (1.0f / 255.0f));
                                            sb += srgb_lin(float(p[0]) * (1.0f / 255.0f));
                                            ++samples;
                                        }
                                    }
                                }
                                else if (fmt_code == 0x05u || fmt_code == 0x11u) // 16-bit RGB565
                                {
                                    const uint32_t mip0_bytes = tw * th * 2u;
                                    uint32_t guest_addr = 0;
                                    if (guest_memory->try_dma_address(offset, mip0_bytes, guest_addr) && readable(guest_addr, mip0_bytes))
                                    {
                                        const uint8_t* src = cpu.host(guest_addr);
                                        const unsigned total_px = tw * th;
                                        const unsigned step = (std::max)(1u, total_px / 64u);
                                        for (unsigned pi = 0; pi < total_px; pi += step)
                                        {
                                            uint16_t v16 = 0;
                                            std::memcpy(&v16, src + size_t(pi) * 2u, 2);
                                            const auto a = rgb565_lin(v16);
                                            sr += a[0]; sg += a[1]; sb += a[2];
                                            ++samples;
                                        }
                                    }
                                }
                                if (samples > 0)
                                {
                                    const float inv_n = 1.0f / float(samples);
                                    tex_rgb = {
                                        std::clamp(float(sr) * inv_n, 0.02f, 0.95f),
                                        std::clamp(float(sg) * inv_n, 0.02f, 0.95f),
                                        std::clamp(float(sb) * inv_n, 0.02f, 0.95f)
                                    };
                                    got_tex = true;
                                }
                            }
                            resolved_tex_avg_rgb.emplace(tex_obj, tex_rgb);
                        }
                    }
                }
            }
        }
        const float r = std::clamp(got_tex ? (tex_rgb[0] * mr) : (mr * 0.45f), 0.02f, 0.95f);
        const float g = std::clamp(got_tex ? (tex_rgb[1] * mg) : (mg * 0.45f), 0.02f, 0.95f);
        const float b = std::clamp(got_tex ? (tex_rgb[2] * mb) : (mb * 0.45f), 0.02f, 0.95f);
        const uint32_t packed =
            uint32_t(r * 255.0f + 0.5f) |
            (uint32_t(g * 255.0f + 0.5f) << 8u) |
            (uint32_t(b * 255.0f + 0.5f) << 16u) |
            (uint32_t(em * 255.0f + 0.5f) << 24u);
        resolved_mat_rt_albedo.emplace(mat, packed);
        return packed;
    };

    const auto resolve_alpha_texture = [&](uint32_t mat) -> std::pair<SDL_GPUTexture*, SDL_GPUSampler*>
    {
        if (!readable(mat + 0xa0u, 4u)) return {nullptr, nullptr};
        const uint32_t tex_wrapper = cpu.rd32(mat + 0xa0u);
        if (!tex_wrapper || !readable(tex_wrapper, 0x3cu)) return {nullptr, nullptr};
        const bool mipmapped = (cpu.rd8(tex_wrapper + 12u) & 3u) == 1u;
        const uint32_t handle_off = mipmapped ? 0x114u : 0x38u;
        if (!readable(tex_wrapper, handle_off + 4u)) return {nullptr, nullptr};
        const uint32_t tex_obj = cpu.rd32(tex_wrapper + handle_off);
        if (!tex_obj || !readable(tex_obj, 20u)) return {nullptr, nullptr};
        const uint32_t flags = cpu.rd32(mat + 0x94u);
        const uint32_t wrap_u = (flags & 4u) ? 2u : (flags & 1u) ? 3u : 1u;
        const uint32_t wrap_v = ((flags >> 1) & 4u) ? 2u : ((flags >> 1) & 1u) ? 3u : 1u;
        const uint64_t cache_key = (uint64_t(tex_obj) << 16) | (uint64_t(wrap_u) << 4) | uint64_t(wrap_v);
        if (const auto it = resolved_alpha_tex.find(cache_key); it != resolved_alpha_tex.end())
            return it->second;
        const uint32_t offset = cpu.rd32(tex_obj + 4u);
        const uint32_t format = cpu.rd32(tex_obj + 12u);
        const uint32_t extent = cpu.rd32(tex_obj + 16u);
        const unsigned fmt_code = (format >> 8) & 255u;
        const bool cube = ((format >> 2) & 1u) != 0u;
        const bool volume = ((format >> 4) & 15u) == 3u;
        const bool pitched = (fmt_code == 0x11u || fmt_code == 0x12u || fmt_code == 0x1eu);
        if (!offset || cube || volume || fmt_code == 0u || (pitched && !extent))
        {
            resolved_alpha_tex.emplace(cache_key, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>{nullptr, nullptr});
            return {nullptr, nullptr};
        }
        uint32_t tex_probe = 0;
        if (!guest_memory->try_dma_address(offset, 16u, tex_probe))
        {
            resolved_alpha_tex.emplace(cache_key, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>{nullptr, nullptr});
            return {nullptr, nullptr};
        }
        TextureUnit unit{};
        unit.offset = offset;
        unit.format = format;
        unit.filter = 0x01012000u; // linear, non-mipmapped (safe level 0)
        unit.address_mode = wrap_u | (wrap_v << 8) | (1u << 16);
        if (extent)
        {
            unit.width = (extent & 4095u) + 1u;
            unit.height = ((extent >> 12) & 4095u) + 1u;
            unit.pitch = ((extent >> 24) + 1u) << 6;
        }
        SDL_GPUTexture* gpu_tex = nullptr;
        SDL_GPUSampler* gpu_smp = nullptr;
        try
        {
            gpu_tex = upload_guest_texture(cpu, unit);
            if (gpu_tex)
            {
                const std::array<uint32_t, 3> key{unit.address_mode, unit.filter, 0u};
                auto& cached = texture_samplers.try_emplace(key, nullptr).first->second;
                if (!cached)
                {
                    constexpr SDL_GPUSamplerAddressMode addressing[]{
                        SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
                        SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT,
                        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE};
                    SDL_GPUSamplerCreateInfo sdesc{};
                    sdesc.min_filter = SDL_GPU_FILTER_LINEAR;
                    sdesc.mag_filter = SDL_GPU_FILTER_LINEAR;
                    sdesc.address_mode_u = addressing[(wrap_u >= 1u && wrap_u <= 3u) ? (wrap_u - 1u) : 0u];
                    sdesc.address_mode_v = addressing[(wrap_v >= 1u && wrap_v <= 3u) ? (wrap_v - 1u) : 0u];
                    sdesc.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
                    cached = SDL_CreateGPUSampler(device, &sdesc);
                }
                gpu_smp = cached;
            }
        }
        catch (...)
        {
            gpu_tex = nullptr;
            gpu_smp = nullptr;
        }
        resolved_alpha_tex.emplace(cache_key, std::pair<SDL_GPUTexture*, SDL_GPUSampler*>{gpu_tex, gpu_smp});
        return {gpu_tex, gpu_smp};
    };

    const auto mark_model_baked = [&](uint32_t model_idx)
    {
        if (model_idx >= 0x8000u) return;
        const uint32_t slot_addr = 0x55d8f8u + model_idx * 8u;
        if (!readable(slot_addr, 8u)) return;
        if ((cpu.rd8(slot_addr + 4u) & 7u) != 2u) return;
        const uint32_t model_ptr = cpu.rd32(slot_addr);
        if (!model_ptr || !readable(model_ptr, 0x2cu)) return;
        const int32_t mat_count = static_cast<int32_t>(cpu.rd32(model_ptr + 0x24u));
        const uint32_t mat_array = cpu.rd32(model_ptr + 0x28u);
        if (mat_count <= 0 || mat_count > 512 || !mat_array || !readable(mat_array, uint32_t(mat_count) * 0xe8u)) return;
        for (int32_t mi = 0; mi < mat_count; ++mi)
            course_shadow_cache.baked_materials.insert(mat_array + uint32_t(mi) * 0xe8u);
    };

    const auto emit_model = [&](uint32_t model_idx, float tx, float ty, float tz, float cy, float sy, bool record_baked_mats, bool force_tree) -> bool
    {
        if (model_idx >= 0x8000u) return false;
        const uint32_t slot_addr = 0x55d8f8u + model_idx * 8u;
        if (!readable(slot_addr, 8u)) return false;
        if ((cpu.rd8(slot_addr + 4u) & 7u) != 2u) return false;
        const uint32_t model_ptr = cpu.rd32(slot_addr);
        if (!model_ptr || !readable(model_ptr, 0x2cu)) return false;
        const int32_t mat_count = static_cast<int32_t>(cpu.rd32(model_ptr + 0x24u));
        const uint32_t mat_array = cpu.rd32(model_ptr + 0x28u);
        if (mat_count <= 0 || mat_count > 512 || !mat_array || !readable(mat_array, uint32_t(mat_count) * 0xe8u)) return false;

        bool model_emitted_any = false;

        for (int32_t mi = 0; mi < mat_count; ++mi)
        {
            const uint32_t mat = mat_array + uint32_t(mi) * 0xe8u;
            const uint32_t mat_flags = cpu.rd32(mat + 4u);
            const uint32_t tex_key = (cpu.rd32(mat + 0x8cu) > 0u) ? cpu.rd32(mat + 0x90u) : 0u;
            // Skip additive pass (0x400000) and additive DSTBLEND (0x0800 -> D3DBLEND_ONE).
            if (mat_flags & 0x400000u) continue;
            if ((mat_flags & 0x7800u) == 0x0800u) continue;
            // Skip original baked ground shadow decals and effect.afs particles/flares.
            if (sgt::host::original_shadow_texture_key(tex_key))
            {
                if (record_baked_mats) course_shadow_cache.baked_materials.insert(mat);
                continue;
            }
            if (tex_key && (tex_key >> 20) == 0x2fu) continue;
            // Sorted-pass materials (0x40) carry translucent glass, decals, fences, and foliage.
            // On general course geometry, require both Z-write (0x8000) and explicit alpha-test (0x10000)
            // so translucent windows/overlays never cast solid shadows (matching the live caster filter);
            // on dedicated tree lists (force_tree), bake all textured non-additive foliage materials.
            const bool sorted_alpha = (mat_flags & 0x40u) != 0u;
            const bool zwrite_enabled = (mat_flags & 0x8000u) != 0u;
            const bool explicit_alpha_test = (mat_flags & 0x10000u) != 0u;
            if (sorted_alpha && (!zwrite_enabled || !explicit_alpha_test) && !force_tree) continue;
            const bool alpha_tested = explicit_alpha_test || sorted_alpha;
            SDL_GPUTexture* alpha_tex = nullptr;
            SDL_GPUSampler* alpha_smp = nullptr;
            if (alpha_tested)
            {
                auto pair = resolve_alpha_texture(mat);
                alpha_tex = pair.first;
                alpha_smp = pair.second;
                if (!alpha_tex || !alpha_smp) continue;
            }

            const int32_t mesh_count = static_cast<int32_t>(cpu.rd32(mat + 0x78u));
            const uint32_t mesh_array = cpu.rd32(mat + 0x7cu);
            if (mesh_count <= 0 || mesh_count > 256 || !mesh_array || !readable(mesh_array, uint32_t(mesh_count) * 0x48u)) continue;
            const uint32_t mat_rt_albedo = resolve_mat_rt_albedo(mat);

            bool emitted_any = false;

            for (int32_t ji = 0; ji < mesh_count; ++ji)
            {
                const uint32_t m = mesh_array + uint32_t(ji) * 0x48u;
                if (cpu.rd32(m + 8u) == 0u) continue;
                const uint32_t mflags = cpu.rd32(m);
                const uint32_t topo_sel = mflags & 3u;
                const uint32_t prim_count = cpu.rd32(m + 0x34u);
                if (prim_count == 0u || prim_count > 65536u) continue;
                const uint32_t index_count = (topo_sel == 2u) ? (prim_count * 3u) : (prim_count + 2u);
                const bool alternate = (cpu.rd32(m + 0x14u) == UINT32_MAX);
                const uint32_t vb_obj = cpu.rd32(m + (alternate ? 0x38u : 0x20u));
                const uint32_t ib_obj = cpu.rd32(m + (alternate ? 0x3cu : 0x24u));
                const uint32_t stride = cpu.rd32(m + 0x2cu);
                if (!vb_obj || !ib_obj || stride < 12u || stride > 256u || !readable(vb_obj, 8u) || !readable(ib_obj, 8u)) continue;

                const uint32_t vb_off = cpu.rd32(vb_obj + 4u);
                const uint32_t ib_base = cpu.rd32(ib_obj + 4u);
                const uint32_t idx_start = alternate ? 0u : cpu.rd32(m + 0x18u);
                const uint64_t ib_addr64 = uint64_t(ib_base) + uint64_t(idx_start) * 2u;
                const uint32_t ib_bytes = index_count * 2u;
                if (ib_addr64 < 0x10000ull || ib_addr64 + ib_bytes > 0xf0000000ull) continue;
                const uint32_t ib_guest = uint32_t(ib_addr64);
                if (ib_guest >= 0x80000000u && ib_guest < 0x84000000u)
                {
                    uint32_t ib_checked = 0;
                    if (!guest_memory->try_dma_address(ib_guest - 0x80000000u, ib_bytes, ib_checked)) continue;
                }
                const auto* idx_src = reinterpret_cast<const uint16_t*>(cpu.host(ib_guest));

                uint32_t min_v = UINT32_MAX;
                uint32_t max_v = 0;
                for (uint32_t k = 0; k < index_count; ++k)
                {
                    if (idx_src[k] < min_v) min_v = idx_src[k];
                    if (idx_src[k] > max_v) max_v = idx_src[k];
                }
                if (min_v > max_v) continue;

                const uint8_t* vb_span_src = nullptr;
                const uint64_t span_off = uint64_t(min_v) * stride;
                const uint64_t span_bytes64 = uint64_t(max_v - min_v + 1u) * stride;
                if (span_bytes64 > (64u << 20)) continue;
                const uint32_t span_bytes = uint32_t(span_bytes64);
                const bool vb_is_virtual = vb_off >= 0x80000000u;
                if (vb_is_virtual)
                {
                    const uint64_t vb_addr64 = uint64_t(vb_off) + span_off;
                    if (vb_addr64 >= 0xf0000000ull || vb_addr64 + span_bytes > 0xf0000000ull) continue;
                    const uint32_t vb_guest = uint32_t(vb_addr64);
                    if (vb_guest < 0x84000000u)
                    {
                        uint32_t vb_checked = 0;
                        if (!guest_memory->try_dma_address(vb_guest - 0x80000000u, span_bytes, vb_checked)) continue;
                    }
                    vb_span_src = cpu.host(vb_guest);
                }
                else
                {
                    const uint64_t span_phys64 = uint64_t(vb_off) + span_off;
                    if (span_phys64 + span_bytes > (64u << 20)) continue;
                    uint32_t vb_guest = 0;
                    if (guest_memory->try_dma_address(uint32_t(span_phys64), span_bytes, vb_guest) &&
                        readable(vb_guest, span_bytes))
                    {
                        vb_span_src = cpu.host(vb_guest);
                    }
                }

                std::array<uint8_t, 256> paged_vert{};
                const auto fetch_vertex = [&](uint16_t vi) -> const uint8_t*
                {
                    if (vb_span_src) return vb_span_src + size_t(vi - min_v) * stride;
                    if (vb_is_virtual) return nullptr;
                    const uint64_t v_phys64 = uint64_t(vb_off) + uint64_t(vi) * stride;
                    if (v_phys64 + stride > (64u << 20)) return nullptr;
                    uint32_t v_guest = 0;
                    uint32_t rem = 0;
                    if (!guest_memory->try_dma_address(uint32_t(v_phys64), 1u, v_guest, &rem)) return nullptr;
                    if (rem >= stride) return readable(v_guest, stride) ? cpu.host(v_guest) : nullptr;
                    if (!readable(v_guest, rem)) return nullptr;
                    std::memcpy(paged_vert.data(), cpu.host(v_guest), rem);
                    uint32_t v_guest2 = 0;
                    const uint32_t tail = stride - rem;
                    if (!guest_memory->try_dma_address(uint32_t(v_phys64) + rem, tail, v_guest2) ||
                        !readable(v_guest2, tail)) return nullptr;
                    std::memcpy(paged_vert.data() + rem, cpu.host(v_guest2), tail);
                    return paged_vert.data();
                };

                uint32_t uv_off = 0;
                if (alpha_tested)
                {
                    const uint32_t fvf_sel = mflags & 0x380u;
                    if (fvf_sel == 0x080u) uv_off = 32u;
                    else if (fvf_sel == 0x100u) uv_off = 20u;
                    else if (fvf_sel == 0x180u || fvf_sel == 0x200u) uv_off = (stride >= 32u) ? 24u : (stride - 8u);
                    else uv_off = (stride >= 32u) ? 24u : (stride - 8u);
                    if (uv_off + 8u > stride) continue;
                }

                // Remap referenced vertices densely into the unified world-space VB and bin triangles into 64m XZ tiles.
                std::vector<uint32_t> remap(max_v + 1u, UINT32_MAX);
                std::vector<uint32_t> rt_remap(max_v + 1u, UINT32_MAX);
                const auto emit_tri = [&](uint16_t i0, uint16_t i1, uint16_t i2)
                {
                    if (i0 == i1 || i1 == i2 || i2 == i0) return;
                    const uint16_t tri[3]{i0, i1, i2};
                    uint32_t mapped_tri[3]{};
                    uint32_t rt_tri[3]{};
                    float tri_x[3]{}, tri_y[3]{}, tri_z[3]{};
                    for (int ti = 0; ti < 3; ++ti)
                    {
                        const uint16_t vi = tri[ti];
                        uint32_t& mapped = remap[vi];
                        if (mapped == UINT32_MAX)
                        {
                            const auto* vp = fetch_vertex(vi);
                            if (!vp) return;
                            float lx, ly, lz;
                            std::memcpy(&lx, vp + 0, 4);
                            std::memcpy(&ly, vp + 4, 4);
                            std::memcpy(&lz, vp + 8, 4);
                            const float wx = lx * cy + lz * sy + tx;
                            const float wy = ly + ty;
                            const float wz = -lx * sy + lz * cy + tz;
                            if (alpha_tested)
                            {
                                float u, v;
                                std::memcpy(&u, vp + uv_off, 4);
                                std::memcpy(&v, vp + uv_off + 4, 4);
                                mapped = uint32_t(alpha_verts.size());
                                alpha_verts.push_back({wx, wy, wz, u, v});
                            }
                            else
                            {
                                mapped = uint32_t(opaque_verts.size());
                                opaque_verts.push_back({wx, wy, wz});
                            }
                            rt_remap[vi] = uint32_t(rt_mesh.positions.size());
                            rt_mesh.positions.push_back({wx, wy, wz});
                        }
                        mapped_tri[ti] = mapped;
                        rt_tri[ti] = rt_remap[vi];
                        if (alpha_tested)
                        {
                            const auto& v = alpha_verts[mapped];
                            tri_x[ti] = v.x; tri_y[ti] = v.y; tri_z[ti] = v.z;
                        }
                        else
                        {
                            const auto& v = opaque_verts[mapped];
                            tri_x[ti] = v.x; tri_y[ti] = v.y; tri_z[ti] = v.z;
                        }
                    }
                    // Emit triangle + world geometric normal + linear albedo into static course RT BLAS mesh.
                    {
                        const float e1x = tri_x[1] - tri_x[0], e1y = tri_y[1] - tri_y[0], e1z = tri_z[1] - tri_z[0];
                        const float e2x = tri_x[2] - tri_x[0], e2y = tri_y[2] - tri_y[0], e2z = tri_z[2] - tri_z[0];
                        float nx = e1y * e2z - e1z * e2y;
                        float ny = e1z * e2x - e1x * e2z;
                        float nz = e1x * e2y - e1y * e2x;
                        const float nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
                        if (nlen > 1e-6f)
                        {
                            const float inv_n = 1.0f / nlen;
                            rt_mesh.indices.push_back(rt_tri[0]);
                            rt_mesh.indices.push_back(rt_tri[1]);
                            rt_mesh.indices.push_back(rt_tri[2]);
                            rt_mesh.tri_attrs.push_back({nx * inv_n, ny * inv_n, nz * inv_n, mat_rt_albedo});
                        }
                    }
                    const int tile_x = int(std::floor(((tri_x[0] + tri_x[1] + tri_x[2]) * (1.f / 3.f)) * inv_shadow_tile));
                    const int tile_z = int(std::floor(((tri_z[0] + tri_z[1] + tri_z[2]) * (1.f / 3.f)) * inv_shadow_tile));
                    ShadowBucket& bucket = alpha_tested
                        ? alpha_buckets[AlphaBucketKey{alpha_tex, alpha_smp, tile_x, tile_z}]
                        : opaque_buckets[std::pair<int, int>{tile_x, tile_z}];
                    for (int ti = 0; ti < 3; ++ti)
                    {
                        bucket.indices.push_back(mapped_tri[ti]);
                        if (tri_x[ti] < bucket.wmin[0]) bucket.wmin[0] = tri_x[ti];
                        if (tri_x[ti] > bucket.wmax[0]) bucket.wmax[0] = tri_x[ti];
                        if (tri_y[ti] < bucket.wmin[1]) bucket.wmin[1] = tri_y[ti];
                        if (tri_y[ti] > bucket.wmax[1]) bucket.wmax[1] = tri_y[ti];
                        if (tri_z[ti] < bucket.wmin[2]) bucket.wmin[2] = tri_z[ti];
                        if (tri_z[ti] > bucket.wmax[2]) bucket.wmax[2] = tri_z[ti];
                    }
                    emitted_any = true;
                    model_emitted_any = true;
                };

                if (topo_sel == 2u) // D3DPT_TRIANGLELIST
                {
                    for (uint32_t t = 0; t < prim_count; ++t)
                        emit_tri(idx_src[t * 3u], idx_src[t * 3u + 1u], idx_src[t * 3u + 2u]);
                }
                else if (topo_sel == 0u) // D3DPT_TRIANGLESTRIP
                {
                    for (uint32_t t = 0; t < prim_count; ++t)
                    {
                        if (t & 1u) emit_tri(idx_src[t + 1u], idx_src[t], idx_src[t + 2u]);
                        else emit_tri(idx_src[t], idx_src[t + 1u], idx_src[t + 2u]);
                    }
                }
                else // D3DPT_TRIANGLEFAN
                {
                    for (uint32_t t = 0; t < prim_count; ++t)
                        emit_tri(idx_src[0], idx_src[t + 1u], idx_src[t + 2u]);
                }
            }

            if (emitted_any && record_baked_mats)
                course_shadow_cache.baked_materials.insert(mat);
        }

        return model_emitted_any;
    };

    // 1. All static world-space course models across every PVS sector / range list.
    for (uint32_t idx : static_model_indices)
        emit_model(idx, 0.f, 0.f, 0.f, 1.f, 0.f, true, false);

    // 2. Static course instances (Draw_course_static_instances at course_desc + 0x14).
    if (course_desc && readable(course_desc, 0x20u))
    {
        const uint32_t inst_ptr = cpu.rd32(course_desc + 0x14u);
        if (inst_ptr && readable(inst_ptr, 20u))
        {
            for (uint32_t k = 0; k < 4096u; ++k)
            {
                const uint32_t rec = inst_ptr + k * 20u;
                if (!readable(rec, 20u)) break;
                const uint16_t midx = cpu.rd16(rec);
                if (midx == 0xffffu) break;
                const uint16_t yaw = cpu.rd16(rec + 2u);
                const float angle = float(yaw) * yaw_scale;
                const float tx = cpu.rdf32(rec + 8u);
                const float ty = cpu.rdf32(rec + 12u);
                const float tz = cpu.rdf32(rec + 16u);
                emit_model(midx, tx, ty, tz, std::cos(angle), std::sin(angle), true, false);
            }
        }
        // 3. Static 3D trees / foliage (FUN_0002cca0 list 2 at course_desc + 0x1c).
        //    0x2cca0 draws both midx (3D tree) and midx + 1 (camera-facing billboard proxy);
        //    mark midx + 1 baked as well so the proxy never emits a second popping billboard shadow.
        const uint32_t tree3d_ptr = cpu.rd32(course_desc + 0x1cu);
        if (tree3d_ptr && readable(tree3d_ptr, 16u))
        {
            for (uint32_t k = 0; k < 4096u; ++k)
            {
                const uint32_t rec = tree3d_ptr + k * 16u;
                if (!readable(rec, 16u)) break;
                const uint16_t midx = cpu.rd16(rec + 12u);
                if (midx == 0xffffu) break;
                const uint16_t yaw = cpu.rd16(rec + 14u);
                const float angle = float(yaw) * yaw_scale;
                const float tx = cpu.rdf32(rec + 0u);
                const float ty = cpu.rdf32(rec + 4u);
                const float tz = cpu.rdf32(rec + 8u);
                if (emit_model(midx, tx, ty, tz, std::cos(angle), std::sin(angle), true, true))
                {
                    mark_model_baked(uint32_t(midx) + 1u);
                }
                else
                {
                    emit_model(uint32_t(midx) + 1u, tx, ty, tz, 1.f, 0.f, true, true);
                    emit_model(uint32_t(midx) + 1u, tx, ty, tz, 0.f, 1.f, false, true);
                }
            }
        }
        // 4. Billboard trees/props (FUN_0002cca0 list 1 at course_desc + 0x18):
        //    bake two perpendicular cross-planes (0 deg and 90 deg) so shadows never spin with camera yaw.
        const uint32_t bb_ptr = cpu.rd32(course_desc + 0x18u);
        if (bb_ptr && readable(bb_ptr, 16u))
        {
            for (uint32_t k = 0; k < 4096u; ++k)
            {
                const uint32_t rec = bb_ptr + k * 16u;
                if (!readable(rec, 16u)) break;
                const int32_t midx = static_cast<int32_t>(cpu.rd32(rec + 12u));
                if (midx < 0) break;
                const float tx = cpu.rdf32(rec + 0u);
                const float ty = cpu.rdf32(rec + 4u);
                const float tz = cpu.rdf32(rec + 8u);
                emit_model(uint32_t(midx), tx, ty, tz, 1.f, 0.f, true, true);
                emit_model(uint32_t(midx), tx, ty, tz, 0.f, 1.f, false, true);
            }
        }
    }

    for (auto& [tile, bucket] : opaque_buckets)
    {
        if (bucket.indices.empty()) continue;
        const uint32_t first = uint32_t(opaque_indices.size());
        opaque_indices.insert(opaque_indices.end(), bucket.indices.begin(), bucket.indices.end());
        course_shadow_cache.opaque_chunks.push_back({
            first, uint32_t(bucket.indices.size()), bucket.wmin, bucket.wmax, false, nullptr, nullptr});
    }
    for (auto& [key, bucket] : alpha_buckets)
    {
        if (bucket.indices.empty()) continue;
        const uint32_t first = uint32_t(alpha_indices.size());
        alpha_indices.insert(alpha_indices.end(), bucket.indices.begin(), bucket.indices.end());
        course_shadow_cache.alpha_chunks.push_back({
            first, uint32_t(bucket.indices.size()), bucket.wmin, bucket.wmax, true, key.tex, key.smp});
    }

    const auto upload_buf = [&](const void* data, uint32_t bytes, SDL_GPUBufferUsageFlags usage) -> SDL_GPUBuffer*
    {
        if (!bytes) return nullptr;
        SDL_GPUBufferCreateInfo bci{usage, bytes, 0};
        auto* buf = SDL_CreateGPUBuffer(device, &bci);
        if (!buf) throw std::runtime_error(SDL_GetError());
        SDL_GPUTransferBufferCreateInfo tci{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes, 0};
        auto* xfer = SDL_CreateGPUTransferBuffer(device, &tci);
        if (!xfer) { SDL_ReleaseGPUBuffer(device, buf); throw std::runtime_error(SDL_GetError()); }
        void* mapped = SDL_MapGPUTransferBuffer(device, xfer, false);
        std::memcpy(mapped, data, bytes);
        SDL_UnmapGPUTransferBuffer(device, xfer);
        auto* cmd = draw_commands();
        auto* cp = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTransferBufferLocation src{xfer, 0};
        SDL_GPUBufferRegion dst{buf, 0, bytes};
        SDL_UploadToGPUBuffer(cp, &src, &dst, false);
        SDL_EndGPUCopyPass(cp);
        SDL_ReleaseGPUTransferBuffer(device, xfer);
        return buf;
    };

    if (!opaque_verts.empty() && !opaque_indices.empty())
    {
        course_shadow_cache.opaque_vb = upload_buf(opaque_verts.data(), uint32_t(opaque_verts.size() * sizeof(OpaqueVert)), SDL_GPU_BUFFERUSAGE_VERTEX);
        course_shadow_cache.opaque_ib = upload_buf(opaque_indices.data(), uint32_t(opaque_indices.size() * sizeof(uint32_t)), SDL_GPU_BUFFERUSAGE_INDEX);
    }
    if (!alpha_verts.empty() && !alpha_indices.empty())
    {
        course_shadow_cache.alpha_vb = upload_buf(alpha_verts.data(), uint32_t(alpha_verts.size() * sizeof(AlphaVert)), SDL_GPU_BUFFERUSAGE_VERTEX);
        course_shadow_cache.alpha_ib = upload_buf(alpha_indices.data(), uint32_t(alpha_indices.size() * sizeof(uint32_t)), SDL_GPU_BUFFERUSAGE_INDEX);
    }
    course_shadow_cache.course_id = course_id;
    course_shadow_cache.course_desc = course_desc;
    course_shadow_cache.night_flag = night_flag;
    course_shadow_cache.fingerprint = fp;
    course_shadow_cache.pvs_range_array = range_array;
    course_shadow_cache.pvs_grid = pvs_grid;
    course_shadow_cache.pvs_lists = pvs_lists;
    course_shadow_cache.sample_slots = sampled_slots;
    course_shadow_cache.sample_count = sampled_count;
    course_shadow_cache.rt_mesh = std::move(rt_mesh);
    course_shadow_cache.rt_revision = ++rtgi_course_revision_seq;
    course_shadow_cache.rt_mesh.revision = course_shadow_cache.rt_revision;
    course_shadow_cache.rebuild_baked_material_table();
    course_shadow_cache.valid = (course_shadow_cache.opaque_vb != nullptr || course_shadow_cache.alpha_vb != nullptr);
}

SDL_GPUSampler* XboxGraphics::ensure_shadow_compare_sampler()
{
    if (!shadow_compare_sampler)
    {
        SDL_GPUSamplerCreateInfo smp{};
        smp.min_filter = smp.mag_filter = SDL_GPU_FILTER_LINEAR;
        smp.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        smp.address_mode_u = smp.address_mode_v = smp.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        smp.enable_compare = true;
        smp.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        shadow_compare_sampler = SDL_CreateGPUSampler(device, &smp);
        if (!shadow_compare_sampler) throw std::runtime_error(SDL_GetError());
    }
    return shadow_compare_sampler;
}

void XboxGraphics::render_shadow_maps(SDL_GPUTexture* source, const SceneDepth& depth_info, bool parked, bool csm_only)
{
    frame_shadows = {};
    if (!use_shadows && !csm_only) return;

    // Lazy-create shadow depth textures and comparison sampler once so contact_apply
    // always binds valid comparison-enabled shadow samplers even when a pass is skipped.
    if (!sun_shadow_atlas)
    {
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = sun_cascade_size * sun_atlas_cols;
        desc.height = sun_cascade_size * sun_atlas_rows;
        desc.layer_count_or_depth = desc.num_levels = 1;
        sun_shadow_atlas = SDL_CreateGPUTexture(device, &desc);
        if (!sun_shadow_atlas) throw std::runtime_error(SDL_GetError());
    }
    if (!player_shadow_map)
    {
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = player_shadow_size;
        desc.height = player_shadow_size;
        desc.layer_count_or_depth = desc.num_levels = 1;
        player_shadow_map = SDL_CreateGPUTexture(device, &desc);
        if (!player_shadow_map) throw std::runtime_error(SDL_GetError());
    }
    ensure_shadow_compare_sampler();
    const bool has_local_point = !csm_only && stage_lighting.valid && stage_lighting.local_light_count > 0;
    const bool has_dir_light = depth_info.key_light[3] > 0.f;
    const bool use_course_cache = !parked && course_shadow_cache.valid && course_renderer_entered;
    if (csm_only && !use_course_cache) return;
    if ((!use_course_cache && (shadow_casters_target != source || shadow_casters.empty())) ||
        !current_camera.valid || !current_camera.projection[0] || !current_camera.projection[5] ||
        !current_camera.projection[11] || (!has_dir_light && !has_local_point))
        return;

    const auto& inv = current_inv_view;
    const std::array<float, 16> eye_to_world_col{
        inv[0], inv[4], inv[8],  inv[12],
        inv[1], inv[5], inv[9],  inv[13],
        inv[2], inv[6], inv[10], inv[14],
        inv[3], inv[7], inv[11], inv[15]};
    const auto cross3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) -> std::array<float, 3>
    {
        return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    };
    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b)
    {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    const auto mul4x4 = [](const std::array<float, 16>& a, const std::array<float, 16>& b)
    {
        std::array<float, 16> out{};
        for (unsigned r = 0; r < 4; ++r)
            for (unsigned c = 0; c < 4; ++c)
                out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] +
                                 a[r * 4 + 2] * b[2 * 4 + c] + a[r * 4 + 3] * b[3 * 4 + c];
        return out;
    };
    const auto caster_valid = [&](const ShadowCasterDraw& d)
    {
        if (!d.vb || !d.count) return false;
        if (d.static_generation && d.static_generation != static_cache_generation) return false;
        if (d.vb_generation && d.vb_generation != mesh_generation) return false;
        if (d.indexed && !d.ib) return false;
        if (d.indexed && d.ib_generation && d.ib_generation != strip_index_generation) return false;
        return true;
    };
    const auto submit_caster = [&](SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, const ShadowCasterDraw& d,
                                   const std::array<float, 16>& eye_to_clip, SDL_GPUGraphicsPipeline*& bound_pipe,
                                   SDL_GPUBuffer*& bound_vb, uint32_t& bound_vb_off, SDL_GPUBuffer*& bound_ib)
    {
        const bool use_alpha = d.alpha_tested && d.alpha_texture && d.alpha_sampler;
        auto* pipe = shadow_depth_pipeline(d.vb_stride, d.uv_offset, d.strip, use_alpha);
        if (pipe != bound_pipe)
        {
            SDL_BindGPUGraphicsPipeline(pass, pipe);
            bound_pipe = pipe;
        }
        if (d.vb != bound_vb || d.vb_offset != bound_vb_off)
        {
            const SDL_GPUBufferBinding vb{d.vb, d.vb_offset};
            SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
            bound_vb = d.vb;
            bound_vb_off = d.vb_offset;
        }
        if (d.indexed && d.ib != bound_ib)
        {
            const SDL_GPUBufferBinding ib{d.ib, 0};
            SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_16BIT);
            bound_ib = d.ib;
        }
        const auto mvp = mul4x4(eye_to_clip, d.model_view);
        SDL_PushGPUVertexUniformData(cmd, 0, mvp.data(), sizeof(mvp));
        if (use_alpha)
        {
            const SDL_GPUTextureSamplerBinding smp{d.alpha_texture, d.alpha_sampler};
            SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
            const std::array<float, 4> alpha_params{d.alpha_ref, float(d.alpha_compare), 0.f, 0.f};
            SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
        }
        if (d.indexed) SDL_DrawGPUIndexedPrimitives(pass, d.count, 1, d.first_index, d.first_vertex, 0);
        else SDL_DrawGPUPrimitives(pass, d.count, 1, uint32_t(d.first_vertex), 0);
    };

    // Precompute world-space AABBs once per caster so directional cascades, parked prop
    // height filtering, and 6-face point-light frustum culling all share exact bounds.
    struct CasterWorldInfo
    {
        bool valid = false;
        bool bounded = false;
        std::array<float, 3> wmin{FLT_MAX, FLT_MAX, FLT_MAX};
        std::array<float, 3> wmax{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        std::array<float, 3> center{0.f, 0.f, 0.f};
        float radius = 0.f;
        std::array<std::array<float, 3>, 8> corners{};
    };
    static thread_local std::vector<CasterWorldInfo> world_info;
    world_info.clear();
    world_info.resize(shadow_casters.size());
    std::array<float, 3> car_wmin{FLT_MAX, FLT_MAX, FLT_MAX}, car_wmax{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool has_car_bounds = false;
    for (size_t i = 0; i < shadow_casters.size(); ++i)
    {
        const auto& d = shadow_casters[i];
        if (!caster_valid(d)) continue;
        auto& wi = world_info[i];
        wi.valid = true;
        if (!d.has_bounds) continue;
        const auto obj_to_world = mul4x4(eye_to_world_col, d.model_view);
        for (unsigned c = 0; c < 8u; ++c)
        {
            const float lx = (c & 1u) ? d.local_max[0] : d.local_min[0];
            const float ly = (c & 2u) ? d.local_max[1] : d.local_min[1];
            const float lz = (c & 4u) ? d.local_max[2] : d.local_min[2];
            const std::array<float, 3> w{
                obj_to_world[0] * lx + obj_to_world[1] * ly + obj_to_world[2] * lz + obj_to_world[3],
                obj_to_world[4] * lx + obj_to_world[5] * ly + obj_to_world[6] * lz + obj_to_world[7],
                obj_to_world[8] * lx + obj_to_world[9] * ly + obj_to_world[10] * lz + obj_to_world[11]};
            wi.corners[c] = w;
            for (int k = 0; k < 3; ++k)
            {
                if (w[k] < wi.wmin[k]) wi.wmin[k] = w[k];
                if (w[k] > wi.wmax[k]) wi.wmax[k] = w[k];
                if (d.is_player_car)
                {
                    if (w[k] < car_wmin[k]) car_wmin[k] = w[k];
                    if (w[k] > car_wmax[k]) car_wmax[k] = w[k];
                    has_car_bounds = true;
                }
            }
        }
        wi.center = {(wi.wmin[0] + wi.wmax[0]) * 0.5f, (wi.wmin[1] + wi.wmax[1]) * 0.5f, (wi.wmin[2] + wi.wmax[2]) * 0.5f};
        const float hx = (wi.wmax[0] - wi.wmin[0]) * 0.5f;
        const float hy = (wi.wmax[1] - wi.wmin[1]) * 0.5f;
        const float hz = (wi.wmax[2] - wi.wmin[2]) * 0.5f;
        // Skip giant fogged sky/cloud dome meshes that escape the !fog_enabled sky filter.
        if (!d.is_player_car && !parked && (hx > 300.f || hz > 300.f))
        {
            wi.valid = false;
            continue;
        }
        wi.radius = std::sqrt(hx * hx + hy * hy + hz * hz);
        wi.bounded = true;
    }

    auto* cmd = draw_commands();
    frame_shadows.sun_forward = {0.f, -1.f, 0.f, parked ? 40.f : 460.f};

    // Build orthonormal directional light basis directly from world-space stage sun when available
    // so camera rotation never introduces world -> eye -> world round-trip basis drift.
    bool dir_basis_valid = false;
    std::array<float, 3> sun_r{1.f, 0.f, 0.f}, sun_u{0.f, 0.f, 1.f}, sun_fwd{0.f, -1.f, 0.f};
    if (has_dir_light)
    {
        float tx = 0.f, ty = 0.f, tz = 0.f;
        if (stage_lighting.valid && (stage_lighting.sun_world_dir[0] != 0.f || stage_lighting.sun_world_dir[1] != 0.f || stage_lighting.sun_world_dir[2] != 0.f))
        {
            tx = stage_lighting.sun_world_dir[0];
            ty = stage_lighting.sun_world_dir[1];
            tz = stage_lighting.sun_world_dir[2];
        }
        else
        {
            const auto& kl = depth_info.key_light;
            tx = kl[0] * inv[0] + kl[1] * inv[4] + kl[2] * inv[8];
            ty = kl[0] * inv[1] + kl[1] * inv[5] + kl[2] * inv[9];
            tz = kl[0] * inv[2] + kl[1] * inv[6] + kl[2] * inv[10];
        }
        float tlen = std::sqrt(tx * tx + ty * ty + tz * tz);
        if (tlen > 1e-5f && std::isfinite(tlen))
        {
            tx /= tlen; ty /= tlen; tz /= tlen;
            if (ty < 0.12f)
            {
                ty = 0.12f;
                tlen = std::sqrt(tx * tx + ty * ty + tz * tz);
                tx /= tlen; ty /= tlen; tz /= tlen;
            }
            sun_fwd = {-tx, -ty, -tz};
            const std::array<float, 3> up_ref = std::abs(sun_fwd[1]) > 0.96f ? std::array<float, 3>{0.f, 0.f, 1.f} : std::array<float, 3>{0.f, 1.f, 0.f};
            sun_r = cross3(up_ref, sun_fwd);
            const float rlen = std::sqrt(dot3(sun_r, sun_r));
            if (rlen > 1e-5f)
            {
                sun_r[0] /= rlen; sun_r[1] /= rlen; sun_r[2] /= rlen;
                sun_u = cross3(sun_fwd, sun_r);
                dir_basis_valid = true;
            }
        }
    }

    if (dir_basis_valid)
    {
        frame_shadows.sun_right = {sun_r[0], sun_r[1], sun_r[2], 1.f / float(sun_cascade_size)};
        frame_shadows.sun_up = {sun_u[0], sun_u[1], sun_u[2], 0.00465f};
        frame_shadows.sun_forward = {sun_fwd[0], sun_fwd[1], sun_fwd[2], parked ? 40.f : 460.f};

        const auto build_world_to_light_clip = [&](const std::array<float, 3>& origin, float inv_half, float z_near, float inv_z)
        {
            const double ox = origin[0], oy = origin[1], oz = origin[2];
            const double or_ = ox * sun_r[0] + oy * sun_r[1] + oz * sun_r[2];
            const double ou_ = ox * sun_u[0] + oy * sun_u[1] + oz * sun_u[2];
            const double of_ = ox * sun_fwd[0] + oy * sun_fwd[1] + oz * sun_fwd[2];
            return std::array<float, 16>{
                sun_r[0] * inv_half,   sun_r[1] * inv_half,   sun_r[2] * inv_half,   float(-or_ * double(inv_half)),
                sun_u[0] * inv_half,   sun_u[1] * inv_half,   sun_u[2] * inv_half,   float(-ou_ * double(inv_half)),
                sun_fwd[0] * inv_z,    sun_fwd[1] * inv_z,    sun_fwd[2] * inv_z,    float((-of_ - double(z_near)) * double(inv_z)),
                0.f,                   0.f,                   0.f,                   1.f};
        };
        const auto build_light_clip = [&](const std::array<float, 3>& origin, float inv_half, float z_near, float inv_z)
        {
            return mul4x4(build_world_to_light_clip(origin, inv_half, z_near, inv_z), eye_to_world_col);
        };

        // 1. Dedicated tightly-fitted 4096x4096 player car shadow map (race player car or parked showroom/garage car).
        float pmin[3]{FLT_MAX, FLT_MAX, FLT_MAX};
        float pmax[3]{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        unsigned player_caster_count = 0;
        for (size_t i = 0; i < shadow_casters.size(); ++i)
        {
            const auto& d = shadow_casters[i];
            const auto& wi = world_info[i];
            if (!d.is_player_car || !wi.valid) continue;
            ++player_caster_count;
            if (!wi.bounded) continue;
            for (unsigned c = 0; c < 8u; ++c)
            {
                const float proj[3]{dot3(wi.corners[c], sun_r), dot3(wi.corners[c], sun_u), dot3(wi.corners[c], sun_fwd)};
                for (int k = 0; k < 3; ++k)
                {
                    if (proj[k] < pmin[k]) pmin[k] = proj[k];
                    if (proj[k] > pmax[k]) pmax[k] = proj[k];
                }
            }
        }

        if (!csm_only && player_caster_count > 0 && pmin[0] < pmax[0] && pmin[1] < pmax[1] && pmin[2] < pmax[2])
        {
            const float dx_car = has_car_bounds ? (car_wmax[0] - car_wmin[0]) : (pmax[0] - pmin[0]);
            const float dy_car = has_car_bounds ? (car_wmax[1] - car_wmin[1]) : (pmax[1] - pmin[1]);
            const float dz_car = has_car_bounds ? (car_wmax[2] - car_wmin[2]) : (pmax[2] - pmin[2]);
            const float r_exact = (std::max)(
                0.5f * std::sqrt(dx_car * dx_car + dy_car * dy_car + dz_car * dz_car),
                0.5f * (std::max)(pmax[0] - pmin[0], pmax[1] - pmin[1])) + 0.75f;
            if (r_exact > 0.2f && r_exact < 25.f && std::isfinite(r_exact))
            {
                if (stable_player_radius <= 0.f || r_exact > stable_player_radius || r_exact < stable_player_radius * 0.72f)
                    stable_player_radius = std::ceil((r_exact * 1.10f) * 4.f) * 0.25f;
                const float half_extent = stable_player_radius;
                const double d_texel = (2.0 * double(half_extent)) / double(player_shadow_size);
                const double d_cx = std::floor((0.5 * (double(pmin[0]) + double(pmax[0]))) / d_texel) * d_texel;
                const double d_cy = std::floor((0.5 * (double(pmin[1]) + double(pmax[1]))) / d_texel) * d_texel;
                const double d_cz = std::floor(0.5 * (double(pmin[2]) + double(pmax[2])));
                const std::array<float, 3> origin{
                    float(sun_r[0] * d_cx + sun_u[0] * d_cy + sun_fwd[0] * d_cz),
                    float(sun_r[1] * d_cx + sun_u[1] * d_cy + sun_fwd[1] * d_cz),
                    float(sun_r[2] * d_cx + sun_u[2] * d_cy + sun_fwd[2] * d_cz)};
                const float z_near = (pmin[2] - float(d_cz)) - 2.0f;
                const float z_far = (pmax[2] - float(d_cz)) + (parked ? 12.f : 40.f);
                const float inv_half = 1.f / half_extent;
                const float inv_z = 1.f / (std::max)(z_far - z_near, 1.f);
                const auto eye_to_clip = build_light_clip(origin, inv_half, z_near, inv_z);

                SDL_GPUDepthStencilTargetInfo depth_target_info{};
                depth_target_info.texture = player_shadow_map;
                depth_target_info.clear_depth = 1.f;
                depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
                depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
                depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                depth_target_info.cycle = false;
                auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
                if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }
                const SDL_GPUViewport vp{0, 0, float(player_shadow_size), float(player_shadow_size), 0, 1};
                const SDL_Rect sc{0, 0, int(player_shadow_size), int(player_shadow_size)};
                SDL_SetGPUViewport(pass, &vp);
                SDL_SetGPUScissor(pass, &sc);
                SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
                SDL_GPUBuffer* bound_vb = nullptr;
                SDL_GPUBuffer* bound_ib = nullptr;
                uint32_t bound_vb_off = UINT32_MAX;
                for (size_t i = 0; i < shadow_casters.size(); ++i)
                    if (shadow_casters[i].is_player_car && world_info[i].valid)
                        submit_caster(cmd, pass, shadow_casters[i], eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib);
                SDL_EndGPURenderPass(pass);

                frame_shadows.has_player = true;
                frame_shadows.player_origin = {origin[0], origin[1], origin[2], inv_half};
                frame_shadows.player_depth_range = {z_near, inv_z, 1.f / float(player_shadow_size), 1.f};
            }
        }

        // 2. World directional shadow atlas:
        //    - Outdoor races: 4-cascade 4096x4096 CSM (2x2 8192x8192 atlas) across all casters.
        //    - Indoor parked scenes (Garage / Showroom): tight 4096x4096 Cascade 0 for
        //      non-ceiling room props, railings, toolboxes, workbenches, and second cars.
        if (!parked)
        {
            const auto& m = current_camera.projection;
            const float focal_x = std::abs(m[0] / m[11]);
            const float focal_y = std::abs(m[5] / m[11]);
            const float off_x = m[8] / m[11];
            const float off_y = m[9] / m[11];
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            static constexpr float split_near[sun_cascade_count]{0.1f, 16.f, 52.f, 155.f};
            static constexpr float split_far[sun_cascade_count]{20.f, 62.f, 175.f, 460.f};
            static constexpr float radius_step[sun_cascade_count]{1.f, 2.f, 5.f, 10.f};
            const float k2 = (1.f / (focal_x * focal_x)) + (1.f / (focal_y * focal_y));

            struct CascadePlan
            {
                std::array<float, 3> origin{};
                float cx = 0, cy = 0, radius = 0;
                std::array<float, 16> eye_to_clip{};
                std::array<float, 16> world_to_clip{};
            } plans[sun_cascade_count]{};

            for (unsigned c = 0; c < sun_cascade_count; ++c)
            {
                // Compute rotation-invariant minimum enclosing sphere strictly in view space.
                const float zn = split_near[c];
                const float zf = split_far[c];
                const float zc = (std::min)(zf, 0.5f * (zf + zn) * (1.f + k2));
                const float ec_x = (-off_x * zc / focal_x) * sx;
                const float ec_y = (-off_y * zc / focal_y) * sy;
                const float ec_z = zc * sz;
                float max_r2 = 0.f;
                for (int zi = 0; zi < 2; ++zi)
                {
                    const float z = zi ? zf : zn;
                    for (int yi = 0; yi < 2; ++yi)
                    {
                        const float ny = yi ? 1.f : -1.f;
                        for (int xi = 0; xi < 2; ++xi)
                        {
                            const float nx = xi ? 1.f : -1.f;
                            const float ex = ((nx - off_x) * z / focal_x) * sx;
                            const float ey = ((ny - off_y) * z / focal_y) * sy;
                            const float ez = z * sz;
                            const float dx = ex - ec_x, dy = ey - ec_y, dz = ez - ec_z;
                            const float r2 = dx * dx + dy * dy + dz * dz;
                            if (r2 > max_r2) max_r2 = r2;
                        }
                    }
                }
                const float r_exact = std::sqrt(max_r2);
                const float step = radius_step[c];
                if (stable_cascade_radius[c] <= 0.f || r_exact > stable_cascade_radius[c] || r_exact < stable_cascade_radius[c] * 0.72f)
                    stable_cascade_radius[c] = std::ceil((r_exact * 1.08f) / step) * step;
                const float radius = stable_cascade_radius[c];

                const std::array<double, 3> center{
                    double(ec_x) * inv[0] + double(ec_y) * inv[4] + double(ec_z) * inv[8]  + double(inv[12]),
                    double(ec_x) * inv[1] + double(ec_y) * inv[5] + double(ec_z) * inv[9]  + double(inv[13]),
                    double(ec_x) * inv[2] + double(ec_y) * inv[6] + double(ec_z) * inv[10] + double(inv[14])};
                const double d_texel = (2.0 * double(radius)) / double(sun_cascade_size);
                const double dot_r = center[0] * sun_r[0] + center[1] * sun_r[1] + center[2] * sun_r[2];
                const double dot_u = center[0] * sun_u[0] + center[1] * sun_u[1] + center[2] * sun_u[2];
                const double dot_f = center[0] * sun_fwd[0] + center[1] * sun_fwd[1] + center[2] * sun_fwd[2];
                const double d_cx = std::floor(dot_r / d_texel) * d_texel;
                const double d_cy = std::floor(dot_u / d_texel) * d_texel;
                const double d_cz = std::floor(dot_f);
                const std::array<float, 3> origin{
                    float(sun_r[0] * d_cx + sun_u[0] * d_cy + sun_fwd[0] * d_cz),
                    float(sun_r[1] * d_cx + sun_u[1] * d_cy + sun_fwd[1] * d_cz),
                    float(sun_r[2] * d_cx + sun_u[2] * d_cy + sun_fwd[2] * d_cz)};
                const float z_near = -(std::max)(radius * 4.0f, 450.f);
                const float z_far = (std::max)(radius * 3.0f, 250.f);
                const float inv_half = 1.f / radius;
                const float inv_z = 1.f / (z_far - z_near);
                const auto w2c = build_world_to_light_clip(origin, inv_half, z_near, inv_z);
                plans[c] = {origin, float(d_cx), float(d_cy), radius, mul4x4(w2c, eye_to_world_col), w2c};
                frame_shadows.sun_origins[c] = {origin[0], origin[1], origin[2], inv_half};
                frame_shadows.sun_depth_ranges[c] = {z_near, inv_z, split_near[c], split_far[c]};
            }

            struct CasterCull { float min_x, max_x, min_y, max_y; bool bounded; bool valid; };
            static thread_local std::vector<CasterCull> culls;
            culls.clear();
            culls.resize(shadow_casters.size());
            for (size_t i = 0; i < shadow_casters.size(); ++i)
            {
                const auto& d = shadow_casters[i];
                const auto& wi = world_info[i];
                if (!wi.valid || (frame_shadows.has_player && d.is_player_car))
                {
                    culls[i].valid = false;
                    continue;
                }
                culls[i].valid = true;
                if (!wi.bounded)
                {
                    culls[i].bounded = false;
                    continue;
                }
                float x0 = FLT_MAX, x1 = -FLT_MAX, y0 = FLT_MAX, y1 = -FLT_MAX;
                for (unsigned corner = 0; corner < 8u; ++corner)
                {
                    const float px = dot3(wi.corners[corner], sun_r), py = dot3(wi.corners[corner], sun_u);
                    if (px < x0) x0 = px; if (px > x1) x1 = px;
                    if (py < y0) y0 = py; if (py > y1) y1 = py;
                }
                culls[i] = {x0, x1, y0, y1, true, true};
            }

            SDL_GPUDepthStencilTargetInfo depth_target_info{};
            depth_target_info.texture = sun_shadow_atlas;
            depth_target_info.clear_depth = 1.f;
            depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
            depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
            depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
            depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
            depth_target_info.cycle = false;
            auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
            if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }
            SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
            SDL_GPUBuffer* bound_vb = nullptr;
            SDL_GPUBuffer* bound_ib = nullptr;
            uint32_t bound_vb_off = UINT32_MAX;
            const auto chunk_overlaps = [&](const CourseShadowChunk& ch, const CascadePlan& plan) -> bool
            {
                const float cx_box = 0.5f * (ch.wmin[0] + ch.wmax[0]);
                const float cy_box = 0.5f * (ch.wmin[1] + ch.wmax[1]);
                const float cz_box = 0.5f * (ch.wmin[2] + ch.wmax[2]);
                const float ex = 0.5f * (ch.wmax[0] - ch.wmin[0]);
                const float ey = 0.5f * (ch.wmax[1] - ch.wmin[1]);
                const float ez = 0.5f * (ch.wmax[2] - ch.wmin[2]);
                const float pr = cx_box * sun_r[0] + cy_box * sun_r[1] + cz_box * sun_r[2];
                const float er = ex * std::abs(sun_r[0]) + ey * std::abs(sun_r[1]) + ez * std::abs(sun_r[2]);
                if (pr + er < plan.cx - plan.radius || pr - er > plan.cx + plan.radius) return false;
                const float pu = cx_box * sun_u[0] + cy_box * sun_u[1] + cz_box * sun_u[2];
                const float eu = ex * std::abs(sun_u[0]) + ey * std::abs(sun_u[1]) + ez * std::abs(sun_u[2]);
                if (pu + eu < plan.cy - plan.radius || pu - eu > plan.cy + plan.radius) return false;
                return true;
            };

            for (unsigned c = 0; c < sun_cascade_count; ++c)
            {
                const auto& plan = plans[c];
                const unsigned col = c & 1u;
                const unsigned row = c >> 1u;
                const SDL_GPUViewport vp{float(col * sun_cascade_size), float(row * sun_cascade_size), float(sun_cascade_size), float(sun_cascade_size), 0, 1};
                const SDL_Rect sc{int(col * sun_cascade_size), int(row * sun_cascade_size), int(sun_cascade_size), int(sun_cascade_size)};
                SDL_SetGPUViewport(pass, &vp);
                SDL_SetGPUScissor(pass, &sc);

                // Static camera-independent course shadow cache: immune to main-camera frustum and PVS culling.
                if (use_course_cache)
                {
                    if (course_shadow_cache.opaque_vb && course_shadow_cache.opaque_ib && !course_shadow_cache.opaque_chunks.empty())
                    {
                        auto* pipe = shadow_depth_pipeline(12u, 0u, false, false);
                        if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                        const SDL_GPUBufferBinding vb{course_shadow_cache.opaque_vb, 0};
                        const SDL_GPUBufferBinding ib{course_shadow_cache.opaque_ib, 0};
                        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                        SDL_PushGPUVertexUniformData(cmd, 0, plan.world_to_clip.data(), sizeof(plan.world_to_clip));
                        // Coalesce consecutive overlapping opaque chunks with contiguous index ranges into fewer draw calls.
                        uint32_t run_first = 0, run_count = 0;
                        for (const auto& ch : course_shadow_cache.opaque_chunks)
                        {
                            if (!chunk_overlaps(ch, plan)) continue;
                            if (run_count && ch.first_index == run_first + run_count)
                            {
                                run_count += ch.index_count;
                            }
                            else
                            {
                                if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                                run_first = ch.first_index;
                                run_count = ch.index_count;
                            }
                        }
                        if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                        bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
                    }
                    if (c < 3u && course_shadow_cache.alpha_vb && course_shadow_cache.alpha_ib && !course_shadow_cache.alpha_chunks.empty())
                    {
                        auto* pipe = shadow_depth_pipeline(20u, 12u, false, true);
                        if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                        const SDL_GPUBufferBinding vb{course_shadow_cache.alpha_vb, 0};
                        const SDL_GPUBufferBinding ib{course_shadow_cache.alpha_ib, 0};
                        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                        SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                        SDL_PushGPUVertexUniformData(cmd, 0, plan.world_to_clip.data(), sizeof(plan.world_to_clip));
                        const std::array<float, 4> alpha_params{0.35f, float(SDL_GPU_COMPAREOP_GREATER_OR_EQUAL), 0.f, 0.f};
                        SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
                        SDL_GPUTexture* bound_tex = nullptr;
                        SDL_GPUSampler* bound_smp = nullptr;
                        // Skip tiny sub-texel alpha foliage/sign fragments in distant cascades (52..175m)
                        // and coalesce consecutive same-texture contiguous index ranges.
                        const float min_alpha_extent = (c <= 1u) ? 0.f : 1.5f;
                        uint32_t run_first = 0, run_count = 0;
                        for (const auto& ch : course_shadow_cache.alpha_chunks)
                        {
                            if (!ch.alpha_texture || !ch.alpha_sampler) continue;
                            if (min_alpha_extent > 0.f)
                            {
                                const float max_ext = (std::max)({ch.wmax[0] - ch.wmin[0], ch.wmax[1] - ch.wmin[1], ch.wmax[2] - ch.wmin[2]});
                                if (max_ext < min_alpha_extent) continue;
                            }
                            if (!chunk_overlaps(ch, plan)) continue;
                            if (ch.alpha_texture != bound_tex || ch.alpha_sampler != bound_smp)
                            {
                                if (run_count)
                                {
                                    SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                                    run_count = 0;
                                }
                                const SDL_GPUTextureSamplerBinding smp{ch.alpha_texture, ch.alpha_sampler};
                                SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
                                bound_tex = ch.alpha_texture;
                                bound_smp = ch.alpha_sampler;
                                run_first = ch.first_index;
                                run_count = ch.index_count;
                            }
                            else if (run_count && ch.first_index == run_first + run_count)
                            {
                                run_count += ch.index_count;
                            }
                            else
                            {
                                if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                                run_first = ch.first_index;
                                run_count = ch.index_count;
                            }
                        }
                        if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                        bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
                    }
                }

                if (!csm_only)
                {
                    for (size_t i = 0; i < shadow_casters.size(); ++i)
                    {
                        const auto& cu = culls[i];
                        if (!cu.valid) continue;
                        if (cu.bounded && (cu.max_x < plan.cx - plan.radius || cu.min_x > plan.cx + plan.radius ||
                                           cu.max_y < plan.cy - plan.radius || cu.min_y > plan.cy + plan.radius))
                            continue;
                        submit_caster(cmd, pass, shadow_casters[i], plan.eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib);
                    }
                }
            }
            SDL_EndGPURenderPass(pass);
            frame_shadows.has_csm = true;
        }
        else
        {
            // Parked / indoor scenes: cast directional shadows from low room props
            // (railings, signs, workbenches, tool cabinets, second cars) while skipping
            // ceiling/roof meshes above ceiling_cutoff so indoor rooms stay illuminated.
            const float ceiling_cutoff = has_car_bounds ? (car_wmax[1] + 0.85f) : 2.25f;
            const std::array<float, 3> center = has_car_bounds
                ? std::array<float, 3>{(car_wmin[0] + car_wmax[0]) * 0.5f, (car_wmin[1] + car_wmax[1]) * 0.5f, (car_wmin[2] + car_wmax[2]) * 0.5f}
                : std::array<float, 3>{0.f, 0.7f, 0.f};
            unsigned prop_casters = 0;
            for (size_t i = 0; i < shadow_casters.size(); ++i)
            {
                const auto& d = shadow_casters[i];
                const auto& wi = world_info[i];
                if (!wi.valid || (frame_shadows.has_player && d.is_player_car)) continue;
                if (wi.bounded && (wi.wmax[1] > ceiling_cutoff || (wi.wmax[1] - wi.wmin[1]) < 0.08f)) continue;
                if (!wi.bounded && !d.is_car) continue;
                ++prop_casters;
            }
            if (prop_casters > 0)
            {
                constexpr float radius = 9.0f;
                const float texel = (2.f * radius) / float(sun_cascade_size);
                const float cx = std::floor(dot3(center, sun_r) / texel) * texel;
                const float cy = std::floor(dot3(center, sun_u) / texel) * texel;
                const float cz = dot3(center, sun_fwd);
                const std::array<float, 3> origin{
                    sun_r[0] * cx + sun_u[0] * cy + sun_fwd[0] * cz,
                    sun_r[1] * cx + sun_u[1] * cy + sun_fwd[1] * cz,
                    sun_r[2] * cx + sun_u[2] * cy + sun_fwd[2] * cz};
                constexpr float z_near = -18.f;
                constexpr float z_far = 18.f;
                constexpr float inv_half = 1.f / radius;
                constexpr float inv_z = 1.f / (z_far - z_near);
                const auto eye_to_clip = build_light_clip(origin, inv_half, z_near, inv_z);

                SDL_GPUDepthStencilTargetInfo depth_target_info{};
                depth_target_info.texture = sun_shadow_atlas;
                depth_target_info.clear_depth = 1.f;
                depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
                depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
                depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                depth_target_info.cycle = false;
                auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
                if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }
                const SDL_GPUViewport vp{0, 0, float(sun_cascade_size), float(sun_cascade_size), 0, 1};
                const SDL_Rect sc{0, 0, int(sun_cascade_size), int(sun_cascade_size)};
                SDL_SetGPUViewport(pass, &vp);
                SDL_SetGPUScissor(pass, &sc);
                SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
                SDL_GPUBuffer* bound_vb = nullptr;
                SDL_GPUBuffer* bound_ib = nullptr;
                uint32_t bound_vb_off = UINT32_MAX;
                for (size_t i = 0; i < shadow_casters.size(); ++i)
                {
                    const auto& d = shadow_casters[i];
                    const auto& wi = world_info[i];
                    if (!wi.valid || (frame_shadows.has_player && d.is_player_car)) continue;
                    if (wi.bounded && (wi.wmax[1] > ceiling_cutoff || (wi.wmax[1] - wi.wmin[1]) < 0.08f)) continue;
                    if (!wi.bounded && !d.is_car) continue;
                    submit_caster(cmd, pass, d, eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib);
                }
                SDL_EndGPURenderPass(pass);
                frame_shadows.has_csm = true;
                frame_shadows.sun_origins[0] = {origin[0], origin[1], origin[2], inv_half};
                frame_shadows.sun_depth_ranges[0] = {z_near, inv_z, 0.05f, 38.f};
                for (unsigned ci = 1; ci < sun_cascade_count; ++ci)
                {
                    frame_shadows.sun_origins[ci] = {0.f, 0.f, 0.f, 0.f};
                    frame_shadows.sun_depth_ranges[ci] = {0.f, 0.f, 1e6f, 0.f};
                }
            }
        }
    }

    // 3. 6-face omni-directional point-light shadow atlas (1536x1536 per face = 4608x3072)
    //    for local scene lights (e.g. Garage & Showroom overhead light at (0, 2.0, 0),
    //    Course 39 tunnel point light, etc.). Because the point light sits inside the room
    //    below the ceiling, ALL casters (car, wheels, railings, toolboxes, workbenches, walls)
    //    cast true 360-degree perspective shadows with zero ceiling self-occlusion.
    if (has_local_point)
    {
        const auto& pt = stage_lighting.local_lights[0];
        const auto& lp = pt.world_pos;
        const float z_near = 0.20f;
        const float z_far = parked ? std::clamp(pt.range, 6.f, 14.f) : std::clamp(pt.range, 8.f, 50.f);
        const float pt_ceiling_cutoff = has_car_bounds ? (car_wmax[1] + 0.95f) : 2.35f;
        const float a = z_far / (z_far - z_near);
        const float b = -(z_far * z_near) / (z_far - z_near);

        struct CubeFace
        {
            std::array<float, 3> right, up, fwd;
        };
        static constexpr CubeFace faces[6]{
            {{ 0.f, 0.f,-1.f}, {0.f, 1.f, 0.f}, { 1.f, 0.f, 0.f}}, // 0: +X
            {{ 0.f, 0.f, 1.f}, {0.f, 1.f, 0.f}, {-1.f, 0.f, 0.f}}, // 1: -X
            {{ 1.f, 0.f, 0.f}, {0.f, 0.f,-1.f}, { 0.f, 1.f, 0.f}}, // 2: +Y
            {{ 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, { 0.f,-1.f, 0.f}}, // 3: -Y (downward onto car & floor)
            {{ 1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, { 0.f, 0.f, 1.f}}, // 4: +Z
            {{-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, { 0.f, 0.f,-1.f}}, // 5: -Z
        };

        if (!point_shadow_atlas)
        {
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
            desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
            desc.width = point_shadow_size * point_atlas_cols;
            desc.height = point_shadow_size * point_atlas_rows;
            desc.layer_count_or_depth = desc.num_levels = 1;
            point_shadow_atlas = SDL_CreateGPUTexture(device, &desc);
            if (!point_shadow_atlas) throw std::runtime_error(SDL_GetError());
        }

        SDL_GPUDepthStencilTargetInfo depth_target_info{};
        depth_target_info.texture = point_shadow_atlas;
        depth_target_info.clear_depth = 1.f;
        depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
        depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
        depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        depth_target_info.cycle = false;
        auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
        if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }

        SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
        SDL_GPUBuffer* bound_vb = nullptr;
        SDL_GPUBuffer* bound_ib = nullptr;
        uint32_t bound_vb_off = UINT32_MAX;

        for (unsigned f = 0; f < 6u; ++f)
        {
            const unsigned col = f % point_atlas_cols;
            const unsigned row = f / point_atlas_cols;
            const SDL_GPUViewport vp{float(col * point_shadow_size), float(row * point_shadow_size),
                                     float(point_shadow_size), float(point_shadow_size), 0.f, 1.f};
            const SDL_Rect sc{int(col * point_shadow_size), int(row * point_shadow_size),
                              int(point_shadow_size), int(point_shadow_size)};
            SDL_SetGPUViewport(pass, &vp);
            SDL_SetGPUScissor(pass, &sc);

            const auto& r = faces[f].right;
            const auto& u = faces[f].up;
            const auto& fwd = faces[f].fwd;
            const std::array<float, 16> world_to_clip{
                r[0],      r[1],      r[2],      -dot3(lp, r),
                u[0],      u[1],      u[2],      -dot3(lp, u),
                a * fwd[0], a * fwd[1], a * fwd[2], -a * dot3(lp, fwd) + b,
                fwd[0],    fwd[1],    fwd[2],    -dot3(lp, fwd)};
            const auto eye_to_clip = mul4x4(world_to_clip, eye_to_world_col);

            for (size_t i = 0; i < shadow_casters.size(); ++i)
            {
                const auto& d = shadow_casters[i];
                const auto& wi = world_info[i];
                if (!wi.valid) continue;
                if (parked && !d.is_car)
                {
                    if (!wi.bounded) continue;
                    if (wi.wmax[1] > pt_ceiling_cutoff || (wi.wmax[1] - wi.wmin[1]) < 0.08f) continue;
                }
                if (wi.bounded)
                {
                    const std::array<float, 3> delta{wi.center[0] - lp[0], wi.center[1] - lp[1], wi.center[2] - lp[2]};
                    const float dz = dot3(delta, fwd);
                    if (dz + wi.radius <= z_near || dz - wi.radius >= z_far) continue;
                    const float dx = std::abs(dot3(delta, r));
                    const float dy = std::abs(dot3(delta, u));
                    const float max_extent = (std::max)(dz, 0.f) + wi.radius * 1.45f;
                    if (dx - wi.radius > max_extent || dy - wi.radius > max_extent) continue;
                }
                submit_caster(cmd, pass, d, eye_to_clip, bound_pipe, bound_vb, bound_vb_off, bound_ib);
            }
        }
        SDL_EndGPURenderPass(pass);

        frame_shadows.has_point = true;
        frame_shadows.point_pos = {lp[0], lp[1], lp[2], z_far};
        // In indoor parked scenes (Garage/Showroom), give the overhead lamp a strong, realistic
        // direct-shadow share so it visibly casts a crisp grounded shadow beneath the car & props.
        const float pt_weight = parked ? std::clamp((std::max)(pt.weight * 1.35f, 0.38f), 0.38f, 0.92f)
                                       : std::clamp(pt.weight, 0.12f, 0.85f);
        frame_shadows.point_color = {pt.diffuse_linear[0], pt.diffuse_linear[1], pt.diffuse_linear[2], pt_weight};
        frame_shadows.point_atten = {pt.attenuation[0], pt.attenuation[1], pt.attenuation[2], 1.f / float(point_shadow_size)};
        // Physical light radius (0.14 m overhead fluorescent/fixture) drives PCSS penumbra softness:
        // razor-sharp where tires touch the floor, smoothly feathered further from occluders.
        const float dir_weight = dir_basis_valid ? std::clamp(depth_info.key_light[3], 0.f, 0.95f) : 0.f;
        frame_shadows.point_proj = {z_near, z_far, parked ? 0.14f : 0.20f, dir_weight};
    }
}

void XboxGraphics::sample_race_headlights(Cpu& cpu)
{
    sampled_headlights = {};
    if (!use_modern_headlights()) return;

    const uint32_t scene_id = cpu.rd32(0x51fc60);
    if (scene_id != 3u && scene_id != 4u && scene_id != 5u) return;

    const uint32_t course_id = stage_lighting.valid ? stage_lighting.course_id : cpu.rd32(0x5235cc);
    if (course_id >= 48u) return;

    // Combine original Xbox headlight activation (DAT_004e42f0 set by 0x11f6d0 / 0x5a7e0),
    // course lighting table spotlight/night state, and evening/dusk stage list.
    const bool game_lamps_on = cpu.rd8(0x4e42f0) != 0;
    const bool evening = sgt::evening_course(course_id);
    const bool night = stage_lighting.valid && (stage_lighting.is_night || stage_lighting.has_headlights);
    if (!game_lamps_on && !evening && !night) return;

    float beam_scale = 1.00f;
    if (!night && stage_lighting.valid)
    {
        const float sun = std::clamp(stage_lighting.sun_strength, 0.0f, 1.0f);
        beam_scale = std::clamp(0.48f - 0.30f * sun, 0.16f, 0.48f);
    }

    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    const auto cross3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) -> std::array<float, 3> {
        return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    };
    const auto norm3 = [&](const std::array<float, 3>& v, std::array<float, 3>& out) -> bool {
        const float len2 = dot3(v, v);
        if (!std::isfinite(len2) || len2 < 1e-6f) return false;
        const float inv = 1.0f / std::sqrt(len2);
        out = {v[0] * inv, v[1] * inv, v[2] * inv};
        return true;
    };

    const std::array<float, 3> cam_pos{current_inv_view[12], current_inv_view[13], current_inv_view[14]};
    uint32_t car_count = cpu.rd32(0x523274);
    if (car_count == 0u || car_count > 16u) car_count = 6u;

    struct Candidate
    {
        HeadlightSource lamp;
        float dist_sq = 0.0f;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(car_count);

    constexpr float dip_cos = 0.99966202f; // cos(0.026 rad, ~1.5 deg low-beam downward aim)
    constexpr float dip_sin = 0.02599707f; // sin(0.026 rad)

    // Car structs and model descriptors live in Xbox VirtualAlloc (0x10000000..0x30000000),
    // static XBE memory (<0x04000000), or contiguous physical memory (0x80000000..0x84000000).
    const auto valid_race_ptr = [](uint32_t addr, uint32_t size) -> bool {
        if (addr < 0x10000u || addr + size <= addr) return false;
        const uint32_t end = addr + size;
        if (end <= 0x04000000u) return true;
        if (addr >= 0x10000000u && end <= 0x30000000u) return true;
        if (addr >= 0x80000000u && end <= 0x84000000u) return true;
        return false;
    };

    for (uint32_t slot = 0; slot < car_count; ++slot)
    {
        const uint32_t car_ptr = cpu.rd32(0x4e3f38u + slot * 4u);
        if (!valid_race_ptr(car_ptr, 0x440u)) continue;

        std::array<float, 16> m{};
        bool finite_mat = true;
        for (unsigned k = 0; k < 16u; ++k)
        {
            m[k] = cpu.rdf32(car_ptr + 0x100u + k * 4u);
            if (!std::isfinite(m[k])) { finite_mat = false; break; }
        }
        if (!finite_mat) continue;

        std::array<float, 3> car_right{}, car_up{}, car_fwd{};
        if (!norm3({m[0], m[1], m[2]}, car_right) ||
            !norm3({m[4], m[5], m[6]}, car_up) ||
            !norm3({m[8], m[9], m[10]}, car_fwd))
            continue;

        const std::array<float, 3> car_pos{m[12], m[13], m[14]};
        const float dx = car_pos[0] - cam_pos[0];
        const float dy = car_pos[1] - cam_pos[1];
        const float dz = car_pos[2] - cam_pos[2];
        const float dist_sq = dx * dx + dy * dy + dz * dz;
        if (slot != 0u && dist_sq > 135.0f * 135.0f) continue;

        float local_y = 0.68f;
        float local_z = 2.05f;
        float half_sep = 0.58f;

        const uint32_t model_id = cpu.rd32(car_ptr + 0x60u);
        float model_height = 0.30f;
        const uint32_t model_info = cpu.rd32(car_ptr + 0x6cu);
        if (valid_race_ptr(model_info, 0x38u))
        {
            const float h = cpu.rdf32(model_info + 0x34u);
            if (std::isfinite(h) && h > -1.0f && h < 2.0f) model_height = h;
        }
        if (model_id < 175u)
        {
            const uint32_t lamp_ptr = cpu.rd32(0x405e48u + model_id * 4u);
            if (valid_race_ptr(lamp_ptr, 24u))
            {
                const float lx = cpu.rdf32(lamp_ptr + 0u);
                const float ly = cpu.rdf32(lamp_ptr + 4u);
                const float lz = cpu.rdf32(lamp_ptr + 8u);
                const float rx = cpu.rdf32(lamp_ptr + 12u);
                const float ry = cpu.rdf32(lamp_ptr + 16u);
                const float rz = cpu.rdf32(lamp_ptr + 20u);
                if (std::isfinite(lx) && std::isfinite(ly) && std::isfinite(lz) &&
                    std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz))
                {
                    local_y = std::clamp(0.5f * (ly + ry) * 0.1f + model_height, 0.42f, 1.15f);
                    local_z = std::clamp(0.5f * (lz + rz) * 0.1f + 0.14f, 1.20f, 2.80f);
                    half_sep = std::clamp(0.5f * std::abs(rx - lx) * 0.1f, 0.38f, 0.90f);
                }
            }
        }

        std::array<float, 3> beam_fwd{};
        if (!norm3({car_fwd[0] * dip_cos - car_up[0] * dip_sin,
                    car_fwd[1] * dip_cos - car_up[1] * dip_sin,
                    car_fwd[2] * dip_cos - car_up[2] * dip_sin}, beam_fwd))
            continue;

        std::array<float, 3> beam_right{};
        if (!norm3(cross3(car_up, beam_fwd), beam_right)) continue;
        if (dot3(beam_right, car_right) < 0.0f)
            beam_right = {-beam_right[0], -beam_right[1], -beam_right[2]};

        std::array<float, 3> beam_up{};
        if (!norm3(cross3(beam_fwd, beam_right), beam_up)) continue;
        if (dot3(beam_up, car_up) < 0.0f)
            beam_up = {-beam_up[0], -beam_up[1], -beam_up[2]};

        float intensity = 1.0f;
        const float tunnel_tint = cpu.rdf32(car_ptr + 0x42cu);
        if (std::isfinite(tunnel_tint) && tunnel_tint > 0.1f && tunnel_tint < 0.88f)
        {
            const float tunnel_factor = std::clamp((0.88f - tunnel_tint) / 0.38f, 0.0f, 1.0f);
            intensity = 1.0f + 0.28f * tunnel_factor;
        }

        HeadlightSource src{};
        src.car_slot = slot;
        src.eye = {
            car_pos[0] + car_up[0] * local_y + car_fwd[0] * local_z,
            car_pos[1] + car_up[1] * local_y + car_fwd[1] * local_z,
            car_pos[2] + car_up[2] * local_y + car_fwd[2] * local_z};
        src.forward = beam_fwd;
        src.right = beam_right;
        src.up = beam_up;
        src.half_sep = half_sep;
        src.intensity = intensity;
        candidates.push_back({src, dist_sq});
    }

    if (candidates.empty()) return;

    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if ((a.lamp.car_slot == 0u) != (b.lamp.car_slot == 0u)) return a.lamp.car_slot == 0u;
        return a.dist_sq < b.dist_sq;
    });

    const unsigned count = (std::min)(unsigned(candidates.size()), max_headlight_cars);
    sampled_headlights.active = true;
    sampled_headlights.beam_scale = beam_scale;
    sampled_headlights.count = count;
    for (unsigned i = 0; i < count; ++i)
        sampled_headlights.lamps[i] = candidates[i].lamp;
}

void XboxGraphics::render_headlight_shadow_maps(SDL_GPUTexture* source)
{
    frame_headlights = sampled_headlights;
    frame_headlights.has_shadows = false;

    ensure_shadow_compare_sampler();

    if (!use_shadows || !frame_headlights.active || frame_headlights.count == 0u ||
        shadow_casters_target != source || shadow_casters.empty() || !current_camera.valid)
        return;

    if (!headlight_shadow_atlas)
    {
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        desc.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = headlight_shadow_size * headlight_atlas_cols;
        desc.height = headlight_shadow_size * headlight_atlas_rows;
        desc.layer_count_or_depth = desc.num_levels = 1;
        headlight_shadow_atlas = SDL_CreateGPUTexture(device, &desc);
        if (!headlight_shadow_atlas) throw std::runtime_error(SDL_GetError());
    }

    const auto& inv = current_inv_view;
    const std::array<float, 16> eye_to_world_col{
        inv[0], inv[4], inv[8],  inv[12],
        inv[1], inv[5], inv[9],  inv[13],
        inv[2], inv[6], inv[10], inv[14],
        inv[3], inv[7], inv[11], inv[15]};

    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    const auto mul4x4 = [](const std::array<float, 16>& a, const std::array<float, 16>& b) {
        std::array<float, 16> out{};
        for (unsigned r = 0; r < 4; ++r)
            for (unsigned c = 0; c < 4; ++c)
                out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] +
                                 a[r * 4 + 2] * b[2 * 4 + c] + a[r * 4 + 3] * b[3 * 4 + c];
        return out;
    };
    const auto caster_valid = [&](const ShadowCasterDraw& d) {
        if (!d.vb || !d.count) return false;
        if (d.static_generation && d.static_generation != static_cache_generation) return false;
        if (d.vb_generation && d.vb_generation != mesh_generation) return false;
        if (d.indexed && !d.ib) return false;
        if (d.indexed && d.ib_generation && d.ib_generation != strip_index_generation) return false;
        return true;
    };

    struct CasterWorldBox
    {
        bool valid = false;
        bool bounded = false;
        std::array<std::array<float, 3>, 8> corners{};
    };
    std::vector<CasterWorldBox> boxes(shadow_casters.size());
    for (size_t i = 0; i < shadow_casters.size(); ++i)
    {
        const auto& d = shadow_casters[i];
        if (!caster_valid(d)) continue;
        boxes[i].valid = true;
        if (d.has_bounds)
        {
            const auto obj_to_world = mul4x4(eye_to_world_col, d.model_view);
            for (unsigned c = 0; c < 8u; ++c)
            {
                const float lx = (c & 1u) ? d.local_max[0] : d.local_min[0];
                const float ly = (c & 2u) ? d.local_max[1] : d.local_min[1];
                const float lz = (c & 4u) ? d.local_max[2] : d.local_min[2];
                boxes[i].corners[c] = {
                    obj_to_world[0] * lx + obj_to_world[1] * ly + obj_to_world[2] * lz + obj_to_world[3],
                    obj_to_world[4] * lx + obj_to_world[5] * ly + obj_to_world[6] * lz + obj_to_world[7],
                    obj_to_world[8] * lx + obj_to_world[9] * ly + obj_to_world[10] * lz + obj_to_world[11]};
            }
            boxes[i].bounded = true;
        }
    }

    constexpr float fx = 1.0f;
    constexpr float fy = 1.5f;
    constexpr float z_near = 0.25f;
    constexpr float z_far = 95.0f;
    constexpr float a = z_far / (z_far - z_near);
    constexpr float b = -(z_far * z_near) / (z_far - z_near);

    auto* cmd = draw_commands();
    SDL_GPUDepthStencilTargetInfo depth_target_info{};
    depth_target_info.texture = headlight_shadow_atlas;
    depth_target_info.clear_depth = 1.f;
    depth_target_info.load_op = SDL_GPU_LOADOP_CLEAR;
    depth_target_info.store_op = SDL_GPU_STOREOP_STORE;
    depth_target_info.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    depth_target_info.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    depth_target_info.cycle = false;
    auto* pass = SDL_BeginGPURenderPass(cmd, nullptr, 0, &depth_target_info);
    if (!pass) { cancel_draws(); throw std::runtime_error(SDL_GetError()); }

    SDL_GPUGraphicsPipeline* bound_pipe = nullptr;
    SDL_GPUBuffer* bound_vb = nullptr;
    SDL_GPUBuffer* bound_ib = nullptr;
    uint32_t bound_vb_off = UINT32_MAX;

    for (unsigned l = 0; l < frame_headlights.count; ++l)
    {
        const auto& lamp = frame_headlights.lamps[l];
        const unsigned col = l % headlight_atlas_cols;
        const unsigned row = l / headlight_atlas_cols;
        const SDL_GPUViewport vp{
            float(col * headlight_shadow_size), float(row * headlight_shadow_size),
            float(headlight_shadow_size), float(headlight_shadow_size), 0.f, 1.f};
        const SDL_Rect sc{
            int(col * headlight_shadow_size), int(row * headlight_shadow_size),
            int(headlight_shadow_size), int(headlight_shadow_size)};
        SDL_SetGPUViewport(pass, &vp);
        SDL_SetGPUScissor(pass, &sc);

        const float er = dot3(lamp.eye, lamp.right);
        const float eu = dot3(lamp.eye, lamp.up);
        const float ef = dot3(lamp.eye, lamp.forward);
        const std::array<float, 16> world_to_clip{
            lamp.right[0] * fx,   lamp.right[1] * fx,   lamp.right[2] * fx,   -er * fx,
            lamp.up[0] * fy,      lamp.up[1] * fy,      lamp.up[2] * fy,      -eu * fy,
            lamp.forward[0] * a,  lamp.forward[1] * a,  lamp.forward[2] * a,  -ef * a + b,
            lamp.forward[0],      lamp.forward[1],      lamp.forward[2],      -ef};
        const auto eye_to_clip = mul4x4(world_to_clip, eye_to_world_col);

        if (course_shadow_cache.valid && course_renderer_entered)
        {
            const auto lamp_overlaps = [&](const CourseShadowChunk& ch) -> bool
            {
                const std::array<float, 3> c{
                    0.5f * (ch.wmin[0] + ch.wmax[0]) - lamp.eye[0],
                    0.5f * (ch.wmin[1] + ch.wmax[1]) - lamp.eye[1],
                    0.5f * (ch.wmin[2] + ch.wmax[2]) - lamp.eye[2]};
                const float ex = 0.5f * (ch.wmax[0] - ch.wmin[0]);
                const float ey = 0.5f * (ch.wmax[1] - ch.wmin[1]);
                const float ez = 0.5f * (ch.wmax[2] - ch.wmin[2]);
                const float lz = dot3(c, lamp.forward);
                const float rz = ex * std::abs(lamp.forward[0]) + ey * std::abs(lamp.forward[1]) + ez * std::abs(lamp.forward[2]);
                if (lz + rz < z_near || lz - rz > z_far) return false;
                const float max_z = (std::max)(lz + rz, z_near) + 0.5f;
                const float lx = dot3(c, lamp.right);
                const float rx = ex * std::abs(lamp.right[0]) + ey * std::abs(lamp.right[1]) + ez * std::abs(lamp.right[2]);
                if ((lx + rx) * fx < -max_z || (lx - rx) * fx > max_z) return false;
                const float ly = dot3(c, lamp.up);
                const float ry = ex * std::abs(lamp.up[0]) + ey * std::abs(lamp.up[1]) + ez * std::abs(lamp.up[2]);
                if ((ly + ry) * fy < -max_z || (ly - ry) * fy > max_z) return false;
                return true;
            };
            if (course_shadow_cache.opaque_vb && course_shadow_cache.opaque_ib && !course_shadow_cache.opaque_chunks.empty())
            {
                auto* pipe = shadow_depth_pipeline(12u, 0u, false, false);
                if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                const SDL_GPUBufferBinding vb{course_shadow_cache.opaque_vb, 0};
                const SDL_GPUBufferBinding ib{course_shadow_cache.opaque_ib, 0};
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                SDL_PushGPUVertexUniformData(cmd, 0, world_to_clip.data(), sizeof(world_to_clip));
                uint32_t run_first = 0, run_count = 0;
                for (const auto& ch : course_shadow_cache.opaque_chunks)
                {
                    if (!lamp_overlaps(ch)) continue;
                    if (run_count && ch.first_index == run_first + run_count)
                    {
                        run_count += ch.index_count;
                    }
                    else
                    {
                        if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                        run_first = ch.first_index;
                        run_count = ch.index_count;
                    }
                }
                if (run_count) SDL_DrawGPUIndexedPrimitives(pass, run_count, 1, run_first, 0, 0);
                bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
            }
            if (course_shadow_cache.alpha_vb && course_shadow_cache.alpha_ib && !course_shadow_cache.alpha_chunks.empty())
            {
                auto* pipe = shadow_depth_pipeline(20u, 12u, false, true);
                if (pipe != bound_pipe) { SDL_BindGPUGraphicsPipeline(pass, pipe); bound_pipe = pipe; }
                const SDL_GPUBufferBinding vb{course_shadow_cache.alpha_vb, 0};
                const SDL_GPUBufferBinding ib{course_shadow_cache.alpha_ib, 0};
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                SDL_PushGPUVertexUniformData(cmd, 0, world_to_clip.data(), sizeof(world_to_clip));
                const std::array<float, 4> alpha_params{0.35f, float(SDL_GPU_COMPAREOP_GREATER_OR_EQUAL), 0.f, 0.f};
                SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
                SDL_GPUTexture* bound_tex = nullptr;
                SDL_GPUSampler* bound_smp = nullptr;
                for (const auto& ch : course_shadow_cache.alpha_chunks)
                {
                    if (!ch.alpha_texture || !ch.alpha_sampler || !lamp_overlaps(ch)) continue;
                    if (ch.alpha_texture != bound_tex || ch.alpha_sampler != bound_smp)
                    {
                        const SDL_GPUTextureSamplerBinding smp{ch.alpha_texture, ch.alpha_sampler};
                        SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
                        bound_tex = ch.alpha_texture;
                        bound_smp = ch.alpha_sampler;
                    }
                    SDL_DrawGPUIndexedPrimitives(pass, ch.index_count, 1, ch.first_index, 0, 0);
                }
                bound_vb = nullptr; bound_vb_off = UINT32_MAX; bound_ib = nullptr;
            }
        }

        for (size_t i = 0; i < shadow_casters.size(); ++i)
        {
            const auto& box = boxes[i];
            if (!box.valid) continue;
            const auto& d = shadow_casters[i];
            // Never let a car cast headlight shadows onto the road from its own body or wheels.
            if (d.is_car && d.car_owner == lamp.car_slot) continue;

            if (box.bounded)
            {
                float max_z = -FLT_MAX, min_z = FLT_MAX;
                bool all_left = true, all_right = true, all_bottom = true, all_top = true;
                for (unsigned c = 0; c < 8u; ++c)
                {
                    const auto& p = box.corners[c];
                    const std::array<float, 3> rel{p[0] - lamp.eye[0], p[1] - lamp.eye[1], p[2] - lamp.eye[2]};
                    const float lx = dot3(rel, lamp.right);
                    const float ly = dot3(rel, lamp.up);
                    const float lz = dot3(rel, lamp.forward);
                    if (lz > max_z) max_z = lz;
                    if (lz < min_z) min_z = lz;
                    const float bound_z = (std::max)(lz, z_near) + 0.5f;
                    if (lx * fx >= -bound_z) all_left = false;
                    if (lx * fx <=  bound_z) all_right = false;
                    if (ly * fy >= -bound_z) all_bottom = false;
                    if (ly * fy <=  bound_z) all_top = false;
                }
                if (max_z < z_near || min_z > z_far) continue;
                if (min_z > 0.0f && (all_left || all_right || all_bottom || all_top)) continue;
            }

            const bool use_alpha = d.alpha_tested && d.alpha_texture && d.alpha_sampler;
            auto* pipe = shadow_depth_pipeline(d.vb_stride, d.uv_offset, d.strip, use_alpha);
            if (pipe != bound_pipe)
            {
                SDL_BindGPUGraphicsPipeline(pass, pipe);
                bound_pipe = pipe;
            }
            if (d.vb != bound_vb || d.vb_offset != bound_vb_off)
            {
                const SDL_GPUBufferBinding vb{d.vb, d.vb_offset};
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                bound_vb = d.vb;
                bound_vb_off = d.vb_offset;
            }
            if (d.indexed && d.ib != bound_ib)
            {
                const SDL_GPUBufferBinding ib{d.ib, 0};
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_16BIT);
                bound_ib = d.ib;
            }
            const auto mvp = mul4x4(eye_to_clip, d.model_view);
            SDL_PushGPUVertexUniformData(cmd, 0, mvp.data(), sizeof(mvp));
            if (use_alpha)
            {
                const SDL_GPUTextureSamplerBinding smp{d.alpha_texture, d.alpha_sampler};
                SDL_BindGPUFragmentSamplers(pass, 0, &smp, 1);
                const std::array<float, 4> alpha_params{d.alpha_ref, float(d.alpha_compare), 0.f, 0.f};
                SDL_PushGPUFragmentUniformData(cmd, 0, alpha_params.data(), sizeof(alpha_params));
            }
            if (d.indexed) SDL_DrawGPUIndexedPrimitives(pass, d.count, 1, d.first_index, d.first_vertex, 0);
            else SDL_DrawGPUPrimitives(pass, d.count, 1, uint32_t(d.first_vertex), 0);
        }
    }

    SDL_EndGPURenderPass(pass);
    frame_headlights.has_shadows = true;
}

SDL_GPUTexture* XboxGraphics::apply_fidelityfx_ssr(SDL_GPUTexture* input, SDL_GPUTexture* /*source*/,
                                                   SDL_GPUTexture* depth, const std::array<float, 4>& depth_proj,
                                                   unsigned ssr_w, unsigned ssr_h,
                                                   unsigned out_w, unsigned out_h,
                                                   SDL_GPUTexture* out_target,
                                                   bool parked,
                                                   bool ssr_pbr_ready, bool resolve_baseline,
                                                   bool has_scene_velocity, const std::array<float, 4>& mirror_rect,
                                                   std::ostream& log,
                                                   const sgt::host::ScreenSpaceReflections::PassCheckpoint& checkpoint)
{
    if (!xbox_ssr || xbox_ssr_width != ssr_w || xbox_ssr_height != ssr_h)
    {
        submit_draws();
        xbox_ssr.reset();
        for (auto** tex : {&ssr_prep_depth, &ssr_prep_normals[0], &ssr_prep_normals[1], &ssr_prep_material[0], &ssr_prep_material[1], &ssr_prep_baseline, &ssr_zero_velocity})
        {
            if (*tex) SDL_ReleaseGPUTexture(device, *tex);
            *tex = nullptr;
        }
        auto make_storage = [&](SDL_GPUTextureFormat fmt, unsigned tw, unsigned th)
        {
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = fmt;
            desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                         SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            desc.width = tw;
            desc.height = th;
            desc.layer_count_or_depth = desc.num_levels = 1;
            auto* t = SDL_CreateGPUTexture(device, &desc);
            if (!t) throw std::runtime_error(SDL_GetError());
            return t;
        };
        ssr_prep_depth = make_storage(SDL_GPU_TEXTUREFORMAT_R32_FLOAT, ssr_w, ssr_h);
        for (unsigned i = 0; i < 2; ++i)
        {
            ssr_prep_normals[i] = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, ssr_w, ssr_h);
            ssr_prep_material[i] = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, ssr_w, ssr_h);
        }
        ssr_prep_index = 0;
        ssr_prep_baseline = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, ssr_w, ssr_h);
        ssr_zero_velocity = make_storage(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1);
        auto* clear_cmd = SDL_AcquireGPUCommandBuffer(device);
        if (!clear_cmd) throw std::runtime_error(SDL_GetError());
        SDL_GPUColorTargetInfo clear_vel{};
        clear_vel.texture = ssr_zero_velocity;
        clear_vel.load_op = SDL_GPU_LOADOP_CLEAR;
        clear_vel.store_op = SDL_GPU_STOREOP_STORE;
        auto* clear_pass = SDL_BeginGPURenderPass(clear_cmd, &clear_vel, 1, nullptr);
        if (!clear_pass) throw std::runtime_error(SDL_GetError());
        SDL_EndGPURenderPass(clear_pass);
        if (!SDL_SubmitGPUCommandBuffer(clear_cmd)) throw std::runtime_error(SDL_GetError());
        xbox_ssr = std::make_unique<sgt::host::ScreenSpaceReflections>(device, ssr_w, ssr_h, false, rgba_target_format);
        xbox_ssr_width = ssr_w;
        xbox_ssr_height = ssr_h;
        ssr_history_frame = 0;
    }
    if (!ssr_prepare_pipeline)
    {
        ssr_prepare_pipeline = take_prewarmed_compute("xbox_ssr_prepare");
        if (!ssr_prepare_pipeline)
        {
            SDL_GPUComputePipelineCreateInfo info{};
            info.num_samplers = 6;
            info.num_readwrite_storage_textures = 4;
            info.num_uniform_buffers = 1;
            info.threadcount_x = info.threadcount_y = 8;
            info.threadcount_z = 1;
            ssr_prepare_pipeline = load_compute(device, "xbox_ssr_prepare", info);
        }
    }
    if (!camera_continuous || ssr_history_frame + 1 != guest_frame)
        xbox_ssr->reset();

    const bool verify_change = check_geometry && !parked && !ssr_apply.verified;
    std::vector<uint32_t> before_pixels;
    if (verify_change)
        before_pixels = read_target(input, out_w, out_h, true);

    const auto& m = current_camera.projection;
    const float sx = std::copysign(1.f, m[0]);
    const float sy = std::copysign(1.f, m[5]);
    const float sz = std::copysign(1.f, m[11]);
    const bool ssr_jittered = jitter_frame == guest_frame && temporal && temporal->active();
    const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
        ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
    const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
        ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
    const std::array<float, 4> focal{
        std::abs(m[0] / m[11]), std::abs(m[5] / m[11]),
        m[8] / m[11] + (ssr_jittered ? current_jitter_ndc[0] : 0.f) + vp_ndc_x,
        m[9] / m[11] + (ssr_jittered ? current_jitter_ndc[1] : 0.f) + vp_ndc_y};
    const unsigned flags = (ssr_pbr_ready ? 1u : 0u) | (resolve_baseline ? 2u : 0u) |
                           (extended_scene_active() ? 4u : 0u) | (parked ? 8u : 0u);
    constexpr float kNearZ = 0.1f;
    const std::array<float, 4> prep_constants[]{
        depth_proj,
        focal,
        {sx, sy, sz, float(flags)},
        {float(ssr_w), float(ssr_h), 1.f / float(ssr_w), 1.f / float(ssr_h)},
        mirror_rect,
        {kNearZ, 0.f, 0.f, 0.f}};

    const unsigned cur_prep = ssr_prep_index ^ 1u;
    const unsigned prev_prep = ssr_prep_index;
    auto* cmd = draw_commands();
    const SDL_GPUStorageTextureReadWriteBinding prep_outputs[]{
        {ssr_prep_depth, 0, 0, false},
        {ssr_prep_normals[cur_prep], 0, 0, false},
        {ssr_prep_material[cur_prep], 0, 0, false},
        {ssr_prep_baseline, 0, 0, false}};
    auto* prep_pass = SDL_BeginGPUComputePass(cmd, prep_outputs, 4, nullptr, 0);
    if (!prep_pass) throw std::runtime_error(SDL_GetError());
    SDL_BindGPUComputePipeline(prep_pass, ssr_prepare_pipeline);
    const SDL_GPUTextureSamplerBinding prep_inputs[]{
        {depth, point_sampler()},
        {ssr_pbr_ready ? pbr_spec_target : input, point_sampler()},
        {ssr_pbr_ready ? ssr_surface_target : input, point_sampler()},
        {resolve_baseline && race_baseline ? race_baseline : input, point_sampler()},
        {ao_geometry.output ? ao_geometry.output : input, point_sampler()},
        {input, point_sampler()}};
    SDL_BindGPUComputeSamplers(prep_pass, 0, prep_inputs, 6);
    SDL_PushGPUComputeUniformData(cmd, 0, prep_constants, sizeof(prep_constants));
    SDL_DispatchGPUCompute(prep_pass, (ssr_w + 7) / 8, (ssr_h + 7) / 8, 1);
    SDL_EndGPUComputePass(prep_pass);
    if (checkpoint)
        cmd = checkpoint("ssr.prepare");

    const auto axis = [](const RaceCamera& cam, unsigned col) -> std::array<float, 4>
    {
        const float diag = cam.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
        const float sign = std::copysign(1.f, diag);
        return {cam.view[col] * sign, cam.view[col + 4] * sign, cam.view[col + 8] * sign, 0.f};
    };
    sgt::host::ReflectionCamera ssr_cam{};
    const bool night_course_ssr = stage_lighting.valid && stage_lighting.from_course_table && stage_lighting.is_night;
    // Mode 2 = extended sRGB HDR (or night SDR without highlight boost); Mode 3 = extended sRGB SDR (matches expandSdrEnv highlight energy).
    ssr_cam.projection = {focal[0], focal[1], kNearZ, (hdr_output || night_course_ssr) ? 2.f : 3.f};
    ssr_cam.eye = {current_inv_view[12], current_inv_view[13], current_inv_view[14], 1.f};
    ssr_cam.right = axis(current_camera, 0);
    ssr_cam.up = axis(current_camera, 1);
    ssr_cam.forward = axis(current_camera, 2);
    const float proj_off_x = (m[8] / m[11]) * 0.5f;
    const float proj_off_y = -(m[9] / m[11]) * 0.5f;
    const float jit_x = (jitter_frame == guest_frame && temporal && temporal->active())
        ? (current_jitter[0] / float(temporal->render_width())) : 0.f;
    const float jit_y = (jitter_frame == guest_frame && temporal && temporal->active())
        ? (current_jitter[1] / float(temporal->render_height())) : 0.f;
    ssr_cam.jitter_uv = {jit_x + proj_off_x, jit_y + proj_off_y};
    const float prev_m11 = (previous_camera.valid && previous_camera.projection[11])
        ? std::abs(previous_camera.projection[11]) : std::abs(current_camera.projection[11]);
    ssr_cam.motion_z_scale = has_scene_velocity ? 1.f : (1.f / std::max(prev_m11, 1e-6f));
    ssr_cam.camera_static = camera_continuous && !camera_moved;

    auto* vel_tex = has_scene_velocity ? scene_velocity : ssr_zero_velocity;
    auto* result = xbox_ssr->render(cmd, input, ssr_prep_depth, ssr_prep_normals[cur_prep], vel_tex,
                                    ssr_prep_material[cur_prep], ssr_prep_baseline, ssr_cam, checkpoint,
                                    out_w, out_h, out_target, rgba_target_format,
                                    ssr_prep_normals[prev_prep], ssr_prep_material[prev_prep]);
    ssr_prep_index = cur_prep;
    ssr_history_frame = guest_frame;

    if (verify_change)
    {
        const auto after_pixels = read_target(result, out_w, out_h, true);
        size_t changed = 0;
        for (size_t i = 0; i < before_pixels.size(); ++i)
        {
            for (unsigned shift : {0, 8, 16})
            {
                if (std::abs(int((before_pixels[i] >> shift) & 255) - int((after_pixels[i] >> shift) & 255)) <= 2) continue;
                ++changed;
                break;
            }
        }
        if (changed >= 16)
        {
            log << "Race screen-space reflections changed " << changed << " RGB pixels before HUD composition.\n" << std::flush;
            ssr_apply.verified = true;
        }
    }
    return result;
}

SDL_GPUTexture* XboxGraphics::filter_scene(SDL_GPUTexture* source, unsigned width, unsigned height, std::ostream& log)
{
    if (!interp.replaying && scene_images.find(source) == scene_images.end()) return source;
    const uint64_t source_rev = texture_revisions[source];
    if (interp_recording_active())
    {
        if (interp.current->recorded_filter_source == source &&
            interp.current->recorded_filter_rev == source_rev)
        {
            if (pending_dof.active && !interp.current->filters.empty() &&
                interp.current->filters.back().source == source)
            {
                auto& prev = interp.current->filters.back();
                prev.dof_active = true;
                prev.dof_near_focus = pending_dof.near_focus;
                prev.dof_far_focus = pending_dof.far_focus;
                prev.dof_near_scale = pending_dof.near_scale;
                prev.dof_radius_scale = pending_dof.radius_scale;
            }
            return source;
        }
        XboxInterpFilterOp fop{};
        fop.source = source;
        fop.width = width;
        fop.height = height;
        const auto depth_it = scene_depths.find(source);
        if (depth_it != scene_depths.end())
        {
            fop.has_depth = true;
            fop.depth_texture = depth_it->second.texture;
            fop.depth_projection = depth_it->second.projection;
            fop.parked = depth_it->second.parked;
            fop.sun_radiance = depth_it->second.sun_radiance;
            fop.key_light = depth_it->second.key_light;
        }
        fop.frame_mirror_view = frame_mirror_view;
        fop.exposure_cut = exposure_cut_pending;
        exposure_cut_pending = false;
        fop.dof_active = pending_dof.active;
        fop.dof_near_focus = pending_dof.near_focus;
        fop.dof_far_focus = pending_dof.far_focus;
        fop.dof_near_scale = pending_dof.near_scale;
        fop.dof_radius_scale = pending_dof.radius_scale;
        fop.dof_car_z = (player_car_dof_target == source) ? player_car_dof_z : 0.f;
        fop.shadow_caster_count = uint32_t(interp.current->shadow_casters.size());
        fop.shadow_casters_target = shadow_casters_target;
        record_interp_filter(fop);
        return source;
    }
    const auto depth_image_probe = scene_depths.find(source);
    const bool photo_dof_enabled = interp.photo_active && photo_mode &&
        photo_mode->render_state().dof_mode != sgt::host::PhotoDofMode::off;
    const DofState active_dof = ((use_dof || photo_dof_enabled) && depth_image_probe != scene_depths.end() && depth_image_probe->second.texture)
        ? resolve_scene_dof(source, depth_image_probe->second.parked) : DofState{};
    const bool do_dof = active_dof.active;
    const bool same_dof = filtered_scene_dof == do_dof &&
        (!do_dof || (filtered_scene_dof_near == active_dof.near_focus &&
                     filtered_scene_dof_far == active_dof.far_focus &&
                     filtered_scene_dof_near_scale == active_dof.near_scale &&
                     filtered_scene_dof_radius_scale == active_dof.radius_scale));
    if (!interp.photo_active && filtered_scene_output && filtered_scene_source == source &&
        filtered_scene_revision == source_rev && filtered_scene_frame == guest_frame &&
        filtered_scene_width == width && filtered_scene_height == height &&
        same_dof)
    {
        modern_dof_applied = filtered_scene_dof;
        return filtered_scene_output;
    }
    modern_dof_applied = false;
    const unsigned orig_w = width, orig_h = height;
    const int selection = int(use_fxaa) | (int(use_cas) << 1) | (int(use_tonemap) << 2) | (int(use_bloom) << 3) | (int(use_exposure) << 4);
    if (selection != last_verified_filters && check_geometry)
    {
        log << "Xbox scene filter selection " << selection << ".\n" << std::flush;
        last_verified_filters = selection;
    }
    if (!use_exposure) exposure_update = 0;
    const auto depth_image = scene_depths.find(source);
    const bool parked = depth_image != scene_depths.end() && depth_image->second.parked;
    const bool race_depth = depth_image != scene_depths.end() && !parked;
    const unsigned full_w = width * target_scale(source), full_h = height * target_scale(source);
    const unsigned src_w = (source == active_dlss_scene_color && active_dlss_scene_w) ? active_dlss_scene_w : full_w;
    const unsigned src_h = (source == active_dlss_scene_color && active_dlss_scene_h) ? active_dlss_scene_h : full_h;
    const bool raw_indirect = (use_ssgi || use_rtgi) && depth_image != scene_depths.end() && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    if (raw_indirect && use_rtgi && !rtgi)
    {
        rtgi = std::make_unique<sgt::host::RtgiSystem>(device);
        if (!rtgi_logged_status)
        {
            log << rtgi->status_message() << "\n" << std::flush;
            rtgi_logged_status = true;
        }
    }
    const bool rtgi_active = raw_indirect && use_rtgi && rtgi && rtgi->supported();
    const bool indirect = rtgi_active || (use_ssgi && raw_indirect);

    const bool pbr_refl_targets_ready = use_pbr && depth_image != scene_depths.end() &&
        pbr_spec_target && pbr_spec_source == source && pbr_spec_depth == depth_image->second.texture &&
        pbr_spec_width == src_w && pbr_spec_height == src_h &&
        ssr_surface_target && ssr_surface_source == source && ssr_surface_depth == depth_image->second.texture &&
        ssr_surface_width == src_w && ssr_surface_height == src_h &&
        current_camera.valid && current_camera.projection[0] && current_camera.projection[5] &&
        current_camera.projection[11];
    // Path-Traced GI and SSR are mutually exclusive: RTGI disables SSR and uses DXR 1.1 RT reflections instead.
    const bool resolve_baseline = use_ssr && !rtgi_active && depth_image != scene_depths.end() && source == baseline_source &&
        depth_image->second.texture == baseline_depth && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    const bool ssr_pbr_ready = use_ssr && !rtgi_active && pbr_refl_targets_ready;
    const bool rt_refl_pbr_ready = rtgi_active && pbr_refl_targets_ready;
    const bool refl_pbr_ready = ssr_pbr_ready || rt_refl_pbr_ready;
    const bool resolve_ssr = ssr_pbr_ready || resolve_baseline || rt_refl_pbr_ready;
    if (resolve_ssr) ssr_frame = guest_frame;
    if ((!use_ssr || rtgi_active) && race_depth && check_geometry && ssr_apply.verified)
    {
        ssr_apply.verified = false;
        log << "Race bypassed screen-space reflections.\n" << std::flush;
    }
    const bool check_parked = parked && (showroom_ao_probe || (garage_capture && !awaiting_garage_probe));
    const bool check_velocity = check_geometry && !camera_velocity.verified && camera_moved && race_depth;
    const bool check_depth = check_geometry && race_depth && (!scene_depth.verified || check_velocity);
    const bool has_scene_velocity = depth_image != scene_depths.end() && scene_velocity &&
        velocity_source == source && velocity_depth == depth_image->second.texture &&
        velocity_width == src_w && velocity_height == src_h;
    const bool blur = !interp.photo_active && use_motion_blur && race_depth && (has_scene_velocity ? camera_continuous : camera_moved);
    if (check_geometry && !use_motion_blur && camera_moved && race_depth && !camera_blur.verified)
    {
        camera_blur.verified = true;
        log << "Moving race camera bypassed motion blur.\n" << std::flush;
    }
    const bool ao = use_gtao && ao_intensity > 0 && depth_image != scene_depths.end() && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5];
    if (!use_ssgi && !use_rtgi && race_depth && check_geometry && ssgi_apply.verified)
    {
        ssgi_apply.verified = false;
        log << "Race bypassed indirect lighting.\n" << std::flush;
    }
    if (check_parked && !use_gtao && !verified_parked_bypass && ao_apply.pipeline)
    {
        log << "Parked car depth bypassed ambient occlusion.\n" << std::flush;
        verified_parked_bypass = true;
    }
    if (check_geometry && !use_gtao && ao_apply.pipeline && race_depth && !verified_ao_bypass)
    {
        log << "Race depth bypassed ambient occlusion.\n" << std::flush;
        verified_ao_bypass = true;
    }
    const bool reconstruct = !interp.snapshot_replaying && !interp.photo_active && use_mirror && temporal_provider != "off" && depth_image != scene_depths.end() && current_camera.valid;
    if (reconstruct) ensure_temporal(full_w, full_h, log);
    const bool pre_dlss_scaled = reconstruct && temporal && temporal->active() && !check_geometry &&
        (unsigned(temporal->render_width()) < full_w || unsigned(temporal->render_height()) < full_h);
    const unsigned pre_w = pre_dlss_scaled ? unsigned(temporal->render_width()) : full_w;
    const unsigned pre_h = pre_dlss_scaled ? unsigned(temporal->render_height()) : full_h;
    const unsigned ao_w = (std::min)(pre_w, width * 2u), ao_h = (std::min)(pre_h, height * 2u);
    if ((ao || indirect) && (geom_frame != guest_frame || ao_geometry.width != ao_w || ao_geometry.height != ao_h))
    {
        const bool geom_cont = geom_frame && geom_frame + 1 == guest_frame && camera_continuous &&
            ao_geometry.width == ao_w && ao_geometry.height == ao_h;
        std::swap(ao_geometry, old_ao_geometry);
        geom_frame = guest_frame;
        if (ao)
        {
            ao_history_valid = geom_cont && ao_frame && ao_frame + 1 == guest_frame &&
                previous_ao_radius == ao_radius &&
                cortao && cortao->width() == ao_w && cortao->height() == ao_h;
            previous_ao_radius = ao_radius;
            ao_frame = guest_frame;
        }
        else ao_history_valid = false;
        if (indirect)
        {
            if (rtgi_active)
            {
                rtgi_history_valid = geom_cont && rtgi_frame && rtgi_frame + 1 == guest_frame &&
                    rtgi->width() == ao_w && rtgi->height() == ao_h;
                rtgi_frame = guest_frame;
                ssgi_history_valid = false;
            }
            else
            {
                ssgi_history_valid = geom_cont && ssgi_frame && ssgi_frame + 1 == guest_frame &&
                    ssgi_temporal.width == ao_w && ssgi_temporal.height == ao_h;
                std::swap(ssgi_temporal, old_ssgi_temporal);
                ssgi_frame = guest_frame;
                rtgi_history_valid = false;
            }
        }
        else
        {
            ssgi_history_valid = false;
            rtgi_history_valid = false;
        }
    }
    const bool shadows_ready = use_shadows && depth_image != scene_depths.end() &&
        (depth_image->second.key_light[3] > 0 || (stage_lighting.valid && stage_lighting.local_light_count > 0)) &&
        current_camera.valid && current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    const bool headlights_ready = use_modern_headlights() && race_depth && sampled_headlights.active &&
        sampled_headlights.count > 0u && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    const bool sss_active = !parked && shadows_ready && depth_image->second.key_light[3] > 0 && shadow_settings.screen_space_shadows_intensity > 0;
    if (!use_shadows && contact_apply.verified && ((check_geometry && race_depth) || check_parked) && !verified_contact_bypass)
    {
        verified_contact_bypass = true;
        contact_apply.verified = false;
        log << "Scene bypassed directional contact shadows.\n" << std::flush;
    }
    const bool shafts = use_shafts && race_depth && current_camera.valid && depth_image->second.key_light[3] > 0 &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    if (!use_shafts && race_depth && check_geometry && shafts_apply.verified)
    {
        shafts_apply.verified = false;
        log << "Race bypassed volumetric sun shafts.\n" << std::flush;
    }
    static const bool profile_gpu_passes = SDL_getenv("SGT_GPU_PASS_PROFILE") != nullptr;
    static const bool sync_gpu_passes = SDL_getenv("SGT_D3D12_SYNC_PASSES") != nullptr;
    static uint64_t gpu_prof_frames = 0;
    static std::map<std::string, uint64_t> gpu_prof_ns;
    static uint64_t gpu_prof_last_ns = 0;
    const SDL_PropertiesID gpu_props = profile_gpu_passes ? SDL_GetGPUDeviceProperties(device) : 0;
    const bool do_gpu_prof = profile_gpu_passes && race_depth;
    const bool do_pass_sync = do_gpu_prof || sync_gpu_passes;
    auto mark_pass = [&](const char* label)
    {
        last_gpu_pass = label;
        if (!do_pass_sync) return;
        submit_draws();
        if (!SDL_WaitForGPUIdle(device))
            throw std::runtime_error(std::string(SDL_GetError()) + " [after_gpu_pass=" + label + "]");
        if (do_gpu_prof)
        {
            const uint64_t now_gpu = uint64_t(SDL_GetNumberProperty(gpu_props, "sgt.gpu.elapsed_ns", 0));
            if (gpu_prof_frames >= 10 && gpu_prof_frames < 40 && now_gpu >= gpu_prof_last_ns)
                gpu_prof_ns[label] += (now_gpu - gpu_prof_last_ns);
            gpu_prof_last_ns = now_gpu;
        }
    };
    auto prof_mark = [&](const char* label) -> SDL_GPUCommandBuffer*
    {
        mark_pass(label);
        return draw_commands();
    };
    if (do_gpu_prof && gpu_prof_frames == 0)
    {
        submit_draws();
        SDL_WaitForGPUIdle(device);
        gpu_prof_last_ns = uint64_t(SDL_GetNumberProperty(gpu_props, "sgt.gpu.elapsed_ns", 0));
    }
    mark_pass("00_3d_scene_and_prior");
    if ((use_pbr || ao || indirect || shafts || headlights_ready) && depth_image != scene_depths.end() && current_camera.valid && current_camera.projection[11])
    {
        update_stage_sky_ibl(source, depth_image->second.texture, race_depth, depth_image->second.projection, width, height);
        mark_pass("01_sky_ibl");
    }
    bool has_split_shadows = false;
    if (use_shadows && !shadows_ready)
    {
        for (const auto& vp : split_shadow_viewports)
        {
            if (vp.color_target == source && vp.depth_target && vp.camera.valid &&
                vp.camera.projection[0] && vp.camera.projection[5] && vp.camera.projection[11] &&
                (vp.key_light[3] > 0.f || (stage_lighting.valid && stage_lighting.local_light_count > 0)))
            {
                has_split_shadows = true;
                break;
            }
        }
    }
    const bool do_fg = sgt::host::frame_generation::active() && orig_w >= 640 && orig_h >= 480 && !fg_prepared_frame &&
        depth_image != scene_depths.end() && current_camera.valid &&
        current_camera.projection[0] && current_camera.projection[5] && current_camera.projection[11];
    if (!reconstruct && !do_fg && !selection && !shafts && !check_depth && !blur && !do_dof && !ao && !shadows_ready && !has_split_shadows && !headlights_ready && !indirect && !resolve_ssr) return source;
    const bool render_csm_for_shafts = !shadows_ready && shafts && depth_image != scene_depths.end();
    frame_shadows = {};
    if (shadows_ready || render_csm_for_shafts)
    {
        render_shadow_maps(source, depth_image->second, parked, render_csm_for_shafts);
        mark_pass("02_shadow_maps");
    }
    frame_headlights = {};
    if (headlights_ready)
    {
        render_headlight_shadow_maps(source);
        mark_pass("03_headlight_shadows");
    }
    const bool contact = shadows_ready && (frame_shadows.has_csm || frame_shadows.has_player || frame_shadows.has_point || sss_active);
    const unsigned motion_w = width, motion_h = height;
    width *= target_scale(source);
    height *= target_scale(source);
    const unsigned blur_vel_w = has_scene_velocity ? src_w : ao_w;
    const unsigned blur_vel_h = has_scene_velocity ? src_h : ao_h;
    const unsigned tiles_w = (blur_vel_w + 15) / 16, tiles_h = (blur_vel_h + 15) / 16;
    auto* input = source;
    if (!screen_pipeline) create_screen_pipeline();
    auto* pre_ao_scene = source;
    const auto now = SDL_GetTicksNS();
    const float dt = exposure_update ? float(double(now - exposure_update) / 1e9) : 0;
    const bool camera_cut = exposure_cut_pending && race_depth;
    const bool history = !camera_cut && exposure_update && dt < 0.5f && exposure_output.width == width && exposure_output.height == height;
    if (camera_cut) exposure_cut_pending = false;
    if (use_exposure)
    {
        // Swap the one-pixel targets so adaptation can sample the preceding exposure.
        std::swap(previous_exposure, adapt.output);
        exposure_update = now;
    }
    const bool extended_pre_tonemap = hdr_output || use_tonemap;
    std::array<float, 4> frame_mirror_rect{0, 0, 0, 0};
    if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0 && motion_w > 0 && motion_h > 0)
    {
        frame_mirror_rect = {float(frame_mirror_view.x) / float(motion_w), float(frame_mirror_view.y) / float(motion_h),
                             float(frame_mirror_view.x + frame_mirror_view.w) / float(motion_w), float(frame_mirror_view.y + frame_mirror_view.h) / float(motion_h)};
    }
    const unsigned ssr_w = (std::min)(pre_w, ao_w);
    const unsigned ssr_h = (std::min)(pre_h, ao_h);
    if (sss_active)
    {
        if (!contact_pipeline)
        {
            contact_pipeline = take_prewarmed_compute("screen_space_shadows");
            if (!contact_pipeline)
            {
                SDL_GPUComputePipelineCreateInfo info{};
                info.num_samplers = info.num_readwrite_storage_textures = info.num_uniform_buffers = 1;
                info.threadcount_x = 64;
                info.threadcount_y = info.threadcount_z = 1;
                contact_pipeline = load_compute(device, "screen_space_shadows", info);
            }
        }
        const unsigned sss_w = ssr_w;
        const unsigned sss_h = ssr_h;
        if (!contact_mask || contact_width != sss_w || contact_height != sss_h)
        {
            if (contact_mask) SDL_ReleaseGPUTexture(device, contact_mask);
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            desc.width = sss_w;
            desc.height = sss_h;
            desc.layer_count_or_depth = desc.num_levels = 1;
            contact_mask = SDL_CreateGPUTexture(device, &desc);
            if (!contact_mask) throw std::runtime_error(SDL_GetError());
            contact_width = sss_w;
            contact_height = sss_h;
        }
        const auto& m = current_camera.projection;
        const auto& l = depth_image->second.key_light;
        float clip[4]{};
        for (unsigned col = 0; col < 4; ++col)
            clip[col] = l[0] * m[col] + l[1] * m[4 + col] + l[2] * m[8 + col];
        if (display_reversed_depth())
        {
            clip[2] = clip[3] - clip[2];
        }
        if (jitter_frame == guest_frame && temporal && temporal->active())
        {
            clip[0] += current_jitter_ndc[0] * clip[3];
            clip[1] += current_jitter_ndc[1] * clip[3];
        }
        sgt::host::render_contact_shadows(draw_commands(), contact_pipeline, depth_image->second.texture,
            point_sampler(), contact_mask, clip, sss_w, sss_h, shadow_settings, display_reversed_depth());
        mark_pass("04_bend_sss");
    }
    const auto pick_color_pool = [&](unsigned pw, unsigned ph, SDL_GPUTexture* a0,
                                     SDL_GPUTexture* a1, SDL_GPUTexture* a2,
                                     SDL_GPUTexture* a3) -> SDL_GPUTexture*
    {
        const bool full_pool = (pw == width && ph == height);
        auto& pool = full_pool ? filter_color_pool : pre_dlss_color_pool;
        auto& pool_w = full_pool ? filter_color_pool_w : pre_dlss_color_pool_w;
        auto& pool_h = full_pool ? filter_color_pool_h : pre_dlss_color_pool_h;
        if (pool_w != pw || pool_h != ph)
        {
            for (auto*& tex : pool)
            {
                if (tex) SDL_ReleaseGPUTexture(device, tex);
                tex = nullptr;
            }
            pool_w = pw;
            pool_h = ph;
        }
        for (auto*& tex : pool)
        {
            if (tex && tex != a0 && tex != a1 && tex != a2 && tex != a3)
                return tex;
        }
        for (auto*& tex : pool)
        {
            if (!tex)
            {
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = rgba_target_format;
                desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                             (rgba_target_format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT ? SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE : 0u);
                desc.width = pw;
                desc.height = ph;
                desc.layer_count_or_depth = desc.num_levels = 1;
                tex = SDL_CreateGPUTexture(device, &desc);
                if (!tex) throw std::runtime_error(SDL_GetError());
                return tex;
            }
        }
        return pool[0];
    };
    if (has_split_shadows)
    {
        auto ensure_split_filter_pipeline = [&](SceneFilter& filter, const char* name, SDL_GPUTextureFormat fmt, unsigned samplers, unsigned storage)
        {
            if (filter.pipeline) return;
            filter.pipeline = take_prewarmed_graphics(filter_pipeline_key(name, fmt, 1u));
            if (filter.pipeline) return;
            auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
            auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1, storage);
            SDL_GPUColorTargetDescription color_desc{};
            color_desc.format = fmt;
            SDL_GPUGraphicsPipelineCreateInfo pipeline{};
            pipeline.vertex_shader = vs.get();
            pipeline.fragment_shader = fs.get();
            pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            pipeline.target_info.color_target_descriptions = &color_desc;
            pipeline.target_info.num_color_targets = 1u;
            filter.pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
            if (!filter.pipeline) throw std::runtime_error(SDL_GetError());
        };
        ensure_split_filter_pipeline(ao_geometry, "xbox_ao_geometry", SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 2u, 0u);
        ensure_split_filter_pipeline(contact_apply, "xbox_contact_apply", rgba_target_format, 11u, 1u);
        if (!ao_geometry.output || ao_geometry.width != ao_w || ao_geometry.height != ao_h)
        {
            if (ao_geometry.output) SDL_ReleaseGPUTexture(device, ao_geometry.output);
            SDL_GPUTextureCreateInfo desc{};
            desc.type = SDL_GPU_TEXTURETYPE_2D;
            desc.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
            desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            desc.width = ao_geometry.width = ao_w;
            desc.height = ao_geometry.height = ao_h;
            desc.layer_count_or_depth = desc.num_levels = 1;
            ao_geometry.output = SDL_CreateGPUTexture(device, &desc);
            if (!ao_geometry.output) throw std::runtime_error(SDL_GetError());
        }
        auto* split_out = pick_color_pool(width, height, input, pre_ao_scene, source, nullptr);
        {
            auto* cmd = draw_commands();
            auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
            if (!copy_pass) throw std::runtime_error(SDL_GetError());
            SDL_GPUTextureLocation src_loc{};
            src_loc.texture = input;
            SDL_GPUTextureLocation dst_loc{};
            dst_loc.texture = split_out;
            SDL_CopyGPUTextureToTexture(copy_pass, &src_loc, &dst_loc, width, height, 1, false);
            SDL_EndGPUCopyPass(copy_pass);
        }
        const RaceCamera saved_camera = current_camera;
        const std::array<float, 16> saved_inv_view = current_inv_view;
        std::vector<ShadowCasterDraw> saved_casters = std::move(shadow_casters);
        SDL_GPUTexture* const saved_casters_target = shadow_casters_target;
        const auto saved_cascade_radius = stable_cascade_radius;
        const float saved_player_radius = stable_player_radius;
        const FrameShadows saved_frame_shadows = frame_shadows;
        bool any_split_applied = false;
        ensure_stage_ibl_resources();
        auto* const cmp_smp = ensure_shadow_compare_sampler();
        for (auto& vp : split_shadow_viewports)
        {
            if (vp.color_target != source || !vp.depth_target || !vp.camera.valid ||
                !vp.camera.projection[0] || !vp.camera.projection[5] || !vp.camera.projection[11])
                continue;
            if (vp.key_light[3] <= 0.f && !(stage_lighting.valid && stage_lighting.local_light_count > 0))
                continue;
            const unsigned slot_idx = (vp.slot >= 1u && vp.slot <= 6u) ? (vp.slot - 1u) : 0u;
            current_camera = vp.camera;
            current_inv_view = vp.inv_view;
            shadow_casters = std::move(vp.shadow_casters);
            shadow_casters_target = source;
            stable_cascade_radius = split_stable_cascade_radius[slot_idx];
            stable_player_radius = split_stable_player_radius[slot_idx];
            const SceneDepth vp_depth{vp.depth_target, vp.depth_projection, false, vp.sun_radiance, vp.key_light};
            render_shadow_maps(source, vp_depth, false, false);
            split_stable_cascade_radius[slot_idx] = stable_cascade_radius;
            split_stable_player_radius[slot_idx] = stable_player_radius;
            vp.shadow_casters = std::move(shadow_casters);
            if (!frame_shadows.has_csm && !frame_shadows.has_player && !frame_shadows.has_point)
                continue;
            const auto& m = vp.camera.projection;
            const auto& inv = vp.inv_view;
            const float vp_ndc_x = (vp.size_scale[0] > 0.f && std::abs(vp.viewport_offset[0]) < 4.f)
                ? (2.f * vp.viewport_offset[0] / vp.size_scale[0]) : 0.f;
            const float vp_ndc_y = (vp.size_scale[1] > 0.f && std::abs(vp.viewport_offset[1]) < 4.f)
                ? (-2.f * vp.viewport_offset[1] / vp.size_scale[1]) : 0.f;
            const float u0 = float(vp.clip.x) / float(orig_w);
            const float su = float(vp.clip.w) / float(orig_w);
            const float u1 = u0 + su;
            const float v0 = float(vp.clip.y) / float(orig_h);
            const float sv = float(vp.clip.h) / float(orig_h);
            const float v1 = v0 + sv;
            const std::array<float, 4> focal{
                su * std::abs(m[0] / m[11]),
                sv * std::abs(m[5] / m[11]),
                (u0 + u1 - 1.f) + su * (m[8] / m[11] + vp_ndc_x),
                (1.f - v0 - v1) + sv * (m[9] / m[11] + vp_ndc_y)};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const auto scale_scissor = [&](unsigned tw, unsigned th) -> SDL_Rect
            {
                const int x0 = std::clamp(int(std::floor(u0 * float(tw))), 0, int(tw));
                const int y0 = std::clamp(int(std::floor(v0 * float(th))), 0, int(th));
                const int x1 = std::clamp(int(std::ceil(u1 * float(tw))), x0, int(tw));
                const int y1 = std::clamp(int(std::ceil(v1 * float(th))), y0, int(th));
                return {x0, y0, (std::max)(1, x1 - x0), (std::max)(1, y1 - y0)};
            };
            // 1) Reconstruct view-space normals and linear depth for this split viewport.
            {
                auto* cmd = draw_commands();
                SDL_GPUColorTargetInfo target{};
                target.texture = ao_geometry.output;
                target.load_op = any_split_applied ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_DONT_CARE;
                target.store_op = SDL_GPU_STOREOP_STORE;
                auto* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
                if (!pass) throw std::runtime_error(SDL_GetError());
                const SDL_Rect sc = scale_scissor(ao_w, ao_h);
                SDL_SetGPUScissor(pass, &sc);
                SDL_BindGPUGraphicsPipeline(pass, ao_geometry.pipeline);
                const SDL_GPUTextureSamplerBinding geom_inputs[]{
                    {vp.depth_target, point_sampler()},
                    {vp.depth_target, point_sampler()}};
                SDL_BindGPUFragmentSamplers(pass, 0, geom_inputs, 2);
                const std::array<std::array<float, 4>, 4> geom_constants{
                    vp.depth_projection, focal, {1.f / float(ao_w), 1.f / float(ao_h), 0.f, 0.f}, {sx, sy, sz, 0.f}};
                SDL_PushGPUFragmentUniformData(cmd, 0, geom_constants.data(), sizeof(geom_constants));
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
                SDL_EndGPURenderPass(pass);
            }
            // 2) Apply cascaded sun shadows + focal car shadow map scissored to this split viewport.
            {
                auto* cmd = draw_commands();
                SDL_GPUColorTargetInfo target{};
                target.texture = split_out;
                target.load_op = SDL_GPU_LOADOP_LOAD;
                target.store_op = SDL_GPU_STOREOP_STORE;
                auto* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
                if (!pass) throw std::runtime_error(SDL_GetError());
                const SDL_Rect sc = scale_scissor(width, height);
                SDL_SetGPUScissor(pass, &sc);
                SDL_BindGPUGraphicsPipeline(pass, contact_apply.pipeline);
                auto* const csm_tex = sun_shadow_atlas ? sun_shadow_atlas : vp.depth_target;
                auto* const player_tex = player_shadow_map ? player_shadow_map : vp.depth_target;
                auto* const point_tex = point_shadow_atlas ? point_shadow_atlas : vp.depth_target;
                const SDL_GPUTextureSamplerBinding composite[]{
                    {input, point_sampler()},
                    {vp.depth_target, point_sampler()},
                    {vp.depth_target, point_sampler()},
                    {ao_geometry.output, screen_sampler},
                    {csm_tex, cmp_smp},
                    {player_tex, cmp_smp},
                    {ao_geometry.output, point_sampler()},
                    {point_tex, cmp_smp},
                    {ao_geometry.output, screen_sampler},
                    {ao_geometry.output, screen_sampler},
                    {ao_geometry.output, point_sampler()}};
                SDL_BindGPUFragmentSamplers(pass, 0, composite, 11);
                SDL_BindGPUFragmentStorageBuffers(pass, 0, &stage_ibl_buffer, 1);
                const unsigned flags = (frame_shadows.has_csm ? 1u : 0u) |
                                       (frame_shadows.has_player ? 2u : 0u) |
                                       (frame_shadows.has_point ? 32u : 0u);
                const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3> {
                    const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                    const float sign = std::copysign(1.f, diagonal);
                    return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
                };
                const auto r_axis = axis(vp.camera, 0), u_axis = axis(vp.camera, 1), f_axis = axis(vp.camera, 2);
                const auto& sun = vp.key_light;
                const float sun_share = sun[3];
                const std::array<float, 4> constants[]{
                    {sun_share, float(ao_w), float(ao_h), float(width) / float(ao_w)},
                    vp.depth_projection,
                    focal,
                    {sx, sy, sz, float(flags)},
                    {sun[0] * sx, sun[1] * sy, sun[2] * sz, 0.f},
                    {0.f, 0.f, 0.f, 0.f},
                    {inv[0], inv[4], inv[8],  inv[12]},
                    {inv[1], inv[5], inv[9],  inv[13]},
                    {inv[2], inv[6], inv[10], inv[14]},
                    frame_shadows.sun_right,
                    frame_shadows.sun_up,
                    frame_shadows.sun_forward,
                    frame_shadows.sun_origins[0],
                    frame_shadows.sun_origins[1],
                    frame_shadows.sun_origins[2],
                    frame_shadows.sun_origins[3],
                    frame_shadows.sun_depth_ranges[0],
                    frame_shadows.sun_depth_ranges[1],
                    frame_shadows.sun_depth_ranges[2],
                    frame_shadows.sun_depth_ranges[3],
                    frame_shadows.player_origin,
                    frame_shadows.player_depth_range,
                    frame_shadows.point_pos,
                    frame_shadows.point_color,
                    frame_shadows.point_atten,
                    frame_shadows.point_proj,
                    {0.f, 0.f, 0.f, sun_share},
                    {r_axis[1], u_axis[1], f_axis[1], sun_share},
                    {sun[0] * sx, sun[1] * sy, sun[2] * sz, 0.f}};
                SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
                SDL_EndGPURenderPass(pass);
                any_split_applied = true;
            }
        }
        current_camera = saved_camera;
        current_inv_view = saved_inv_view;
        shadow_casters = std::move(saved_casters);
        shadow_casters_target = saved_casters_target;
        stable_cascade_radius = saved_cascade_radius;
        stable_player_radius = saved_player_radius;
        frame_shadows = saved_frame_shadows;
        if (any_split_applied)
        {
            input = split_out;
            mark_pass("02_split_shadows");
        }
    }
    struct Pass { SceneFilter* filter; bool enabled; const char* name; std::array<float, 4> params; unsigned w, h; unsigned samplers = 1; unsigned storage = 0; };
    // Calibrate auto-exposure bounds per stage: allow pulling down overly bright daytime
    // tracks to eliminate the washed-out Xbox look while preserving night/dusk mood and studio depth.
    const bool is_dark_stage = stage_lighting.valid && (stage_lighting.is_night || stage_lighting.has_headlights);
    // Continuous 0..1 shadow-protection weight: 0.0 on bright daytime/sunset courses,
    // up to 0.70 on shadowed dusk/overcast courses (low Bank 0 scenery daylight),
    // 1.0 on night/headlight stages, and 0.35 for studio/showroom interiors.
    const float dark_stage_weight = !stage_lighting.valid ? 0.25f
        : is_dark_stage ? 1.0f
        : stage_lighting.from_course_table
            ? std::clamp((0.55f - stage_lighting.scenery_strength) / 0.45f, 0.0f, 0.70f)
            : 0.35f;
    const float exposure_target_key = !stage_lighting.valid ? 0.138f
        : is_dark_stage ? 0.105f
        : stage_lighting.from_course_table
            ? (0.140f - 0.010f * std::clamp(stage_lighting.sun_strength, 0.0f, 1.0f))
            : 0.142f;
    const float exposure_min = stage_lighting.valid
        ? (is_dark_stage
            ? 0.62f
            : (stage_lighting.from_course_table ? 0.40f : 0.52f))
        : 0.48f;
    const float exposure_max = stage_lighting.valid
        ? (is_dark_stage
            ? 1.75f
            : (stage_lighting.from_course_table ? 1.45f : 1.65f))
        : 1.50f;
    const bool fuse_contact_ao = contact && ao && !check_geometry;
    const bool fuse_contact_ssgi = contact && indirect && !check_geometry;
    const bool fuse_ao_ssgi = !fuse_contact_ao && ao && indirect && !check_geometry;
    const bool fuse_tonemap_cas_linear = use_tonemap && use_cas && !check_geometry &&
        rgba_target_format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    // The guest composites code values; light-dependent passes decode to linear
    // and re-encode their result. The UI is drawn after the display tone curve.
    const Pass passes[]{
        {&visible_reflection, resolve_baseline && race_depth && check_geometry && !visible_reflection.verified, "xbox_visible_reflection", {}, motion_w, motion_h, 2},
        {&ao_geometry, ao || contact || indirect || resolve_baseline || headlights_ready, "xbox_ao_geometry", {}, ao_w, ao_h, 2},
        {&scene_depth, check_depth, "xbox_scene_depth", check_depth ? depth_image->second.projection : std::array<float, 4>{}, 128, 96},
        {&camera_velocity, check_velocity, "xbox_camera_velocity", {}, 128, 96},
        {&race_velocity, (blur || (ao && ao_history_valid) || (indirect && (ssgi_history_valid || (rtgi_active && rtgi_history_valid)))) && !has_scene_velocity, "xbox_camera_velocity", {}, ao_w, ao_h},
        {&ssgi_trace, indirect && !rtgi_active, "xbox_ssgi_trace", {}, (ao_w + 1) / 2, (ao_h + 1) / 2, 3},
        {&ssgi_resolve, indirect && !rtgi_active, "xbox_ssgi_resolve", {}, ao_w, ao_h, 2},
        {&ssgi_temporal, indirect && !rtgi_active, "xbox_ssgi_temporal", {}, ao_w, ao_h, 5},
        {&contact_apply, contact, "xbox_contact_apply", {}, pre_w, pre_h, 11, 1},
        {&ao_apply, ao && !fuse_contact_ao, "xbox_ao_apply", {}, pre_w, pre_h, 6, 1},
        {&ssgi_apply, indirect && !fuse_contact_ssgi && !fuse_ao_ssgi, "xbox_ssgi_apply", {}, pre_w, pre_h, 6},
        {&headlights_apply, headlights_ready, "xbox_headlights_apply", {}, pre_w, pre_h, 5, 1},
        {&ssr_apply, resolve_ssr, "xbox_ssr_apply", {}, pre_w, pre_h, 7},
        {&shafts_trace, shafts, "xbox_shafts_trace", {}, (ao_w + 1) / 2, (ao_h + 1) / 2, 3},
        {&shafts_apply, shafts, "xbox_shafts_apply", {}, pre_w, pre_h, 3, 1},
        {&temporal_output, reconstruct, "xbox_temporal_output", frame_mirror_rect, width, height, 2},
        {&fxaa, use_fxaa, "fxaa", {1.f / width, 1.f / height, float(extended_scene_active()), 0}, width, height},
        {&motion_tiles, blur, "motion_tile", {}, tiles_w, tiles_h},
        {&motion_neighbors, blur, "motion_neighbor", {}, tiles_w, tiles_h},
        {&camera_blur, blur, "xbox_camera_blur", {}, width, height, 5},
        {&dof_composite, do_dof, "dof_composite", {}, width, height, 4},
        {&percentile, use_exposure, "exposure_percentile", {}, 1, 1, 0, 1},
        {&adapt, use_exposure, "exposure_adapt", {dt, float(history), exposure_min, exposure_max}, 1, 1, 2},
        // When GT7 tonemapping is active, fuse exposure + bloom composite directly into gt7_output
        // to eliminate two full-resolution RGBA16F passes and redundant sRGB round-trips.
        {&exposure_output, use_exposure && !use_tonemap, "exposure_output", {0, 0, 0, float(extended_pre_tonemap)}, width, height, 2},
        {&bloom_composite, use_bloom && !use_tonemap, "bloom_composite", {0, 0, float(extended_pre_tonemap), 0}, width, height, 2},
        {&tonemap, use_tonemap, "gt7_output", {float(hdr_output), paper_white_nits * display_headroom, paper_white_nits, 1.f}, width, height, 3},
        {&cas, use_cas && !fuse_tonemap_cas_linear, "cas", {float(width), float(height), fuse_tonemap_cas_linear ? 2.f : 0.f, display_headroom}, width, height},
    };
    bool reconstructed = false;
    bool temporal_fused_into_blur = false;
    SDL_GPUTexture* temporal_orig_source = nullptr;
    SDL_GPUTexture* cortao_output = nullptr;
    SDL_GPUTexture* rtgi_output = nullptr;
    SDL_GPUTexture* rtgi_refl_output = nullptr;
    bool rtgi_ran = false;
    std::vector<uint32_t> reference_depth;
    for (const auto& [filter, enabled, name, params, w, h, samplers, storage] : passes)
    {
        if (!enabled || (filter == &fxaa && reconstructed)) continue;
        auto* alpha_source = input;
        if (rtgi_active && !rtgi_ran && (filter == &contact_apply || filter == &ao_apply || filter == &ssgi_apply))
        {
            rtgi_ran = true;
            if (course_shadow_cache.valid && course_shadow_cache.rt_revision != rtgi_uploaded_course_revision)
            {
                rtgi->set_static_course(&course_shadow_cache.rt_mesh);
                rtgi_uploaded_course_revision = course_shadow_cache.rt_revision;
            }
            else if (!course_shadow_cache.valid && rtgi_uploaded_course_revision != 0)
            {
                rtgi->set_static_course(nullptr);
                rtgi_uploaded_course_revision = 0;
            }

            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const bool scene_jittered = jitter_frame == guest_frame && temporal && temporal->active();
            const float jx_ndc = scene_jittered ? current_jitter_ndc[0] : 0.f;
            const float jy_ndc = scene_jittered ? current_jitter_ndc[1] : 0.f;
            const float old_jx_ndc = scene_jittered ? previous_jitter_ndc[0] : 0.f;
            const float old_jy_ndc = scene_jittered ? previous_jitter_ndc[1] : 0.f;
            const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
                ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
            const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
                ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3>
            {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
            };
            const auto& prev_cam = previous_camera.valid ? previous_camera : current_camera;

            sgt::host::RtgiFrameParams rp{};
            rp.projection = {std::abs(m[0] / m[11]), std::abs(m[5] / m[11]),
                             m[8] / m[11] + jx_ndc + vp_ndc_x, m[9] / m[11] + jy_ndc + vp_ndc_y};
            rp.view_sign = {std::copysign(1.f, m[0]), std::copysign(1.f, m[5]), std::copysign(1.f, m[11]),
                            parked ? 45.0f : 140.0f};
            rp.inv_view_row0 = {inv[0], inv[4], inv[8],  inv[12]};
            rp.inv_view_row1 = {inv[1], inv[5], inv[9],  inv[13]};
            rp.inv_view_row2 = {inv[2], inv[6], inv[10], inv[14]};
            {
                using namespace DirectX;
                const XMMATRIX cur_v = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(current_camera.view.data()));
                const XMMATRIX cur_p = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(current_camera.projection.data()));
                XMFLOAT4X4 vp_m{};
                XMStoreFloat4x4(&vp_m, cur_v * cur_p);
                const float* vp = &vp_m._11;
                rp.view_proj_row0 = {vp[0], vp[4], vp[8],  vp[12]};
                rp.view_proj_row1 = {vp[1], vp[5], vp[9],  vp[13]};
                rp.view_proj_row2 = {vp[2], vp[6], vp[10], vp[14]};
                rp.view_proj_row3 = {vp[3], vp[7], vp[11], vp[15]};
            }
            const auto cr = axis(current_camera, 0), cu = axis(current_camera, 1), cf = axis(current_camera, 2);
            const auto pr = axis(prev_cam, 0), pu = axis(prev_cam, 1), pf = axis(prev_cam, 2);
            const float vel_z_scale = has_scene_velocity ? 1.f : std::abs(prev_cam.projection[11]);
            const bool cam_static = camera_continuous && !camera_moved;
            rp.cam_right = {cr[0], cr[1], cr[2], old_jx_ndc};
            rp.cam_up = {cu[0], cu[1], cu[2], old_jy_ndc};
            rp.cam_forward = {cf[0], cf[1], cf[2], vel_z_scale};
            rp.old_cam_right = {pr[0], pr[1], pr[2], jx_ndc};
            rp.old_cam_up = {pu[0], pu[1], pu[2], jy_ndc};
            rp.old_cam_forward = {pf[0], pf[1], pf[2], cam_static ? 1.f : 0.f};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                rp.mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                                  float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            if (stage_lighting.valid)
            {
                // Calibrated physical daylight sun irradiance so off-screen sunlit asphalt, walls & grass
                // radiate energy-conserving multi-bounce light without turning vehicles into emitters.
                const float sun_scale = stage_lighting.is_night ? 0.50f : (1.85f * (std::max)(stage_lighting.sun_strength, 0.35f));
                rp.sun_dir_strength = {stage_lighting.sun_world_dir[0], stage_lighting.sun_world_dir[1], stage_lighting.sun_world_dir[2],
                                       stage_lighting.sun_strength};
                rp.sun_color_shadow = {stage_lighting.sun_diffuse_linear[0] * sun_scale,
                                       stage_lighting.sun_diffuse_linear[1] * sun_scale,
                                       stage_lighting.sun_diffuse_linear[2] * sun_scale,
                                       stage_lighting.direct_share};
                const auto& sky = stage_lighting.fallback_sky_linear;
                const auto& gnd = stage_lighting.fallback_ground_linear;
                const float sky_gain = stage_lighting.is_night ? 0.45f : (parked ? 0.65f : 1.05f);
                rp.sky_zenith = {sky[0] * sky_gain, sky[1] * sky_gain, sky[2] * sky_gain, 1.0f};
                rp.sky_horizon = {(sky[0] * 0.72f + stage_lighting.sun_diffuse_linear[0] * 0.28f) * sky_gain,
                                  (sky[1] * 0.72f + stage_lighting.sun_diffuse_linear[1] * 0.28f) * sky_gain,
                                  (sky[2] * 0.72f + stage_lighting.sun_diffuse_linear[2] * 0.28f) * sky_gain,
                                  stage_lighting.is_night ? 1.0f : 0.0f};
                rp.sky_sun_side = {(sky[0] * 0.45f + stage_lighting.sun_diffuse_linear[0] * 0.55f) * sky_gain,
                                   (sky[1] * 0.45f + stage_lighting.sun_diffuse_linear[1] * 0.55f) * sky_gain,
                                   (sky[2] * 0.45f + stage_lighting.sun_diffuse_linear[2] * 0.55f) * sky_gain,
                                   parked ? 1.0f : 0.0f};
                rp.sky_ground = {gnd[0] * 0.75f, gnd[1] * 0.75f, gnd[2] * 0.75f, 1.0f};
                rp.local_light_count = (std::min)(stage_lighting.local_light_count, 4u);
                for (uint32_t li = 0; li < rp.local_light_count; ++li)
                {
                    const auto& sl = stage_lighting.local_lights[li];
                    rp.local_lights[li].pos_range = {sl.world_pos[0], sl.world_pos[1], sl.world_pos[2], sl.range};
                    rp.local_lights[li].color_type = {sl.diffuse_linear[0] * 1.85f, sl.diffuse_linear[1] * 1.85f, sl.diffuse_linear[2] * 1.85f, float(sl.type)};
                    rp.local_lights[li].dir_atten = {sl.world_dir[0], sl.world_dir[1], sl.world_dir[2], sl.attenuation[0]};
                    rp.local_lights[li].atten_extra = {sl.attenuation[1], sl.attenuation[2], sl.weight, 0.0f};
                }
            }
            else
            {
                auto kl = depth_image->second.key_light;
                if (kl[3] <= 0.f && last_course_key_light[3] > 0.f) kl = last_course_key_light;
                float wx = kl[0] * inv[0] + kl[1] * inv[4] + kl[2] * inv[8];
                float wy = kl[0] * inv[1] + kl[1] * inv[5] + kl[2] * inv[9];
                float wz = kl[0] * inv[2] + kl[1] * inv[6] + kl[2] * inv[10];
                const float wlen = std::sqrt(wx * wx + wy * wy + wz * wz);
                if (wlen > 1e-5f) { wx /= wlen; wy /= wlen; wz /= wlen; }
                else { wx = 0.25f; wy = 0.90f; wz = 0.35f; }
                const auto& sr = depth_image->second.sun_radiance;
                rp.sun_dir_strength = {wx, wy, wz, kl[3] > 0.f ? kl[3] : 0.75f};
                rp.sun_color_shadow = {sr[0] * 1.65f, sr[1] * 1.65f, sr[2] * 1.65f, kl[3]};
                rp.sky_zenith = {0.20f, 0.28f, 0.42f, 1.0f};
                rp.sky_horizon = {0.32f, 0.36f, 0.42f, 0.0f};
                rp.sky_sun_side = {0.42f, 0.38f, 0.34f, parked ? 1.0f : 0.0f};
                rp.sky_ground = {0.08f, 0.08f, 0.09f, 1.0f};
            }
            if (headlights_ready && frame_headlights.active && frame_headlights.count > 0u)
            {
                rp.headlight_count = (std::min)(frame_headlights.count, 6u);
                for (uint32_t hi = 0; hi < rp.headlight_count; ++hi)
                {
                    const auto& l = frame_headlights.lamps[hi];
                    const float px = l.eye[0] * inv[0] + l.eye[1] * inv[4] + l.eye[2] * inv[8] + inv[12];
                    const float py = l.eye[0] * inv[1] + l.eye[1] * inv[5] + l.eye[2] * inv[9] + inv[13];
                    const float pz = l.eye[0] * inv[2] + l.eye[1] * inv[6] + l.eye[2] * inv[10] + inv[14];
                    float fx = l.forward[0] * inv[0] + l.forward[1] * inv[4] + l.forward[2] * inv[8];
                    float fy = l.forward[0] * inv[1] + l.forward[1] * inv[5] + l.forward[2] * inv[9];
                    float fz = l.forward[0] * inv[2] + l.forward[1] * inv[6] + l.forward[2] * inv[10];
                    const float fl = std::sqrt(fx * fx + fy * fy + fz * fz);
                    if (fl > 1e-5f) { fx /= fl; fy /= fl; fz /= fl; }
                    float rx = l.right[0] * inv[0] + l.right[1] * inv[4] + l.right[2] * inv[8];
                    float ry = l.right[0] * inv[1] + l.right[1] * inv[5] + l.right[2] * inv[9];
                    float rz = l.right[0] * inv[2] + l.right[1] * inv[6] + l.right[2] * inv[10];
                    const float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
                    if (rl > 1e-5f) { rx /= rl; ry /= rl; rz /= rl; }
                    rp.headlights[hi].pos_half_sep = {px, py, pz, l.half_sep};
                    rp.headlights[hi].fwd_intensity = {fx, fy, fz, l.intensity * frame_headlights.beam_scale};
                    rp.headlights[hi].right_pad = {rx, ry, rz, 0.0f};
                }
            }
            const bool pbr_spec_valid_rt = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const uint32_t cur_scene = stage_lighting.valid ? stage_lighting.scene_id : 0u;
            const uint32_t cur_course = stage_lighting.valid ? stage_lighting.course_id : 0u;
            const bool cache_reset = (cur_scene != rtgi_last_scene_id || cur_course != rtgi_last_course_id || camera_cut);
            rtgi_last_scene_id = cur_scene;
            rtgi_last_course_id = cur_course;
            rp.frame_index = uint32_t(guest_frame);
            rp.history_valid = rtgi_history_valid;
            rp.pbr_spec_valid = pbr_spec_valid_rt;
            rp.reset_radiance_cache = cache_reset;

            const bool ssr_surface_valid_rt = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            auto* const vel_tex = has_scene_velocity ? scene_velocity : race_velocity.output;
            const sgt::host::RtDynamicMesh* dyn_mesh =
                (rt_dynamic_target == source && !rt_dynamic_mesh.indices.empty()) ? &rt_dynamic_mesh : nullptr;
            rtgi_output = rtgi->render(draw_commands(),
                                       input,
                                       ao_geometry.output,
                                       rtgi_history_valid ? old_ao_geometry.output : nullptr,
                                       vel_tex,
                                       pbr_spec_valid_rt ? pbr_spec_target : nullptr,
                                       ssr_surface_valid_rt ? ssr_surface_target : nullptr,
                                       ao_w, ao_h,
                                       rp,
                                       dyn_mesh);
            rtgi_refl_output = rtgi->reflection_output();
            mark_pass("03b_rtgi_path_trace");
        }
        if (ao && !cortao_output && (filter == &contact_apply || filter == &ao_apply))
        {
            if (!cortao || cortao->width() != ao_w || cortao->height() != ao_h)
            {
                cortao = std::make_unique<sgt::host::Cortao>(device, ao_w, ao_h);
                ao_history_valid = false;
            }
            const auto& m = current_camera.projection;
            const bool scene_jittered = jitter_frame == guest_frame && temporal && temporal->active();
            const float jx_ndc = scene_jittered ? current_jitter_ndc[0] : 0.f;
            const float jy_ndc = scene_jittered ? current_jitter_ndc[1] : 0.f;
            const float old_jx_ndc = scene_jittered ? previous_jitter_ndc[0] : 0.f;
            const float old_jy_ndc = scene_jittered ? previous_jitter_ndc[1] : 0.f;
            const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
                ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
            const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
                ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
            const float prev_vp_ndc_x = (previous_size_scale[0] > 0.f && std::abs(previous_viewport_offset[0]) < 4.f)
                ? (2.f * previous_viewport_offset[0] / previous_size_scale[0]) : vp_ndc_x;
            const float prev_vp_ndc_y = (previous_size_scale[1] > 0.f && std::abs(previous_viewport_offset[1]) < 4.f)
                ? (-2.f * previous_viewport_offset[1] / previous_size_scale[1]) : vp_ndc_y;
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 4>
            {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign, 0.f};
            };
            const auto& prev_cam = previous_camera.valid ? previous_camera : current_camera;
            sgt::host::CortaoParams cp{};
            cp.projection = {std::abs(m[0] / m[11]), std::abs(m[5] / m[11]),
                             m[8] / m[11] + jx_ndc + vp_ndc_x, m[9] / m[11] + jy_ndc + vp_ndc_y};
            cp.cam_right = axis(current_camera, 0);
            cp.cam_up = axis(current_camera, 1);
            cp.cam_forward = axis(current_camera, 2);
            cp.old_right = axis(prev_cam, 0);
            cp.old_up = axis(prev_cam, 1);
            cp.old_forward = axis(prev_cam, 2);
            {
                using namespace DirectX;
                const float sx = std::copysign(1.f, m[0]);
                const float sy = std::copysign(1.f, m[5]);
                const float sz = std::copysign(1.f, m[11]);
                const XMMATRIX scale_pos_z = XMMatrixScaling(sx, sy, sz);
                const XMMATRIX inv_v = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(current_inv_view.data()));
                const XMMATRIX old_v = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(prev_cam.view.data()));
                const XMMATRIX old_p = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(prev_cam.projection.data()));
                XMFLOAT4X4 vp_mat{};
                XMStoreFloat4x4(&vp_mat, scale_pos_z * inv_v * old_v * old_p);
                std::memcpy(cp.view_to_prev_clip.data(), &vp_mat, sizeof(vp_mat));
            }
            cp.jitter = {jx_ndc, jy_ndc, old_jx_ndc, old_jy_ndc};
            cp.radius = ao_radius;
            cp.vel_z_scale = has_scene_velocity ? 1.f : std::abs(prev_cam.projection[11]);
            cp.prev_proj_m11 = std::abs(prev_cam.projection[11]);
            cp.prev_vp_ndc_x = prev_vp_ndc_x;
            cp.prev_vp_ndc_y = prev_vp_ndc_y;
            cp.frame_index = uint32_t(guest_frame);
            cp.bent_normals = ao_bent_normals;
            cp.reset_history = !ao_history_valid;
            cp.camera_static = camera_continuous && !camera_moved;
            cp.has_scene_velocity = has_scene_velocity;
            auto* const vel_tex = has_scene_velocity ? scene_velocity : race_velocity.output;
            sgt::host::Cortao::PassCheckpoint cortao_cp = prof_mark;
            cortao_output = cortao->render(draw_commands(), ao_geometry.output,
                                           ao_history_valid ? old_ao_geometry.output : nullptr,
                                           vel_tex, cp, cortao_cp);
            if (race_depth && check_geometry && !verified_ao_history)
            {
                const auto combined = read_target(cortao_output, ao_w, ao_h, false, 2);
                const auto half_to_float = [](uint16_t hv) -> float
                {
                    const uint32_t sign = (uint32_t(hv) & 0x8000u) << 16;
                    uint32_t exp = (hv >> 10) & 0x1fu, mant = hv & 0x3ffu;
                    uint32_t bits = 0;
                    if (exp == 0)
                    {
                        if (mant)
                        {
                            exp = 113;
                            while (!(mant & 0x400u)) { mant <<= 1; --exp; }
                            bits = sign | (exp << 23) | ((mant & 0x3ffu) << 13);
                        }
                        else bits = sign;
                    }
                    else if (exp == 31) bits = sign | 0x7f800000u | (mant << 13);
                    else bits = sign | ((exp + 112u) << 23) | (mant << 13);
                    float f;
                    std::memcpy(&f, &bits, sizeof(f));
                    return f;
                };
                unsigned occluded = 0;
                for (size_t i = 0; i < combined.size(); i += 2)
                {
                    const float sample = half_to_float(uint16_t(combined[i] & 0xffffu));
                    if (!std::isfinite(sample) || sample < 0.f || sample > 1.f)
                        throw std::runtime_error("Invalid race ambient visibility");
                    if (sample < 0.95f) ++occluded;
                }
                if (occluded >= 16)
                {
                    verified_ao_history = true;
                    log << "Spartan CORTAO occluded " << occluded << " race samples cleanly.\n" << std::flush;
                }
            }
        }
        if (filter == &ssr_apply)
        {
            if (rtgi_active)
            {
                if (!rtgi_refl_output || !rt_refl_pbr_ready) continue;
            }
            else
            {
                sgt::host::ScreenSpaceReflections::PassCheckpoint ssr_cp = prof_mark;
                auto* ssr_out = pick_color_pool(w, h, input, pre_ao_scene, source, nullptr);
                input = apply_fidelityfx_ssr(input, source, depth_image->second.texture, depth_image->second.projection,
                                             ssr_w, ssr_h, w, h, ssr_out, parked, ssr_pbr_ready, resolve_baseline,
                                             has_scene_velocity, frame_mirror_rect, log, ssr_cp);
                continue;
            }
        }
        if (filter == &dof_composite)
        {
            const std::array<float, 4> dof_jitter = (reconstructed && temporal && temporal->active())
                ? std::array<float, 4>{current_jitter[0] / float(temporal->render_width()),
                                       current_jitter[1] / float(temporal->render_height()), 0.f, 0.f}
                : std::array<float, 4>{};
            auto* dof_out = pick_color_pool(w, h, input, pre_ao_scene, source, nullptr);
            input = apply_depth_of_field(input, depth_image->second.texture, depth_image->second.projection,
                                         dof_jitter, active_dof, w, h, dof_out);
            modern_dof_applied = true;
            mark_pass("dof");
            continue;
        }
        if (filter == &motion_tiles)
        {
            if (!motion_tile_compute)
            {
                motion_tile_compute = take_prewarmed_compute("motion_tile");
                if (!motion_tile_compute)
                {
                    SDL_GPUComputePipelineCreateInfo info{};
                    info.num_samplers = 1;
                    info.num_readwrite_storage_textures = 1;
                    info.num_uniform_buffers = 1;
                    info.threadcount_x = info.threadcount_y = 8;
                    info.threadcount_z = 1;
                    motion_tile_compute = load_compute(device, "motion_tile", info);
                }
            }
            if (!filter->output || w != filter->width || h != filter->height)
            {
                if (filter->output) SDL_ReleaseGPUTexture(device, filter->output);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
                desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
                desc.width = w;
                desc.height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                filter->output = SDL_CreateGPUTexture(device, &desc);
                if (!filter->output) throw std::runtime_error(SDL_GetError());
                filter->width = w;
                filter->height = h;
            }
            auto* const active_velocity = has_scene_velocity ? scene_velocity : race_velocity.output;
            const std::array<float, 4> jitter_uv = (reconstructed && temporal && temporal->active())
                ? std::array<float, 4>{current_jitter[0] / float(temporal->render_width()),
                                       current_jitter[1] / float(temporal->render_height()), 0, 0}
                : std::array<float, 4>{};
            const float tick_rate = current_camera.tick_rate ? float(current_camera.tick_rate) : 60.f;
            const std::array<float, 4> settings[]{
                {float(blur_vel_w), float(blur_vel_h), float(width), float(height)},
                {(tick_rate / 240.f) * interp_blur_scale, 32.f, 0, float(hdr_output)}, jitter_uv, depth_image->second.projection};
            auto* cmd = draw_commands();
            const SDL_GPUStorageTextureReadWriteBinding out_binding{filter->output, 0, 0, false};
            auto* cpass = SDL_BeginGPUComputePass(cmd, &out_binding, 1, nullptr, 0);
            if (!cpass)
            {
                const std::string error = SDL_GetError();
                cancel_draws();
                throw std::runtime_error(error);
            }
            SDL_BindGPUComputePipeline(cpass, motion_tile_compute);
            const SDL_GPUTextureSamplerBinding in_binding{active_velocity, point_sampler()};
            SDL_BindGPUComputeSamplers(cpass, 0, &in_binding, 1);
            SDL_PushGPUComputeUniformData(cmd, 0, settings, sizeof(settings));
            SDL_DispatchGPUCompute(cpass, w, h, 1);
            SDL_EndGPUComputePass(cpass);
            mark_pass(name);
            continue;
        }
        if (filter == &tonemap && fuse_tonemap_cas_linear)
        {
            SDL_GPUTexture* bloom_pyramid = nullptr;
            if (use_bloom)
            {
                SDL_GPUTexture* bloom_exp = use_exposure ? adapt.output : nullptr;
                bloom_pyramid = build_bloom_pyramid(input, width, height, bloom_exp);
                mark_pass("bloom_pyramid");
            }
            if (use_exposure)
            {
                exposure_output.width = width;
                exposure_output.height = height;
            }
            if (!gt7_cas_fused_compute)
            {
                gt7_cas_fused_compute = take_prewarmed_compute("gt7_cas_fused");
                if (!gt7_cas_fused_compute)
                {
                    SDL_GPUComputePipelineCreateInfo info{};
                    info.num_samplers = 3;
                    info.num_readwrite_storage_textures = 1;
                    info.num_uniform_buffers = 1;
                    info.threadcount_x = info.threadcount_y = 16;
                    info.threadcount_z = 1;
                    gt7_cas_fused_compute = load_compute(device, "gt7_cas_fused", info);
                }
            }
            auto* pass_output = pick_color_pool(w, h, input, pre_ao_scene, alpha_source, source);
            filter->width = w;
            filter->height = h;
            const std::array<float, 4> fused_constants[]{
                params,
                {use_exposure ? 1.f : 0.f, use_bloom ? 1.f : 0.f, dark_stage_weight, display_headroom},
                {float(w), float(h), 1.f / float(w), 1.f / float(h)}};
            auto* cmd = draw_commands();
            const SDL_GPUStorageTextureReadWriteBinding out_binding{pass_output, 0, 0, false};
            auto* cpass = SDL_BeginGPUComputePass(cmd, &out_binding, 1, nullptr, 0);
            if (!cpass)
            {
                const std::string error = SDL_GetError();
                cancel_draws();
                throw std::runtime_error(error);
            }
            SDL_BindGPUComputePipeline(cpass, gt7_cas_fused_compute);
            const SDL_GPUTextureSamplerBinding fused_inputs[]{
                {input, point_sampler()},
                {use_exposure ? adapt.output : input, point_sampler()},
                {use_bloom && bloom_pyramid ? bloom_pyramid : input, screen_sampler}};
            SDL_BindGPUComputeSamplers(cpass, 0, fused_inputs, 3);
            SDL_PushGPUComputeUniformData(cmd, 0, fused_constants, sizeof(fused_constants));
            SDL_DispatchGPUCompute(cpass, (w + 15u) / 16u, (h + 15u) / 16u, 1u);
            SDL_EndGPUComputePass(cpass);
            input = pass_output;
            mark_pass("gt7_cas_fused");
            continue;
        }
        if (filter == &temporal_output)
        {
            sgt::host::ScreenSpaceReflections::PassCheckpoint t_cp = prof_mark;
            auto* result = reconstruct_scene(input, depth_image->second.texture, w, h, frame_mirror_rect, log, t_cp);
            mark_pass("temporal.dlss");
            if (!result) continue;
            input = result;
            reconstructed = true;
            // Fuse temporal sRGB output, alpha restore, and mirror preservation directly into
            // xbox_camera_blur to eliminate a full-resolution RGBA16F pass and per-tap sRGB decodes.
            if (blur && !check_geometry)
            {
                temporal_fused_into_blur = true;
                temporal_orig_source = pre_dlss_scaled ? source : alpha_source;
                continue;
            }
        }
        const bool first_camera_blur = filter == &camera_blur && !filter->pipeline;
        const bool velocity = filter == &camera_velocity || filter == &race_velocity;
        const bool tiles = filter == &motion_tiles || filter == &motion_neighbors;
        const bool baseline_pass = filter == &visible_reflection;
        const bool ao_surface = filter == &ao_geometry;
        const bool ssgi_pass = filter == &ssgi_trace || filter == &ssgi_resolve || filter == &ssgi_temporal;
        const bool float_color_pass = filter == &bloom_composite || filter == &exposure_output;
        const bool intermediate = baseline_pass || filter == &shafts_trace || ssgi_pass || ao_surface || tiles || velocity || filter == &scene_depth || filter == &percentile || filter == &adapt;
        const auto format = (filter == &shafts_trace || ssgi_pass || float_color_pass) ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT : (ao_surface || baseline_pass) ? SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT : tiles ? SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT : velocity ? SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT : intermediate ? SDL_GPU_TEXTUREFORMAT_R32_FLOAT : rgba_target_format;
        if (!filter->pipeline)
        {
            const unsigned num_targets = 1u;
            filter->pipeline = take_prewarmed_graphics(filter_pipeline_key(name, format, num_targets));
            if (!filter->pipeline)
            {
                auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
                auto fs = load_shader(device, name, SDL_GPU_SHADERSTAGE_FRAGMENT, samplers, 1, storage);
                SDL_GPUColorTargetDescription colors[1]{};
                colors[0].format = format;
                SDL_GPUGraphicsPipelineCreateInfo pipeline{};
                pipeline.vertex_shader = vs.get();
                pipeline.fragment_shader = fs.get();
                pipeline.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
                pipeline.target_info.color_target_descriptions = colors;
                pipeline.target_info.num_color_targets = num_targets;
                filter->pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeline);
                if (!filter->pipeline) throw std::runtime_error(SDL_GetError());
            }
        }
        const bool use_color_pool = !intermediate && format == rgba_target_format;
        SDL_GPUTexture* pass_output = nullptr;
        if (use_color_pool)
        {
            auto* const keep_tex = (filter == &camera_blur && temporal_fused_into_blur && temporal_orig_source)
                ? temporal_orig_source : alpha_source;
            pass_output = pick_color_pool(w, h, input, pre_ao_scene, keep_tex, source);
            filter->width = w;
            filter->height = h;
        }
        else
        {
            if (!filter->output || w != filter->width || h != filter->height)
            {
                if (filter->output) SDL_ReleaseGPUTexture(device, filter->output);
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = format;
                desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
                desc.width = w;
                desc.height = h;
                desc.layer_count_or_depth = desc.num_levels = 1;
                filter->output = SDL_CreateGPUTexture(device, &desc);
                if (!filter->output) throw std::runtime_error(SDL_GetError());
                filter->width = w;
                filter->height = h;
            }
            pass_output = filter->output;
        }
        if (filter == &percentile)
        {
            meter_scene(input, width, height, extended_pre_tonemap);
            mark_pass("meter_scene");
        }
        SDL_GPUTexture* bloom_pyramid = nullptr;
        if (filter == &bloom_composite || (filter == &tonemap && use_bloom))
        {
            SDL_GPUTexture* bloom_exp = (filter == &tonemap && use_exposure) ? adapt.output : nullptr;
            bloom_pyramid = build_bloom_pyramid(input, width, height, bloom_exp);
            mark_pass("bloom_pyramid");
        }
        if (filter == &tonemap && use_exposure)
        {
            exposure_output.width = width;
            exposure_output.height = height;
        }
        auto* cmd = draw_commands();
        SDL_GPUColorTargetInfo targets[1]{};
        targets[0].texture = pass_output;
        targets[0].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[0].store_op = SDL_GPU_STOREOP_STORE;
        targets[0].cycle = false;
        auto* pass = SDL_BeginGPURenderPass(cmd, targets, 1u, nullptr);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            cancel_draws();
            throw std::runtime_error(error);
        }
        if (filter == &ao_apply && indirect && !fuse_ao_ssgi && !fuse_contact_ssgi) pre_ao_scene = input;
        auto* scene = input;
        auto* secondary = filter == &temporal_output ? (pre_dlss_scaled ? source : alpha_source)
                        : filter == &bloom_composite ? bloom_pyramid : input;
        if (filter == &ssgi_trace) secondary = ao_geometry.output;
        auto* const active_velocity = has_scene_velocity ? scene_velocity : race_velocity.output;
        if (filter == &ao_geometry || filter == &scene_depth || velocity) scene = depth_image->second.texture;
        if (filter == &motion_tiles) scene = active_velocity;
        if (filter == &motion_neighbors) scene = motion_tiles.output;
        if (filter == &camera_blur) secondary = active_velocity;
        if (filter == &adapt)
        {
            scene = percentile.output;
            secondary = history ? previous_exposure : scene;
        }
        if (filter == &exposure_output) secondary = adapt.output;
        const SDL_GPUTextureSamplerBinding bindings[]{
            {scene, (ao_surface || filter == &scene_depth || velocity || tiles || filter == &percentile || filter == &adapt) ? point_sampler() : screen_sampler},
            {secondary, (filter == &camera_blur || filter == &ssgi_trace || filter == &adapt || filter == &exposure_output) ? point_sampler() : screen_sampler},
            {blur ? depth_image->second.texture : nullptr, blur ? point_sampler() : nullptr},
            {motion_neighbors.output, blur ? point_sampler() : nullptr},
            {temporal_fused_into_blur && temporal_orig_source ? temporal_orig_source : scene, temporal_fused_into_blur && temporal_orig_source ? screen_sampler : point_sampler()}};
        SDL_BindGPUGraphicsPipeline(pass, filter->pipeline);
        if (baseline_pass)
        {
            const SDL_GPUTextureSamplerBinding inputs[]{{race_baseline, point_sampler()}, {baseline_depth, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, inputs, 2);
        }
        else if (filter == &ssr_apply)
        {
            const SDL_GPUTextureSamplerBinding inputs[]{
                {scene, screen_sampler},
                {depth_image->second.texture, point_sampler()},
                {refl_pbr_ready ? pbr_spec_target : scene, point_sampler()},
                {refl_pbr_ready ? ssr_surface_target : scene, point_sampler()},
                {resolve_baseline && race_baseline ? race_baseline : scene, point_sampler()},
                {ao_geometry.output ? ao_geometry.output : scene, point_sampler()},
                {rtgi_refl_output ? rtgi_refl_output : scene, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, inputs, samplers);
        }
        else if (filter == &shafts_trace)
        {
            if (!shadow_compare_sampler)
            {
                SDL_GPUSamplerCreateInfo smp{};
                smp.min_filter = smp.mag_filter = SDL_GPU_FILTER_LINEAR;
                smp.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
                smp.address_mode_u = smp.address_mode_v = smp.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
                smp.enable_compare = true;
                smp.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
                shadow_compare_sampler = SDL_CreateGPUSampler(device, &smp);
                if (!shadow_compare_sampler) throw std::runtime_error(SDL_GetError());
            }
            auto* const csm_tex = sun_shadow_atlas ? sun_shadow_atlas : depth_image->second.texture;
            auto* const player_tex = player_shadow_map ? player_shadow_map : depth_image->second.texture;
            const SDL_GPUTextureSamplerBinding shaft_inputs[]{
                {depth_image->second.texture, point_sampler()},
                {csm_tex, shadow_compare_sampler},
                {player_tex, shadow_compare_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, shaft_inputs, samplers);
        }
        else if (filter == &tonemap)
        {
            const SDL_GPUTextureSamplerBinding grade_inputs[]{
                {scene, point_sampler()},
                {use_exposure ? adapt.output : scene, point_sampler()},
                {use_bloom && bloom_pyramid ? bloom_pyramid : scene, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, grade_inputs, 3);
        }
        else if (filter == &shafts_apply)
        {
            const SDL_GPUTextureSamplerBinding shaft_inputs[]{
                {scene, point_sampler()},
                {shafts_trace.output, screen_sampler},
                {depth_image->second.texture, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, shaft_inputs, samplers);
        }
        else if (filter == &ao_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            auto* const gi_tex = rtgi_output ? rtgi_output : ssgi_temporal.output;
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()}, {cortao_output ? cortao_output : ao_geometry.output, screen_sampler},
                {depth_image->second.texture, point_sampler()}, {ao_geometry.output, screen_sampler},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()},
                {(fuse_ao_ssgi && gi_tex) ? gi_tex : ao_geometry.output, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &ssgi_trace)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const SDL_GPUTextureSamplerBinding trace_inputs[]{
                {scene, screen_sampler}, {ao_geometry.output, point_sampler()},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, screen_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, trace_inputs, samplers);
        }
        else if (filter == &ssgi_resolve)
        {
            const SDL_GPUTextureSamplerBinding resolve_inputs[]{
                {ao_geometry.output, point_sampler()}, {ssgi_trace.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, resolve_inputs, samplers);
        }
        else if (filter == &ssgi_temporal)
        {
            const SDL_GPUTextureSamplerBinding temporal_inputs[]{
                {ssgi_resolve.output, point_sampler()}, {ssgi_history_valid ? old_ssgi_temporal.output : ssgi_resolve.output, point_sampler()},
                {ssgi_history_valid && active_velocity ? active_velocity : ao_geometry.output, point_sampler()},
                {ao_geometry.output, point_sampler()}, {ssgi_history_valid ? old_ao_geometry.output : ao_geometry.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, temporal_inputs, samplers);
        }
        else if (filter == &ssgi_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            auto* const gi_tex = rtgi_output ? rtgi_output : ssgi_temporal.output;
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()}, {gi_tex ? gi_tex : ao_geometry.output, point_sampler()},
                {depth_image->second.texture, point_sampler()}, {ao_geometry.output, point_sampler()},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()},
                {pre_ao_scene, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &headlights_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            auto* const hl_tex = headlight_shadow_atlas ? headlight_shadow_atlas : depth_image->second.texture;
            auto* const cmp_smp = ensure_shadow_compare_sampler();
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()},
                {depth_image->second.texture, point_sampler()},
                {ao_geometry.output, screen_sampler},
                {hl_tex, cmp_smp},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &ao_geometry)
        {
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            const SDL_GPUTextureSamplerBinding composite[]{
                {depth_image->second.texture, point_sampler()},
                {ssr_surface_valid ? ssr_surface_target : depth_image->second.texture, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &contact_apply)
        {
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            auto* const sss_tex = contact_mask ? contact_mask : depth_image->second.texture;
            auto* const csm_tex = sun_shadow_atlas ? sun_shadow_atlas : depth_image->second.texture;
            auto* const player_tex = player_shadow_map ? player_shadow_map : depth_image->second.texture;
            auto* const point_tex = point_shadow_atlas ? point_shadow_atlas : depth_image->second.texture;
            auto* const cmp_smp = ensure_shadow_compare_sampler();
            const SDL_GPUTextureSamplerBinding composite[]{
                {scene, point_sampler()},
                {sss_tex, point_sampler()},
                {depth_image->second.texture, point_sampler()},
                {ao_geometry.output, screen_sampler},
                {csm_tex, cmp_smp},
                {player_tex, cmp_smp},
                {pbr_spec_valid ? pbr_spec_target : ao_geometry.output, point_sampler()},
                {point_tex, cmp_smp},
                {fuse_contact_ao && cortao_output ? cortao_output : ao_geometry.output, screen_sampler},
                {(fuse_contact_ssgi && (rtgi_output || (!rtgi_active && ssgi_temporal.output)))
                    ? (rtgi_output ? rtgi_output : ssgi_temporal.output)
                    : ao_geometry.output, screen_sampler},
                {ssr_surface_valid ? ssr_surface_target : ao_geometry.output, point_sampler()}};
            SDL_BindGPUFragmentSamplers(pass, 0, composite, samplers);
        }
        else if (filter == &percentile)
        {
            SDL_BindGPUFragmentStorageBuffers(pass, 0, &histogram, 1);
        }
        else SDL_BindGPUFragmentSamplers(pass, 0, bindings, samplers);
        if (storage > 0 && filter != &percentile)
        {
            ensure_stage_ibl_resources();
            SDL_BindGPUFragmentStorageBuffers(pass, 0, &stage_ibl_buffer, 1);
        }
        const bool scene_jittered = jitter_frame == guest_frame && temporal && temporal->active();
        const float jx_ndc = scene_jittered ? current_jitter_ndc[0] : 0.f;
        const float jy_ndc = scene_jittered ? current_jitter_ndc[1] : 0.f;
        const float old_jx_ndc = scene_jittered ? previous_jitter_ndc[0] : 0.f;
        const float old_jy_ndc = scene_jittered ? previous_jitter_ndc[1] : 0.f;
        // Account for Xbox NV2A viewport pixel-center offset (e.g. +0.53125 in 640x576)
        // applied in the vertex shader so depth-reconstructed eye/world positions align
        // exactly with world-space shadow maps and reflections.
        const float vp_ndc_x = (current_size_scale[0] > 0.f && std::abs(current_viewport_offset[0]) < 4.f)
            ? (2.f * current_viewport_offset[0] / current_size_scale[0]) : 0.f;
        const float vp_ndc_y = (current_size_scale[1] > 0.f && std::abs(current_viewport_offset[1]) < 4.f)
            ? (-2.f * current_viewport_offset[1] / current_size_scale[1]) : 0.f;
        const float focal_jx = jx_ndc + vp_ndc_x;
        const float focal_jy = jy_ndc + vp_ndc_y;
        const bool camera_static = camera_continuous && !camera_moved;
        if (filter == &ssgi_temporal)
        {
            // View matrix columns give the camera basis in world space. The
            // reconstructed positive-Z frame follows clip W on both Xbox projections.
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 4> {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign, 0};
            };
            const bool valid_hist = ssgi_history_valid;
            const float vel_z_scale = has_scene_velocity ? 1.f : std::abs(previous_camera.projection[11]);
            const std::array<float, 4> constants[]{
                {0, 0, 1, vel_z_scale}, {1.f / ao_w, 1.f / ao_h, float(valid_hist), .92f},
                {jx_ndc, jy_ndc, float(camera_static), 0},
                axis(current_camera,0), axis(current_camera,1), axis(current_camera,2),
                axis(previous_camera,0), axis(previous_camera,1), axis(previous_camera,2),
                {old_jx_ndc, old_jy_ndc, 0, 0}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &ao_apply || filter == &ssgi_apply)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3> {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
            };
            const auto r_axis = axis(current_camera, 0), u_axis = axis(current_camera, 1), f_axis = axis(current_camera, 2);
            auto sun = depth_image->second.key_light;
            if (sun[3] <= 0 && last_course_key_light[3] > 0) sun = last_course_key_light;
            const float sun_share = sun[3];
            sun[0] *= std::copysign(1.f, m[0]);
            sun[1] *= std::copysign(1.f, m[5]);
            sun[2] *= std::copysign(1.f, m[11]);
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            if (filter == &ao_apply)
            {
                const bool gi_ready = (rtgi_output != nullptr) || (!rtgi_active && ssgi_temporal.output != nullptr);
                sun[3] = float((ao_bent_normals ? 1 : 0) | (pbr_spec_valid ? 2 : 0));
                const std::array<float, 4> constants[]{
                    {ao_intensity, float(ao_w), float(ao_h), float(w) / float(ao_w)},
                    depth_image->second.projection,
                    focal,
                    {r_axis[1], u_axis[1], f_axis[1], sun_share},
                    sun,
                    mirror_rect,
                    {(fuse_ao_ssgi && gi_ready) ? (rtgi_output ? 1.0f : 1.15f) : 0.f, rtgi_output ? 1.f : 0.f, 0.f, 0.f}};
                SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
            }
            else
            {
                const bool gi_ready = (rtgi_output != nullptr) || (!rtgi_active && ssgi_temporal.output != nullptr);
                sun[3] = float((pbr_spec_valid ? 1 : 0) | (rtgi_output ? 2 : 0));
                const std::array<float, 4> constants[]{
                    depth_image->second.projection,
                    focal,
                    {float(ao_w), float(ao_h), float(w) / float(ao_w), gi_ready ? (rtgi_output ? 1.0f : 1.15f) : 0.f},
                    {r_axis[1], u_axis[1], f_axis[1], sun_share},
                    sun,
                    mirror_rect};
                SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
            }
        }
        else if (filter == &ssgi_trace)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            const std::array<float, 4> constants[]{
                {focal[0], focal[1], 1.f, 5.5f},
                {1.f / ao_w, 1.f / ao_h, pbr_spec_valid ? 1.f : 0.f, float(guest_frame % 65536)},
                {focal[2], focal[3], 0.f, 0.f},
                mirror_rect};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &headlights_apply)
        {
            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const unsigned lamp_count = (std::min)(frame_headlights.count, max_headlight_cars);
            const unsigned flags = (frame_headlights.has_shadows ? 1u : 0u) |
                                   (pbr_spec_valid ? 2u : 0u) |
                                   ((lamp_count & 15u) << 4u);
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            struct HeadlightsUniforms
            {
                std::array<float, 4> options;
                std::array<float, 4> clip_zw;
                std::array<float, 4> focal_offset;
                std::array<float, 4> view_sign;
                std::array<float, 4> mirror_rect;
                std::array<float, 4> inv_view_row0;
                std::array<float, 4> inv_view_row1;
                std::array<float, 4> inv_view_row2;
                std::array<float, 4> shadow_proj;
                std::array<std::array<float, 4>, 6> lamp_pos;
                std::array<std::array<float, 4>, 6> lamp_fwd;
                std::array<std::array<float, 4>, 6> lamp_right;
                std::array<std::array<float, 4>, 6> lamp_up;
            } constants{};
            constants.options = {frame_headlights.beam_scale, float(ao_w), float(ao_h), float(w) / float(ao_w)};
            constants.clip_zw = depth_image->second.projection;
            constants.focal_offset = focal;
            constants.view_sign = {sx, sy, sz, float(flags)};
            constants.mirror_rect = mirror_rect;
            constants.inv_view_row0 = {inv[0], inv[4], inv[8],  inv[12]};
            constants.inv_view_row1 = {inv[1], inv[5], inv[9],  inv[13]};
            constants.inv_view_row2 = {inv[2], inv[6], inv[10], inv[14]};
            constants.shadow_proj = {1.0f, 1.5f, 0.25f, 95.0f};
            for (unsigned i = 0; i < lamp_count; ++i)
            {
                const auto& l = frame_headlights.lamps[i];
                constants.lamp_pos[i] = {l.eye[0], l.eye[1], l.eye[2], l.half_sep};
                constants.lamp_fwd[i] = {l.forward[0], l.forward[1], l.forward[2], l.intensity};
                constants.lamp_right[i] = {l.right[0], l.right[1], l.right[2], float(i)};
                constants.lamp_up[i] = {l.up[0], l.up[1], l.up[2], 0.0f};
            }
            SDL_PushGPUFragmentUniformData(cmd, 0, &constants, sizeof(constants));
        }
        else if (filter == &contact_apply)
        {
            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const bool pbr_spec_valid = use_pbr && pbr_spec_target && pbr_spec_source == source &&
                pbr_spec_depth == depth_image->second.texture && pbr_spec_width == src_w && pbr_spec_height == src_h;
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            const unsigned flags = (frame_shadows.has_csm ? 1u : 0u) |
                                   (frame_shadows.has_player ? 2u : 0u) |
                                   (sss_active ? 4u : 0u) |
                                   (pbr_spec_valid ? 8u : 0u) |
                                   (parked ? 16u : 0u) |
                                   (frame_shadows.has_point ? 32u : 0u) |
                                   (ssr_surface_valid ? 64u : 0u);
            auto sun = depth_image->second.key_light;
            if (sun[3] <= 0 && last_course_key_light[3] > 0 && !frame_shadows.has_point) sun = last_course_key_light;
            const float sun_share = sun[3];
            std::array<float, 4> mirror_rect{0, 0, 0, 0};
            if (race_depth && frame_mirror_view.w > 0 && frame_mirror_view.h > 0)
            {
                mirror_rect = {float(frame_mirror_view.x) / motion_w, float(frame_mirror_view.y) / motion_h,
                               float(frame_mirror_view.x + frame_mirror_view.w) / motion_w, float(frame_mirror_view.y + frame_mirror_view.h) / motion_h};
            }
            const auto axis = [](const RaceCamera& camera, unsigned col) -> std::array<float, 3> {
                const float diagonal = camera.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
                const float sign = std::copysign(1.f, diagonal);
                return {camera.view[col] * sign, camera.view[col + 4] * sign, camera.view[col + 8] * sign};
            };
            const auto r_axis = axis(current_camera, 0), u_axis = axis(current_camera, 1), f_axis = axis(current_camera, 2);
            auto ao_sun = depth_image->second.key_light;
            if (ao_sun[3] <= 0 && last_course_key_light[3] > 0) ao_sun = last_course_key_light;
            const float ao_sun_share = ao_sun[3];
            const std::array<float, 4> constants[]{
                {sun_share, float(ao_w), float(ao_h), float(w) / float(ao_w)},
                depth_image->second.projection,
                focal,
                {sx, sy, sz, float(flags)},
                {sun[0] * sx, sun[1] * sy, sun[2] * sz, shadow_settings.screen_space_shadows_intensity},
                mirror_rect,
                {inv[0], inv[4], inv[8],  inv[12]},
                {inv[1], inv[5], inv[9],  inv[13]},
                {inv[2], inv[6], inv[10], inv[14]},
                frame_shadows.sun_right,
                frame_shadows.sun_up,
                frame_shadows.sun_forward,
                frame_shadows.sun_origins[0],
                frame_shadows.sun_origins[1],
                frame_shadows.sun_origins[2],
                frame_shadows.sun_origins[3],
                frame_shadows.sun_depth_ranges[0],
                frame_shadows.sun_depth_ranges[1],
                frame_shadows.sun_depth_ranges[2],
                frame_shadows.sun_depth_ranges[3],
                frame_shadows.player_origin,
                frame_shadows.player_depth_range,
                frame_shadows.point_pos,
                frame_shadows.point_color,
                frame_shadows.point_atten,
                frame_shadows.point_proj,
                {fuse_contact_ao ? ao_intensity : 0.f,
                 (fuse_contact_ssgi && (rtgi_output || (!rtgi_active && ssgi_temporal.output))) ? (rtgi_output ? 1.0f : 1.15f) : 0.f,
                 ao_bent_normals ? 1.f : 0.f, ao_sun_share},
                {r_axis[1], u_axis[1], f_axis[1], ao_sun_share},
                {ao_sun[0] * sx, ao_sun[1] * sy, ao_sun[2] * sz, rtgi_output ? 1.f : 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &ssr_apply)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + vp_ndc_x, m[9] / m[11] + vp_ndc_y};
            const unsigned ssr_flags = (refl_pbr_ready ? 1u : 0u) | (resolve_baseline ? 2u : 0u) |
                                       (extended_scene_active() ? 4u : 0u) | (parked ? 8u : 0u) |
                                       (rtgi_refl_output ? 16u : 0u);
            const std::array<float, 4> constants[]{
                depth_image->second.projection,
                focal,
                {std::copysign(1.f, m[0]), std::copysign(1.f, m[5]), std::copysign(1.f, m[11]), float(ssr_flags)},
                {float(width), float(height), 1.f / float(width), 1.f / float(height)},
                frame_mirror_rect,
                {float(guest_frame % 65536), 1.f / float((std::max)(ao_w, 1u)), 1.f / float((std::max)(ao_h, 1u)), 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants, sizeof(constants));
        }
        else if (filter == &ao_geometry)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const std::array<float, 4> texel{1.f / ao_w, 1.f / ao_h, 0, 0};
            const bool ssr_surface_valid = use_pbr && ssr_surface_target && ssr_surface_source == source &&
                ssr_surface_depth == depth_image->second.texture && ssr_surface_width == src_w && ssr_surface_height == src_h;
            const std::array<float, 4> view_sign{
                std::copysign(1.f, m[0]), std::copysign(1.f, m[5]), std::copysign(1.f, m[11]),
                ssr_surface_valid ? 1.f : 0.f};
            const std::array<std::array<float, 4>, 4> constants{
                depth_image->second.projection, focal, texel, view_sign};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants.data(), sizeof(constants));
        }
        else if (ao_surface || filter == &ssgi_resolve)
        {
            const auto& m = current_camera.projection;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const std::array<float, 4> texel{1.f / ao_w, 1.f / ao_h, 0, 0};
            std::array<std::array<float, 4>, 3> constants;
            if (filter == &ssgi_resolve)
                constants = {{{focal[0], focal[1], 1.f, 5.5f}, texel, {focal[2], focal[3], 0, 0}}};
            else
                constants = {{{focal[0], focal[1], 1, ao_radius}, {texel[0], texel[1], ao_bent_normals ? 1.f : 0.f, 0}, {focal[2], focal[3], 0, 0}}};
            SDL_PushGPUFragmentUniformData(cmd, 0, constants.data(), sizeof(constants));
        }
        else if (filter == &shafts_trace || filter == &shafts_apply)
        {
            const auto& m = current_camera.projection;
            const auto& inv = current_inv_view;
            const std::array<float, 4> focal{std::abs(m[0] / m[11]), std::abs(m[5] / m[11]), m[8] / m[11] + focal_jx, m[9] / m[11] + focal_jy};
            const float sx = std::copysign(1.f, m[0]);
            const float sy = std::copysign(1.f, m[5]);
            const float sz = std::copysign(1.f, m[11]);
            const unsigned shaft_flags = (frame_shadows.has_csm ? 1u : 0u) |
                                         (frame_shadows.has_player ? 2u : 0u) |
                                         (extended_scene_active() ? 4u : 0u) |
                                         ((stage_lighting.valid && stage_lighting.is_night) ? 8u : 0u);
            std::array<float, 4> sun_world{};
            std::array<float, 4> sun_view{};
            std::array<float, 4> radiance{};
            if (stage_lighting.valid)
            {
                sun_world = {stage_lighting.sun_world_dir[0], stage_lighting.sun_world_dir[1], stage_lighting.sun_world_dir[2], stage_lighting.sun_strength};
                sun_view = {stage_lighting.sun_eye_dir[0] * sx, stage_lighting.sun_eye_dir[1] * sy, stage_lighting.sun_eye_dir[2] * sz, stage_lighting.sun_elevation};
                radiance = {stage_lighting.sun_diffuse_linear[0], stage_lighting.sun_diffuse_linear[1], stage_lighting.sun_diffuse_linear[2], stage_lighting.direct_share};
            }
            else
            {
                const auto& kl = depth_image->second.key_light;
                float wx = kl[0] * inv[0] + kl[1] * inv[4] + kl[2] * inv[8];
                float wy = kl[0] * inv[1] + kl[1] * inv[5] + kl[2] * inv[9];
                float wz = kl[0] * inv[2] + kl[1] * inv[6] + kl[2] * inv[10];
                const float wlen = std::sqrt(wx * wx + wy * wy + wz * wz);
                if (wlen > 1e-5f) { wx /= wlen; wy /= wlen; wz /= wlen; }
                sun_world = {wx, wy, wz, kl[3]};
                sun_view = {kl[0] * sx, kl[1] * sy, kl[2] * sz, std::clamp(wy, 0.f, 1.f)};
                const auto& sr = depth_image->second.sun_radiance;
                radiance = {sr[0], sr[1], sr[2], kl[3]};
            }
            const float near_z = std::abs(m[10]) > 1e-6f ? std::abs(m[14] / m[10]) : 0.1f;
            float far_z = std::abs(m[10] - m[11]) > 1e-6f ? std::abs(m[14] / (m[10] - m[11])) : 1600.f;
            if (!(near_z > 0.f) || !(far_z > near_z) || !std::isfinite(near_z) || !std::isfinite(far_z))
                far_z = 1600.f;
            float sky_far_depth = far_z;
            if (stage_lighting.valid && stage_lighting.fog_valid && std::isfinite(stage_lighting.fog_end) && stage_lighting.fog_end > 400.f)
                sky_far_depth = (std::min)(far_z, (std::max)(stage_lighting.fog_end * 1.15f, 1600.f));
            else
                sky_far_depth = (std::min)(far_z, 3000.f);
            radiance[3] = sky_far_depth;
            std::array<float, 4> sun_up_range = frame_shadows.sun_up;
            sun_up_range[3] = 320.f;
            const std::array<float, 4> uniforms[]{
                depth_image->second.projection,
                focal,
                {sx, sy, sz, float(shaft_flags)},
                sun_world,
                sun_view,
                radiance,
                frame_mirror_rect,
                {inv[0], inv[4], inv[8],  inv[12]},
                {inv[1], inv[5], inv[9],  inv[13]},
                {inv[2], inv[6], inv[10], inv[14]},
                frame_shadows.sun_right,
                sun_up_range,
                frame_shadows.sun_forward,
                frame_shadows.sun_origins[0],
                frame_shadows.sun_origins[1],
                frame_shadows.sun_origins[2],
                frame_shadows.sun_origins[3],
                frame_shadows.sun_depth_ranges[0],
                frame_shadows.sun_depth_ranges[1],
                frame_shadows.sun_depth_ranges[2],
                frame_shadows.sun_depth_ranges[3],
                frame_shadows.player_origin,
                frame_shadows.player_depth_range};
            SDL_PushGPUFragmentUniformData(cmd, 0, uniforms, sizeof(uniforms));
        }
        else if (velocity)
        {
            struct { std::array<float, 16> transform; std::array<float, 4> clip; } constants{
                previous_clip, depth_image->second.projection};
            SDL_PushGPUFragmentUniformData(cmd, 0, &constants, sizeof(constants));
        }
        else if (tiles || filter == &camera_blur)
        {
            const std::array<float, 4> jitter_uv = (reconstructed && temporal && temporal->active())
                ? std::array<float, 4>{current_jitter[0] / float(temporal->render_width()),
                                       current_jitter[1] / float(temporal->render_height()), 0, 0}
                : std::array<float, 4>{};
            const float tick_rate = current_camera.tick_rate ? float(current_camera.tick_rate) : 60.f;
            const float blur_exposure = (tick_rate / 240.f) * interp_blur_scale;
            if (filter == &camera_blur)
            {
                struct CameraBlurSettings
                {
                    std::array<float, 4> dimensions;
                    std::array<float, 4> exposure;
                    std::array<float, 4> jitter_uv;
                    std::array<float, 4> xbox_projection;
                    std::array<float, 4> mirror_rect;
                    std::array<float, 4> camera_focal;
                    std::array<float, 4> radial_bounds;
                    std::array<std::array<float, 4>, 8> radial_hubs;
                    std::array<std::array<float, 4>, 8> radial_axes;
                    std::array<std::array<float, 4>, 8> radial_extents;
                    std::array<std::array<float, 4>, 8> radial_wheel_bounds;
                } cb{};
                const float subframe_dt = 1.0f / (std::max)(tick_rate * interp_blur_scale, 1.0f);
                cb.dimensions = {float(blur_vel_w), float(blur_vel_h), float(width), float(height)};
                cb.exposure = {blur_exposure, 32.f, temporal_fused_into_blur ? 1.f : 0.f, float(hdr_output)};
                cb.jitter_uv = {jitter_uv[0], jitter_uv[1], subframe_dt, 0.f};
                cb.xbox_projection = depth_image->second.projection;
                cb.mirror_rect = frame_mirror_rect;
                cb.radial_bounds = {1.f, 1.f, 0.f, 0.f};

                if (has_scene_velocity && current_camera.valid &&
                    current_camera.projection[0] != 0.f && current_camera.projection[5] != 0.f && current_camera.projection[11] != 0.f)
                {
                    const auto& m = current_camera.projection;
                    const float sx = std::copysign(1.f, m[0]);
                    const float sy = std::copysign(1.f, m[5]);
                    const float sz = std::copysign(1.f, m[11]);
                    const float focal_x = std::abs(m[0] / m[11]);
                    const float focal_y = std::abs(m[5] / m[11]);
                    const float focal_ox = m[8] / m[11] + vp_ndc_x;
                    const float focal_oy = m[9] / m[11] + vp_ndc_y;
                    cb.camera_focal = {focal_x, focal_y, focal_ox, focal_oy};

                    const float near_z = (std::abs(m[10]) > 1e-6f)
                        ? std::clamp(std::abs(m[14] / m[10]), 0.05f, 2.0f)
                        : 0.1f;
                    const float margin_x = 8.0f / (std::max)(float(width), 1.0f);
                    const float margin_y = 8.0f / (std::max)(float(height), 1.0f);
                    const float max_travel_uv_x = (32.f * (float(width) / (std::max)(float(blur_vel_w), 1.f))) / (std::max)(float(width), 1.f);
                    const float max_travel_uv_y = (32.f * (float(height) / (std::max)(float(blur_vel_h), 1.f))) / (std::max)(float(height), 1.f);

                    struct WheelCandidate
                    {
                        std::array<float, 3> pivot;
                        std::array<float, 3> axis;
                        float angle;
                        float radius;
                        float half_width;
                        uint32_t motion_layer;
                        std::array<float, 2> travel_uv;
                        std::array<float, 4> bounds;
                        float coverage;
                    };
                    std::vector<WheelCandidate> candidates;
                    candidates.reserve(24);

                    for (const auto& wh : frame_wheel_hubs)
                    {
                        if (!wh.active || wh.motion_layer < 32u)
                            continue;
                        float angle = wh.delta_spin / (std::max)(interp_blur_scale, 0.25f);
                        if (!std::isfinite(angle) || std::fabs(angle) < 0.0001f)
                            continue;

                        const auto& mv = wh.model_view;
                        const std::array<float, 3> c0{mv[0] * sx, mv[4] * sy, mv[8] * sz};
                        const std::array<float, 3> c1{mv[1] * sx, mv[5] * sy, mv[9] * sz};
                        const std::array<float, 3> c2{mv[2] * sx, mv[6] * sy, mv[10] * sz};
                        const std::array<float, 3> origin{mv[3] * sx, mv[7] * sy, mv[11] * sz};

                        const float c0_len = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
                        if (!(c0_len > 1e-5f) || !std::isfinite(c0_len))
                            continue;

                        // Handedness of local->canonical-camera transform determines the Rodrigues cross-product sign.
                        const float crx = c0[1] * c1[2] - c0[2] * c1[1];
                        const float cry = c0[2] * c1[0] - c0[0] * c1[2];
                        const float crz = c0[0] * c1[1] - c0[1] * c1[0];
                        const float det = crx * c2[0] + cry * c2[1] + crz * c2[2];
                        const float det_sign = det >= 0.f ? 1.f : -1.f;
                        std::array<float, 3> axis{
                            (c0[0] / c0_len) * det_sign,
                            (c0[1] / c0_len) * det_sign,
                            (c0[2] / c0_len) * det_sign};

                        if (angle < 0.f)
                        {
                            axis = {-axis[0], -axis[1], -axis[2]};
                            angle = -angle;
                        }

                        const float cx = wh.has_bounds ? 0.5f * (wh.local_min[0] + wh.local_max[0]) : 0.f;
                        const std::array<float, 3> pivot{
                            origin[0] + c0[0] * cx,
                            origin[1] + c0[1] * cx,
                            origin[2] + c0[2] * cx};

                        float radius = 0.f;
                        float half_width = 0.f;
                        if (wh.has_bounds)
                        {
                            const float cy = 0.5f * (wh.local_min[1] + wh.local_max[1]);
                            const float cz = 0.5f * (wh.local_min[2] + wh.local_max[2]);
                            const float ex = 0.5f * (wh.local_max[0] - wh.local_min[0]);
                            const float ey = 0.5f * (wh.local_max[1] - wh.local_min[1]);
                            const float ez = 0.5f * (wh.local_max[2] - wh.local_min[2]);
                            for (int face = 0; face < 6; ++face)
                            {
                                const float lx = cx + (face == 0 ? ex : face == 1 ? -ex : 0.f);
                                const float ly = cy + (face == 2 ? ey : face == 3 ? -ey : 0.f);
                                const float lz = cz + (face == 4 ? ez : face == 5 ? -ez : 0.f);
                                const float tx = (origin[0] + c0[0] * lx + c1[0] * ly + c2[0] * lz) - pivot[0];
                                const float ty = (origin[1] + c0[1] * lx + c1[1] * ly + c2[1] * lz) - pivot[1];
                                const float tz = (origin[2] + c0[2] * lx + c1[2] * ly + c2[2] * lz) - pivot[2];
                                const float along = tx * axis[0] + ty * axis[1] + tz * axis[2];
                                const float rx = tx - axis[0] * along;
                                const float ry = ty - axis[1] * along;
                                const float rz = tz - axis[2] * along;
                                radius = (std::max)(radius, std::sqrt(rx * rx + ry * ry + rz * rz));
                                half_width = (std::max)(half_width, std::fabs(along));
                            }
                        }
                        if (!(radius > 1e-3f) || !std::isfinite(radius))
                        {
                            radius = 0.32f;
                            half_width = 0.12f;
                        }

                        const float reach_world = radius * 1.10f + half_width;
                        if (pivot[2] + reach_world < near_z || pivot[2] > 35.0f)
                            continue;

                        std::array<float, 2> travel{0.f, 0.f};
                        if (wh.has_prev_uv)
                        {
                            const float cw = wh.curr_w_row[0] * cx + wh.curr_w_row[3];
                            const float pw = wh.prev_w_row[0] * cx + wh.prev_w_row[3];
                            if (cw > 1e-4f && pw > 1e-4f)
                            {
                                const float cu = (wh.curr_uv_row0[0] * cx + wh.curr_uv_row0[3]) / cw;
                                const float cv = (wh.curr_uv_row1[0] * cx + wh.curr_uv_row1[3]) / cw;
                                const float pu = (wh.prev_uv_row0[0] * cx + wh.prev_uv_row0[3]) / pw;
                                const float pv = (wh.prev_uv_row1[0] * cx + wh.prev_uv_row1[3]) / pw;
                                if (std::isfinite(pu - cu) && std::isfinite(pv - cv))
                                {
                                    travel = {pu - cu, pv - cv};
                                }
                            }
                        }

                        std::array<float, 4> wb{0.f, 0.f, 1.f, 1.f};
                        float coverage = FLT_MAX;
                        if (pivot[2] - reach_world > near_z)
                        {
                            const float ndc_x = pivot[0] * focal_x / pivot[2] + focal_ox;
                            const float ndc_y = pivot[1] * focal_y / pivot[2] + focal_oy;
                            const float reach = reach_world / (pivot[2] - reach_world);
                            const float pad_x = (std::min)(std::fabs(travel[0]) * blur_exposure, max_travel_uv_x);
                            const float pad_y = (std::min)(std::fabs(travel[1]) * blur_exposure, max_travel_uv_y);
                            const float extent_x = reach * (focal_x + std::fabs(ndc_x)) * 0.5f + margin_x + pad_x;
                            const float extent_y = reach * (focal_y + std::fabs(ndc_y)) * 0.5f + margin_y + pad_y;
                            const float uv_x = ndc_x * 0.5f + 0.5f;
                            const float uv_y = ndc_y * -0.5f + 0.5f;
                            wb = {uv_x - extent_x, uv_y - extent_y, uv_x + extent_x, uv_y + extent_y};
                            if (wb[0] > 1.f || wb[1] > 1.f || wb[2] < 0.f || wb[3] < 0.f)
                                continue;
                            coverage = reach;
                        }

                        candidates.push_back({pivot, axis, angle, radius, half_width, wh.motion_layer, travel, wb, coverage});
                    }

                    constexpr size_t k_max_hubs = 8;
                    if (candidates.size() > k_max_hubs)
                    {
                        std::partial_sort(candidates.begin(), candidates.begin() + k_max_hubs, candidates.end(),
                            [](const WheelCandidate& a, const WheelCandidate& b) { return a.coverage > b.coverage; });
                        candidates.resize(k_max_hubs);
                    }

                    std::array<float, 4> bounds{1.f, 1.f, 0.f, 0.f};
                    for (size_t i = 0; i < candidates.size(); ++i)
                    {
                        const auto& c = candidates[i];
                        cb.radial_hubs[i] = {c.pivot[0], c.pivot[1], c.pivot[2], c.angle};
                        cb.radial_axes[i] = {c.axis[0], c.axis[1], c.axis[2], float(c.motion_layer)};
                        cb.radial_extents[i] = {-c.radius, c.half_width, c.travel_uv[0], c.travel_uv[1]};
                        cb.radial_wheel_bounds[i] = c.bounds;
                        bounds[0] = (std::min)(bounds[0], c.bounds[0]);
                        bounds[1] = (std::min)(bounds[1], c.bounds[1]);
                        bounds[2] = (std::max)(bounds[2], c.bounds[2]);
                        bounds[3] = (std::max)(bounds[3], c.bounds[3]);
                    }
                    cb.radial_bounds = bounds;
                    cb.jitter_uv[3] = float(candidates.size());
                }
                SDL_PushGPUFragmentUniformData(cmd, 0, &cb, sizeof(cb));
            }
            else
            {
                const std::array<float, 4> settings[]{
                    {float(blur_vel_w), float(blur_vel_h), float(width), float(height)},
                    {blur_exposure, 32.f, 0.f, float(hdr_output)}, jitter_uv, depth_image->second.projection};
                SDL_PushGPUFragmentUniformData(cmd, 0, settings, sizeof(settings));
            }
        }
        else if (filter == &adapt)
        {
            const std::array<float, 4> adapt_constants[]{
                params,
                {exposure_target_key, 0.f, 0.f, 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, adapt_constants, sizeof(adapt_constants));
        }
        else if (filter == &tonemap)
        {
            const std::array<float, 4> grade_constants[]{
                params,
                {use_exposure ? 1.f : 0.f, use_bloom ? 1.f : 0.f, dark_stage_weight, fuse_tonemap_cas_linear ? 1.f : 0.f}};
            SDL_PushGPUFragmentUniformData(cmd, 0, grade_constants, sizeof(grade_constants));
        }
        else SDL_PushGPUFragmentUniformData(cmd, 0, params.data(), sizeof(params));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
        mark_pass(name);
        if (baseline_pass)
        {
            const auto pixels = read_target(filter->output, w, h, false, 4);
            unsigned visible = 0;
            for (size_t i = 0; i < pixels.size(); i += 4)
            {
                std::array<float, 4> sample;
                std::memcpy(sample.data(), pixels.data() + i, sizeof(sample));
                if (sample[3] == 1 && (std::max)({sample[0], sample[1], sample[2]}) > .01f) ++visible;
            }
            if (visible >= 16)
            {
                visible_reflection.verified = true;
                log << "Visible race cubemap baseline survived scene depth at " << visible << " pixels before the HUD.\n" << std::flush;
            }
        }
        if (filter == &shafts_trace && check_geometry && !shafts_trace.verified)
        {
            const auto samples = read_target(filter->output, w, h, false, 2);
            unsigned blocked = 0, open = 0;
            // RGBA16F: G records the fraction of samples occluded on each view ray.
            for (size_t i = 0; i < samples.size(); i += 2)
            {
                const unsigned fraction = samples[i] >> 16;
                if (fraction > 0x3c00) throw std::runtime_error("Invalid sun shaft occlusion fraction");
                if (fraction) ++blocked;
                else if (samples[i] & 0xffff) ++open;
            }
            if (blocked >= 16 && open >= 16)
            {
                shafts_trace.verified = true;
                log << "Course depth occluded sun shafts on " << blocked << " rays and left "
                    << open << " illuminated rays open.\n" << std::flush;
            }
        }
        if (first_camera_blur)
            log << "Applied race camera motion blur before HUD composition.\n" << std::flush;
        if (filter == &adapt && check_mirror && camera_cut && previous_camera.valid &&
            previous_camera.mode != current_camera.mode)
        {
            const auto read_scalar = [&](SDL_GPUTexture* texture) {
                const auto words = read_target(texture, 1, 1);
                float value;
                std::memcpy(&value, words.data(), sizeof(value));
                return value;
            };
            const float luminance = read_scalar(percentile.output);
            const float exposure = read_scalar(adapt.output);
            const float target_exposure = std::clamp(exposure_target_key / std::exp2(luminance), exposure_min, exposure_max);
            if (!std::isfinite(exposure) || !std::isfinite(luminance) || std::abs(exposure - target_exposure) > .0001f)
                throw std::runtime_error("Race camera cut retained the previous shot's exposure");
            log << "Exposure reset on camera switch " << previous_camera.mode << " -> " << current_camera.mode
                << ": measured " << exposure << ", target " << target_exposure << ".\n" << std::flush;
        }
        if (filter == &camera_velocity)
        {
            const auto words = read_target(filter->output, w, h, false, 4);
            using namespace DirectX;
            const XMFLOAT4X4 view(current_camera.view.data()), proj(current_camera.projection.data());
            const XMFLOAT4X4 old_view(previous_camera.view.data()), old_proj(previous_camera.projection.data());
            const auto eye_to_world = XMMatrixInverse(nullptr, XMLoadFloat4x4(&view));
            const auto& projection = depth_image->second.projection;
            unsigned moving = 0;
            float peak = 0, max_error = 0;
            for (size_t i = 0; i < words.size(); i += 4)
            {
                float v[4];
                std::memcpy(v, &words[i], sizeof(v));
                if (!v[3]) continue;
                if (v[3] != 1 || !std::isfinite(v[0]) || !std::isfinite(v[1]) || !(v[2] > 0))
                    throw std::runtime_error("Invalid Xbox camera motion vector");
                // Unproject the sampled point, then project it through the preceding
                // view and projection separately to check the GPU transform convention.
                const auto pixel = i/4;
                float distance;
                std::memcpy(&distance, &reference_depth.at(pixel), sizeof(distance));
                const float eye_z = std::copysign(distance, projection[1]);
                const float current_w = eye_z * projection[1] + projection[3];
                const float u = (float(pixel % w) + .5f) / w, t = (float(pixel / w) + .5f) / h;
                const auto eye = XMVectorSet(((2*u-1)*current_w - eye_z*proj._31 - proj._41)/proj._11,
                                             ((1-2*t)*current_w - eye_z*proj._32 - proj._42)/proj._22, eye_z, 1);
                auto point = XMVector4Transform(eye, eye_to_world);
                point = XMVector4Transform(point, XMLoadFloat4x4(&old_view));
                point = XMVector4Transform(point, XMLoadFloat4x4(&old_proj));
                const float old_w = XMVectorGetW(point);
                if (!(old_w > 0) || std::abs(v[2] - old_w) > .002f * old_w)
                    throw std::runtime_error("Camera motion previous W disagrees with world projection");
                const float previous_u = .5f + .5f*XMVectorGetX(point)/old_w;
                const float previous_v = .5f - .5f*XMVectorGetY(point)/old_w;
                const float error = std::hypot((u - previous_u - v[0])*current_camera.width,
                                               (t - previous_v - v[1])*current_camera.height);
                if (!std::isfinite(error) || error > .1f)
                    throw std::runtime_error("Camera motion GPU vector differs from original camera projection");
                max_error = (std::max)(max_error, error);
                const float pixels = std::hypot(v[0] * current_camera.width, v[1] * current_camera.height);
                if (pixels >= .1f) ++moving;
                peak = (std::max)(peak, pixels);
            }
            if (moving >= 32)
            {
                filter->verified = true;
                log << "Original race camera motion: " << moving << '/' << w*h << " samples moved at least 0.1 pixel, peak "
                    << peak << " pixels, maximum reprojection error " << max_error << " pixels.\n" << std::flush;
            }
        }
        if (filter == &scene_depth)
        {
            // Exclude both possible clear values. A sloped or curved visible surface
            // produces varying depths even when the race is stationary.
            float nearest = INFINITY, farthest = 0;
            unsigned covered = 0;
            reference_depth = read_target(filter->output, w, h);
            for (uint32_t bits : reference_depth)
            {
                float z;
                std::memcpy(&z, &bits, sizeof(z));
                if (!std::isfinite(z) || z < 0) throw std::runtime_error("Invalid sampled Xbox scene depth");
                if (z == 0) continue;
                nearest = (std::min)(nearest, z);
                farthest = (std::max)(farthest, z);
                ++covered;
            }
            if (!filter->verified && covered >= 16 && nearest < farthest)
            {
                filter->verified = true;
                log << "Sampled original race scene depth before composition: " << covered << '/' << w * h
                    << " interior samples, eye-space distance " << nearest << " to " << farthest << ".\n" << std::flush;
            }
        }
        const bool check_output = filter == &ao_apply && parked ? check_parked && !verified_parked_ao :
            !filter->verified && (check_geometry || (filter == &contact_apply && check_parked));
        if (!intermediate && filter != &bloom_extract && filter != &bloom_filter && check_output &&
            (filter != &ssgi_apply || race_depth))
        {
            const auto before = read_target(filter == &temporal_output ? (pre_dlss_scaled ? source : alpha_source) : scene, width, height, true);
            const auto after = read_target(pass_output, width, height, format == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
            if (filter == &temporal_output)
            {
                size_t changed = 0, colored = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    if ((before[i] ^ after[i]) & 0xff000000)
                        throw std::runtime_error("Temporal reconstruction changed Xbox composition alpha");
                    changed += before[i] != after[i];
                    colored += (after[i] & 0xffffff) != (after.front() & 0xffffff);
                }
                if (changed >= 16 && colored >= 16)
                {
                    log << "Temporal reconstruction changed " << changed << " scene pixels before HUD composition.\n" << std::flush;
                    filter->verified = true;
                }
            }
            else if (filter == &ssgi_apply || filter == &headlights_apply)
            {
                size_t brighter = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    int largest = 0;
                    for (unsigned shift : {0, 8, 16})
                    {
                        const int gain = int((after[i] >> shift) & 255) - int((before[i] >> shift) & 255);
                        if (gain < -1) throw std::runtime_error("Additive lighting darkened the scene");
                        largest = (std::max)(largest, gain);
                    }
                    brighter += largest > 2;
                }
                if (brighter >= 16)
                {
                    filter->verified = true;
                    log << (filter == &headlights_apply ? "Race multi-car headlights brightened "
                          : "Race indirect lighting brightened ") << brighter << " RGB pixels.\n" << std::flush;
                }
            }
            else if (filter == &shafts_apply)
            {
                size_t changed = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    for (unsigned shift : {0, 8, 16})
                    {
                        if (std::abs(int((after[i] >> shift) & 255) - int((before[i] >> shift) & 255)) > 2)
                        {
                            ++changed;
                            break;
                        }
                    }
                }
                if (changed >= 16)
                {
                    filter->verified = true;
                    log << "Race volumetric atmosphere updated " << changed << " RGB pixels.\n" << std::flush;
                }
            }
            else if (filter == &camera_blur || filter == &ssr_apply)
            {
                size_t changed = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    for (unsigned shift : {0, 8, 16})
                    {
                        if (std::abs(int((before[i] >> shift) & 255) - int((after[i] >> shift) & 255)) <= 2) continue;
                        ++changed;
                        break;
                    }
                }
                if (changed >= 16)
                {
                    log << (filter == &ssr_apply ? "Race screen-space reflections changed " : "Race camera blur changed ") << changed << " RGB pixels before HUD composition.\n" << std::flush;
                    filter->verified = true;
                }
            }
            else if (filter == &ao_apply || filter == &contact_apply)
            {
                size_t darkened = 0;
                for (size_t i = 0; i < before.size(); ++i)
                {
                    int difference = 0;
                    for (unsigned shift : {0, 8, 16})
                    {
                        const int delta = int((before[i] >> shift) & 255) - int((after[i] >> shift) & 255);
                        if (delta < -1) throw std::runtime_error("Scene visibility pass increased luminance");
                        difference = (std::max)(difference, delta);
                    }
                    darkened += difference > 2;
                }
                if (darkened >= 16)
                {
                    const char* scene_name = !parked ? "Race" : showroom_ao_probe ? "Showroom" : "My Garage";
                    if (filter == &contact_apply)
                    {
                        log << scene_name << " directional contact shadows darkened " << darkened << " RGB pixels.\n" << std::flush;
                        filter->verified = true;
                    }
                    else
                    {
                        log << scene_name << " ambient occlusion darkened " << darkened << " RGB pixels before HUD composition.\n" << std::flush;
                        if (parked) verified_parked_ao = true;
                        else filter->verified = true;
                    }
                }
            }
            else if (before != after)
            {
                log << "Xbox scene " << name << " changed the GPU readback.\n" << std::flush;
                filter->verified = true;
            }
        }
        if (filter == &ssgi_apply) pre_ao_scene = nullptr;
        if (!intermediate) input = pass_output;
    }
    if (do_gpu_prof)
    {
        ++gpu_prof_frames;
        if (gpu_prof_frames == 40)
        {
            double total_ms = 0.0;
            std::vector<std::pair<std::string, double>> rows;
            for (const auto& [k, ns] : gpu_prof_ns)
            {
                const double ms = double(ns) / (30.0 * 1e6);
                total_ms += ms;
                rows.emplace_back(k, ms);
            }
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            log << "=== GPU PASS PROFILE (" << width << "x" << height << ", avg over 30 race frames, total "
                << total_ms << " ms) ===\n";
            for (const auto& [k, ms] : rows)
                log << "  GPU_PASS " << k << ": " << ms << " ms\n";
            if (course_shadow_cache.valid)
            {
                log << "  COURSE_SHADOW_CACHE course=" << course_shadow_cache.course_id
                    << " opaque_chunks=" << course_shadow_cache.opaque_chunks.size()
                    << " alpha_chunks=" << course_shadow_cache.alpha_chunks.size()
                    << " baked_mats=" << course_shadow_cache.baked_materials.size()
                    << " dynamic_casters=" << shadow_casters.size() << "\n";
            }
            log << "=== END GPU PASS PROFILE ===\n" << std::flush;
        }
    }
    if (do_fg && !interp.photo_active)
    {
        prepare_frame_generation(input, depth_image->second.texture, width, height,
                                 has_scene_velocity, frame_mirror_rect, reconstructed, camera_cut);
    }
    if (interp.photo_active && photo_mode)
    {
        const auto ps = photo_mode->render_state();
        if (ps.needs_grade())
        {
            input = apply_photo_grade(input, width, height);
            interp.photo_grade_applied = true;
        }
    }
    filtered_scene_source = source;
    filtered_scene_output = input;
    filtered_scene_revision = source_rev;
    filtered_scene_frame = guest_frame;
    filtered_scene_width = orig_w;
    filtered_scene_height = orig_h;
    filtered_scene_dof = modern_dof_applied;
    filtered_scene_dof_near = active_dof.near_focus;
    filtered_scene_dof_far = active_dof.far_focus;
    filtered_scene_dof_near_scale = active_dof.near_scale;
    filtered_scene_dof_radius_scale = active_dof.radius_scale;
    return input;
}

SDL_GPUTexture* XboxGraphics::apply_photo_grade(SDL_GPUTexture* input, unsigned width, unsigned height)
{
    if (!input || !width || !height || !photo_mode)
    {
        return input;
    }
    const auto ps = photo_mode->render_state();
    if (!screen_sampler)
    {
        SDL_GPUSamplerCreateInfo s{};
        s.min_filter = SDL_GPU_FILTER_LINEAR;
        s.mag_filter = SDL_GPU_FILTER_LINEAR;
        s.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        s.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        s.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        s.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        screen_sampler = SDL_CreateGPUSampler(device, &s);
    }
    if (!photo_grade.pipeline)
    {
        auto vs = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto fs = load_shader(device, "photo_grade", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
        SDL_GPUColorTargetDescription color{};
        color.format = rgba_target_format;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs.get();
        info.fragment_shader = fs.get();
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.target_info.color_target_descriptions = &color;
        info.target_info.num_color_targets = 1;
        photo_grade.pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (!photo_grade.pipeline)
        {
            throw std::runtime_error(SDL_GetError());
        }
    }
    if (!photo_grade.output || photo_grade.width != width || photo_grade.height != height)
    {
        if (photo_grade.output)
        {
            SDL_ReleaseGPUTexture(device, photo_grade.output);
            photo_grade.output = nullptr;
        }
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = rgba_target_format;
        desc.width = width;
        desc.height = height;
        desc.layer_count_or_depth = 1;
        desc.num_levels = 1;
        desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        photo_grade.output = SDL_CreateGPUTexture(device, &desc);
        if (!photo_grade.output)
        {
            throw std::runtime_error(SDL_GetError());
        }
        photo_grade.width = width;
        photo_grade.height = height;
    }

    struct PhotoGradeUniforms
    {
        std::array<float, 4> params0;
        std::array<float, 4> params1;
        std::array<float, 4> params2;
    };
    const float cam_asp = camera_aspect();
    const float scene_aspect = (cam_asp > 0.1f) ? cam_asp : (float(width) / float((std::max)(height, 1u)));
    PhotoGradeUniforms uniforms{};
    uniforms.params0 = {std::pow(2.0f, ps.exposure_ev), ps.contrast, ps.saturation, ps.temperature};
    uniforms.params1 = {ps.vignette, ps.grain, float(int(ps.preset)), 1.37f};
    uniforms.params2 = {ps.letterbox_aspect(), scene_aspect, hdr_output ? 1.0f : 0.0f,
                        hdr_output ? (std::max)(paper_white_nits / 80.0f, 1.0f) : 1.0f};

    auto* cmd = draw_commands();
    SDL_GPUColorTargetInfo target{};
    target.texture = photo_grade.output;
    target.load_op = SDL_GPU_LOADOP_DONT_CARE;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
    if (!pass)
    {
        throw std::runtime_error(SDL_GetError());
    }
    SDL_GPUViewport viewport{0.f, 0.f, float(width), float(height), 0.f, 1.f};
    SDL_Rect scissor{0, 0, int(width), int(height)};
    SDL_SetGPUViewport(pass, &viewport);
    SDL_SetGPUScissor(pass, &scissor);
    SDL_BindGPUGraphicsPipeline(pass, photo_grade.pipeline);
    SDL_GPUTextureSamplerBinding binding{input, screen_sampler};
    SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, &uniforms, sizeof(uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return photo_grade.output;
}

void XboxGraphics::prepare_frame_generation(SDL_GPUTexture* hudless_input, SDL_GPUTexture* depth_tex,
    unsigned width, unsigned height, bool has_scene_velocity,
    const std::array<float, 4>& mirror_rect, bool reused_temporal, bool camera_cut)
{
    if (!sgt::host::frame_generation::active() || !hudless_input || !depth_tex || !width || !height)
    {
        return;
    }

    // 1. Snapshot HUD-less 3D scene before any HUD or 2D passes overwrite/compose onto it.
    if (!fg_hudless_scene || fg_hudless_w != width || fg_hudless_h != height)
    {
        if (fg_hudless_scene)
        {
            fg_retired_scenes.push_back(fg_hudless_scene);
            fg_hudless_scene = nullptr;
        }
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = rgba_target_format;
        desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        desc.width = fg_hudless_w = width;
        desc.height = fg_hudless_h = height;
        desc.layer_count_or_depth = desc.num_levels = 1;
        fg_hudless_scene = SDL_CreateGPUTexture(device, &desc);
        if (!fg_hudless_scene) throw std::runtime_error(SDL_GetError());
    }
    auto* cmd = draw_commands();
    auto* copy_pass = SDL_BeginGPUCopyPass(cmd);
    if (!copy_pass) throw std::runtime_error(SDL_GetError());
    SDL_GPUTextureLocation src_loc{};
    src_loc.texture = hudless_input;
    SDL_GPUTextureLocation dst_loc{};
    dst_loc.texture = fg_hudless_scene;
    SDL_CopyGPUTextureToTexture(copy_pass, &src_loc, &dst_loc, width, height, 1, false);
    SDL_EndGPUCopyPass(copy_pass);

    // 2. Obtain R32_FLOAT depth and R16G16_FLOAT motion (FFX pixel units: prev - curr, +Y down).
    SDL_GPUTexture* fg_depth_tex = nullptr;
    SDL_GPUTexture* fg_motion_tex = nullptr;
    int prep_w = int(width);
    int prep_h = int(height);
    float jit_x = 0.f;
    float jit_y = 0.f;

    if (reused_temporal && temporal && temporal->active() && temporal_textures[1] && temporal_textures[2])
    {
        fg_depth_tex = temporal_textures[1];
        fg_motion_tex = temporal_textures[2];
        prep_w = temporal->render_width();
        prep_h = temporal->render_height();
        if (jitter_frame == guest_frame)
        {
            jit_x = current_jitter[0];
            jit_y = current_jitter[1];
        }
    }
    else
    {
        if (!fg_prepare_pipeline)
        {
            const auto vertex = load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
            const auto fragment = load_shader(device, "xbox_fg_prepare", SDL_GPU_SHADERSTAGE_FRAGMENT, 2, 1);
            SDL_GPUColorTargetDescription targets[2]{};
            targets[0].format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            targets[1].format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
            SDL_GPUGraphicsPipelineCreateInfo info{};
            info.vertex_shader = vertex.get();
            info.fragment_shader = fragment.get();
            info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
            info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
            info.target_info.color_target_descriptions = targets;
            info.target_info.num_color_targets = 2;
            fg_prepare_pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
            if (!fg_prepare_pipeline) throw std::runtime_error(SDL_GetError());
        }
        if (!fg_depth || !fg_motion || fg_prepare_w != width || fg_prepare_h != height)
        {
            if (fg_depth) SDL_ReleaseGPUTexture(device, fg_depth);
            if (fg_motion) SDL_ReleaseGPUTexture(device, fg_motion);
            fg_depth = nullptr;
            fg_motion = nullptr;
            SDL_GPUTextureCreateInfo ddesc{};
            ddesc.type = SDL_GPU_TEXTURETYPE_2D;
            ddesc.format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
            ddesc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
            ddesc.width = width;
            ddesc.height = height;
            ddesc.layer_count_or_depth = ddesc.num_levels = 1;
            fg_depth = SDL_CreateGPUTexture(device, &ddesc);
            if (!fg_depth) throw std::runtime_error(SDL_GetError());

            SDL_GPUTextureCreateInfo mdesc = ddesc;
            mdesc.format = SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
            fg_motion = SDL_CreateGPUTexture(device, &mdesc);
            if (!fg_motion) throw std::runtime_error(SDL_GetError());
            fg_prepare_w = width;
            fg_prepare_h = height;
        }
        static constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        struct FgPrepareUniforms
        {
            std::array<float, 16> previous_clip;
            std::array<float, 4> dimensions;
            std::array<float, 4> mirror_rect;
        } constants{
            camera_continuous ? previous_clip : identity,
            {float(width), float(height), 0.f, has_scene_velocity ? 1.f : 0.f},
            mirror_rect};
        SDL_GPUColorTargetInfo targets[2]{};
        targets[0].texture = fg_depth;
        targets[0].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[0].store_op = SDL_GPU_STOREOP_STORE;
        targets[1].texture = fg_motion;
        targets[1].load_op = SDL_GPU_LOADOP_DONT_CARE;
        targets[1].store_op = SDL_GPU_STOREOP_STORE;
        auto* pass = SDL_BeginGPURenderPass(cmd, targets, 2, nullptr);
        if (!pass) throw std::runtime_error(SDL_GetError());
        const SDL_GPUTextureSamplerBinding bindings[]{
            {depth_tex, point_sampler()},
            {has_scene_velocity ? scene_velocity : depth_tex, point_sampler()}};
        SDL_BindGPUGraphicsPipeline(pass, fg_prepare_pipeline);
        SDL_BindGPUFragmentSamplers(pass, 0, bindings, 2);
        SDL_PushGPUFragmentUniformData(cmd, 0, &constants, sizeof(constants));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
        fg_depth_tex = fg_depth;
        fg_motion_tex = fg_motion;
    }

    // 3. Populate camera basis, near/far, FOV and timing, then dispatch FFX Prepare.
    const auto& m = current_camera.projection;
    const float fov = 2.f * std::atan(std::abs(m[11] / m[5]));
    float near_z = std::abs(m[10]) > 1e-6f ? std::abs(m[14] / m[10]) : 0.1f;
    float far_z = std::abs(m[10] - m[11]) > 1e-6f ? std::abs(m[14] / (m[10] - m[11])) : 1000.f;
    if (!(near_z > 0.f) || !(far_z > near_z) || !std::isfinite(near_z) || !std::isfinite(far_z))
    {
        near_z = 0.1f;
        far_z = 1000.f;
    }

    const auto axis = [](const RaceCamera& cam, unsigned col) -> std::array<float, 3>
    {
        const float diag = cam.projection[col == 0 ? 0 : col == 1 ? 5 : 11];
        const float sign = std::copysign(1.f, diag);
        return {cam.view[col] * sign, cam.view[col + 4] * sign, cam.view[col + 8] * sign};
    };
    const auto right = axis(current_camera, 0);
    const auto up = axis(current_camera, 1);
    const auto forward = axis(current_camera, 2);

    const Uint64 now_ns = SDL_GetTicksNS();
    const float delta_ms = fg_last_prepare_ns ? float(double(now_ns - fg_last_prepare_ns) / 1e6) : 16.6667f;
    const bool reset = camera_cut || !camera_continuous || !fg_last_prepare_ns || delta_ms > 250.f;
    fg_last_prepare_ns = now_ns;

    sgt::host::FrameGenPrepareParams fg_params{};
    fg_params.render_width = prep_w;
    fg_params.render_height = prep_h;
    fg_params.jitter_x = jit_x;
    fg_params.jitter_y = jit_y;
    fg_params.delta_ms = delta_ms;
    fg_params.near_plane = near_z;
    fg_params.far_plane = far_z;
    fg_params.fov_vertical = fov;
    fg_params.camera_position[0] = current_inv_view[12];
    fg_params.camera_position[1] = current_inv_view[13];
    fg_params.camera_position[2] = current_inv_view[14];
    fg_params.camera_right[0] = right[0];
    fg_params.camera_right[1] = right[1];
    fg_params.camera_right[2] = right[2];
    fg_params.camera_up[0] = up[0];
    fg_params.camera_up[1] = up[1];
    fg_params.camera_up[2] = up[2];
    fg_params.camera_forward[0] = forward[0];
    fg_params.camera_forward[1] = forward[1];
    fg_params.camera_forward[2] = forward[2];
    fg_params.reversed_depth = display_reversed_depth();
    fg_params.reset = reset;

    fg_prepared_frame = sgt::host::frame_generation::prepare(cmd, fg_depth_tex, fg_motion_tex, fg_params);
}

