"""Expose Vulkan compute commands with SDL-owned resources and fence tracking."""

import sys
from pathlib import Path

path = Path(sys.argv[1]) / "src/gpu/vulkan/SDL_gpu_vulkan.c"
source = path.read_text()
marker = "// SGT Vulkan native compute bridge v1"
if marker not in source:
    source = source.replace(
        "    VULKAN_TEXTURE_USAGE_MODE_SAMPLER,",
        "    VULKAN_TEXTURE_USAGE_MODE_SAMPLER,\n    VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER,",
        1,
    )
    for direction, stages, layout in (("source", "src", "old"), ("destination", "dst", "new")):
        anchor = f"    }} else if ({direction}UsageMode == VULKAN_TEXTURE_USAGE_MODE_GRAPHICS_STORAGE_READ) {{"
        replacement = (
            f"""    }} else if ({direction}UsageMode == VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER) {{
        {stages}Stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        memoryBarrier.{stages}AccessMask = VK_ACCESS_SHADER_READ_BIT;
        memoryBarrier.{layout}Layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
"""
            + anchor
        )
        assert source.count(anchor) == 1
        source = source.replace(anchor, replacement, 1)
    anchor = "// Resource Disposal"
    bridge = r"""// SGT Vulkan native compute bridge v1. A dedicated command buffer is required.
typedef bool (SDLCALL *SGTNativeComputeCallback)(void *, void *, void **, Uint32, void *);
__declspec(dllexport) bool SDLCALL SDL_SGT_GetVulkanDevice_v1(SDL_GPUDevice *device, void **native)
{
    if (!device || !native || SDL_strcmp(SDL_GetGPUDeviceDriver(device), "vulkan") != 0) return false;
    VulkanRenderer *renderer = (VulkanRenderer *)device->driverData;
    native[0] = renderer->logicalDevice;
    native[1] = renderer->physicalDevice;
    native[2] = (void *)renderer->vkGetDeviceProcAddr;
    return true;
}
__declspec(dllexport) bool SDLCALL SDL_SGT_RunVulkanCompute_v1(SDL_GPUCommandBuffer *command,
    SDL_GPUTexture **textures, Uint32 count, SGTNativeComputeCallback callback, void *userdata)
{
    if (!command || !textures || !callback || !count || count > 8) return SDL_SetError("Invalid native compute call");
    VulkanCommandBuffer *cmd = (VulkanCommandBuffer *)command;
    VulkanRenderer *renderer = cmd->renderer;
    VulkanTexture *tracked[8];
    void *resources[8];
    for (Uint32 i = 0; i < count; ++i) {
        tracked[i] = ((VulkanTextureContainer *)textures[i])->activeTexture;
        resources[i] = (void *)tracked[i]->image;
        VULKAN_INTERNAL_TrackTexture(cmd, tracked[i]);
        VULKAN_INTERNAL_TextureTransitionFromDefaultUsage(renderer, cmd,
            i + 1 == count ? VULKAN_TEXTURE_USAGE_MODE_COMPUTE_STORAGE_READ_WRITE :
                             VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER, tracked[i]);
    }
    bool ok = callback(renderer->logicalDevice, cmd->commandBuffer, resources, count, userdata);
    for (Uint32 i = 0; i < count; ++i) {
        VULKAN_INTERNAL_TextureTransitionToDefaultUsage(renderer, cmd,
            i + 1 == count ? VULKAN_TEXTURE_USAGE_MODE_COMPUTE_STORAGE_READ_WRITE :
                             VULKAN_TEXTURE_USAGE_MODE_COMPUTE_SAMPLER, tracked[i]);
    }
    return ok;
}

"""
    assert source.count(anchor) == 1
    source = source.replace(anchor, bridge + anchor, 1)
    path.write_text(source)
# SDL 3.4.16 validates custom extensions but omits them from vkCreateDevice.
source = path.read_text()
marker = "// SGT include validated opt-in device extensions"
if marker not in source:
    anchor = "    deviceExtensions = SDL_stack_alloc("
    assert source.count(anchor) == 1
    source = source.replace(
        anchor,
        "    "
        + marker
        + "\n    Uint32 standardExtensionCount = deviceCreateInfo.enabledExtensionCount;\n    deviceCreateInfo.enabledExtensionCount += features->additionalDeviceExtensionCount;\n"
        + anchor,
        1,
    )
    anchor = "    deviceCreateInfo.ppEnabledExtensionNames = deviceExtensions;"
    source = source.replace(
        anchor,
        "    for (Uint32 i = 0; i < features->additionalDeviceExtensionCount; ++i) {\n        deviceExtensions[standardExtensionCount + i] = features->additionalDeviceExtensionNames[i];\n    }\n"
        + anchor,
        1,
    )
    path.write_text(source)
print("SDL Vulkan frame generation compute bridge ready")
