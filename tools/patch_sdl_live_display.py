"""Allow the existing SDL GPU renderer to change SDR/scRGB output in place."""

import sys
from pathlib import Path

root = Path(sys.argv[1])
marker = "// SGT live display v1"


def edit(relative, changes):
    path = root / relative
    text = path.read_text()
    if marker in text:
        return
    for old, new in changes:
        if text.count(old) != 1:
            raise RuntimeError(f"Unexpected live display anchor in {relative}: {old[:70]}")
        text = text.replace(old, new, 1)
    path.write_text(marker + "\n" + text)


edit("src/render/gpu/SDL_render_gpu.c", [
    ("    if (renderer->output_colorspace == SDL_COLORSPACE_SRGB_LINEAR) {",
     "    if (renderer->output_colorspace == SDL_COLORSPACE_SRGB_LINEAR && texture->access != SDL_TEXTUREACCESS_TARGET) {"),
    ("""            // The sampler will convert from sRGB to linear on load if working in linear colorspace
            constants->input_type = INPUTTYPE_UNSPECIFIED;""",
     """            // Textures can outlive an output colorspace change. Match the actual sampler.
            GPU_TextureData *gpu_texture = (GPU_TextureData *)texture->internal;
            bool linear_sample = gpu_texture->format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB ||
                                 gpu_texture->format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
            constants->input_type = linear_sample == (constants->scRGB_output != 0)
                                        ? INPUTTYPE_UNSPECIFIED
                                        : linear_sample ? INPUTTYPE_SCRGB : INPUTTYPE_SRGB;"""),
    ("static bool GPU_CreateRenderer(SDL_Renderer *renderer, SDL_Window *window, SDL_PropertiesID create_props)",
     """bool SDL_SGT_GPUSetOutputColorspace(SDL_Renderer *renderer, SDL_Colorspace colorspace)
{
    GPU_RenderData *data = (GPU_RenderData *)renderer->internal;
    SDL_GPUSwapchainComposition composition = colorspace == SDL_COLORSPACE_SRGB_LINEAR
        ? SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR : SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
    if (!SDL_WindowSupportsGPUSwapchainComposition(data->device, renderer->window, composition))
        return SDL_SetError("Requested display colorspace is unavailable");
    if (!SDL_SubmitGPUCommandBuffer(data->state.command_buffer)) return false;
    data->state.command_buffer = SDL_AcquireGPUCommandBuffer(data->device);
    if (!data->state.command_buffer || !SDL_WaitForGPUIdle(data->device)) return false;
    SDL_GPUTextureCreateInfo info;
    SDL_zero(info);
    info.width = data->backbuffer.width;
    info.height = data->backbuffer.height;
    info.format = colorspace == SDL_COLORSPACE_SRGB_LINEAR
        ? SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT : SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    info.layer_count_or_depth = info.num_levels = 1;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    SDL_GPUTexture *replacement = SDL_CreateGPUTexture(data->device, &info);
    if (!replacement) return false;
    if (!SDL_SetGPUSwapchainParameters(data->device, renderer->window, composition, data->swapchain.present_mode)) {
        SDL_ReleaseGPUTexture(data->device, replacement);
        return false;
    }
    SDL_ReleaseGPUTexture(data->device, data->backbuffer.texture);
    data->backbuffer.texture = replacement;
    data->backbuffer.format = info.format;
    data->swapchain.composition = composition;
    data->state.color_attachment.texture = replacement;
    return true;
}

static bool GPU_CreateRenderer(SDL_Renderer *renderer, SDL_Window *window, SDL_PropertiesID create_props)"""),
])

edit("src/render/SDL_render.c", [
    ("static void UpdateLogicalPresentation(SDL_Renderer *renderer);",
     """#ifdef SDL_VIDEO_RENDER_GPU
extern bool SDL_SGT_GPUSetOutputColorspace(SDL_Renderer *, SDL_Colorspace);
__declspec(dllexport) bool SDLCALL SDL_SGT_SetOutputColorspace_v1(SDL_Renderer *renderer, SDL_Colorspace colorspace)
{
    if (!renderer || !renderer->window || SDL_strcmp(renderer->name, "gpu") != 0 || renderer->target)
        return SDL_SetError("Live display change requires the GPU window target");
    if (colorspace != SDL_COLORSPACE_SRGB && colorspace != SDL_COLORSPACE_SRGB_LINEAR)
        return SDL_SetError("Unsupported live output colorspace");
    if (renderer->output_colorspace == colorspace) return true;
    if (!SDL_FlushRenderer(renderer) || !SDL_SGT_GPUSetOutputColorspace(renderer, colorspace)) return false;
    renderer->output_colorspace = colorspace;
    SDL_SetNumberProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, colorspace);
    UpdateHDRProperties(renderer);
    return true;
}
#endif

static void UpdateLogicalPresentation(SDL_Renderer *renderer);"""),
])
print("SDL live SDR/scRGB output switching applied")
