#pragma once
#include <SDL3/SDL.h>
#include <cstdint>

namespace sgt::host
{

struct FrameGenPrepareParams
{
    int render_width = 0;
    int render_height = 0;
    float jitter_x = 0.f;
    float jitter_y = 0.f;
    float delta_ms = 16.6667f;
    float near_plane = 0.25f;
    float far_plane = 1000.f;
    float fov_vertical = 0.8f;
    float camera_position[3] = {0.f, 0.f, 0.f};
    float camera_up[3] = {0.f, 1.f, 0.f};
    float camera_right[3] = {1.f, 0.f, 0.f};
    float camera_forward[3] = {0.f, 0.f, 1.f};
    bool reversed_depth = false;
    bool reset = false;
};

namespace frame_generation
{

// Load amd_fidelityfx_dx12.dll and install SDL3 D3D12 swapchain hooks before renderer creation.
bool install_hooks();

// Remove SDL3 D3D12 swapchain hooks and release resources after renderer destruction.
void uninstall_hooks();

// True when the FSR 3.1 frame-generation swapchain is active on the current renderer.
bool active();

// Query current swapchain dimensions and HDR state (returns false if inactive).
bool swapchain_info(int& width, int& height, bool& hdr);

// Dispatch FFX frame-generation prepare pass on the given SDL GPU command buffer.
// depth must be R32_FLOAT and motion must be R16G16_FLOAT in FFX pixel units (prev - curr, +Y down).
bool prepare(SDL_GPUCommandBuffer* command, SDL_GPUTexture* depth, SDL_GPUTexture* motion, const FrameGenPrepareParams& params);

// Configure frame generation for the upcoming SDL_RenderPresent on the main thread.
// When enable is false or hudless is null, disables interpolation for this present (e.g. 2D menus/movies).
void end_frame(SDL_GPUTexture* hudless, const SDL_Rect& generation_rect, bool enable, float max_luminance_nits);

// Total interpolated frames produced so far (atomic, safe from any thread).
std::uint64_t generated_frames();

} // namespace frame_generation

} // namespace sgt::host
