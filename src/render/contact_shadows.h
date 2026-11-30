#pragma once
#include "app/graphics_settings.h"

namespace sgt::host
{
void render_contact_shadows(SDL_GPUCommandBuffer*, SDL_GPUComputePipeline*, SDL_GPUTexture* depth,
                            SDL_GPUSampler*, SDL_GPUTexture* visibility, float light_projection[4],
                            int width, int height, const OcclusionSettings&, bool reversed_depth = false);
}
