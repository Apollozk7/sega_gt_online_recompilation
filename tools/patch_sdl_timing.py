"""Apply narrow, asynchronous GPU timestamp instrumentation to SDL 3.4.16.
Adds cumulative nanoseconds/completed presents as device properties. No ABI
changes, CPU fence waits, or guessed GPU durations. SDL remains zlib licensed.
"""

import sys
from pathlib import Path

root = Path(sys.argv[1])


def edit(relative, changes):
    p = root / relative
    s = p.read_text()
    if "// SGT GPU timestamps v2" in s:
        return
    for old, new in changes:
        if s.count(old) != 1:
            raise RuntimeError(
                f"{relative}: expected one patch anchor: {old[:75]!r}, found {s.count(old)}"
            )
        s = s.replace(old, new, 1)
    p.write_text(
        "// SGT GPU timestamps v2: local instrumentation; original SDL license below.\n" + s
    )


edit(
    "src/gpu/d3d12/SDL_gpu_d3d12.c",
    [
        (
            "struct D3D12Renderer\n{",
            "struct D3D12Renderer\n{\n    Uint64 sgtFrequency, sgtNanoseconds, sgtPresents;",
        ),
        (
            "    ID3D12GraphicsCommandList *graphicsCommandList;",
            "    ID3D12GraphicsCommandList *graphicsCommandList;\n    ID3D12QueryHeap *sgtQueries;\n    ID3D12Resource *sgtReadback;",
        ),
        (
            "    if (commandBuffer->graphicsCommandList) {",
            "    if (commandBuffer->sgtQueries) ID3D12QueryHeap_Release(commandBuffer->sgtQueries);\n    if (commandBuffer->sgtReadback) ID3D12Resource_Release(commandBuffer->sgtReadback);\n    if (commandBuffer->graphicsCommandList) {",
        ),
        (
            "    commandBuffer->graphicsCommandList = commandList;",
            """    commandBuffer->graphicsCommandList = commandList;
    if (renderer->sgtFrequency) {
        static const IID queryIID = {0x0d9658ae,0xed45,0x469e,{0xa6,0x1d,0x97,0x0e,0xc5,0x83,0xca,0xb4}};
        D3D12_QUERY_HEAP_DESC query = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
        D3D12_HEAP_PROPERTIES heap;
        D3D12_RESOURCE_DESC desc;
        SDL_zero(heap); SDL_zero(desc);
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 16; desc.Height = 1; desc.DepthOrArraySize = 1;
        desc.MipLevels = 1; desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        res = ID3D12Device_CreateQueryHeap(renderer->device, &query, &queryIID, (void**)&commandBuffer->sgtQueries);
        if (SUCCEEDED(res)) res = ID3D12Device_CreateCommittedResource(renderer->device, &heap,
            D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            D3D_GUID(D3D_IID_ID3D12Resource), (void**)&commandBuffer->sgtReadback);
        if (FAILED(res)) {
            renderer->sgtFrequency = 0;
            SDL_SetBooleanProperty(renderer->props, "sgt.gpu.timing", false);
        }
    }""",
        ),
        (
            "    commandBuffer->autoReleaseFence = true;\n\n    return (SDL_GPUCommandBuffer *)commandBuffer;",
            """    commandBuffer->autoReleaseFence = true;
    if (renderer->sgtFrequency && commandBuffer->sgtReadback)
        ID3D12GraphicsCommandList_EndQuery(commandBuffer->graphicsCommandList, commandBuffer->sgtQueries, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    return (SDL_GPUCommandBuffer *)commandBuffer;""",
        ),
        (
            '    // Notify the command buffer that we have completed recording\n    res = ID3D12GraphicsCommandList_Close(d3d12CommandBuffer->graphicsCommandList);\n    CHECK_D3D12_ERROR_AND_RETURN("Failed to close command list!", false);\n\n    res = ID3D12GraphicsCommandList_QueryInterface(',
            """    if (renderer->sgtFrequency && d3d12CommandBuffer->sgtReadback) {
        ID3D12GraphicsCommandList_EndQuery(d3d12CommandBuffer->graphicsCommandList, d3d12CommandBuffer->sgtQueries, D3D12_QUERY_TYPE_TIMESTAMP, 1);
        ID3D12GraphicsCommandList_ResolveQueryData(d3d12CommandBuffer->graphicsCommandList, d3d12CommandBuffer->sgtQueries, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, d3d12CommandBuffer->sgtReadback, 0);
    }
    // Notify the command buffer that we have completed recording
    res = ID3D12GraphicsCommandList_Close(d3d12CommandBuffer->graphicsCommandList);
    CHECK_D3D12_ERROR_AND_RETURN("Failed to close command list!", false);

    res = ID3D12GraphicsCommandList_QueryInterface(""",
        ),
        (
            "    // Perform deferred texture data copies",
            """    // Called only after this command buffer's fence signaled (or cancellation).
    if (!cancel && renderer->sgtFrequency && commandBuffer->sgtReadback) {
        Uint64 *timestamps;
        D3D12_RANGE range = {0,16}, written = {0,0};
        if (SUCCEEDED(ID3D12Resource_Map(commandBuffer->sgtReadback, 0, &range, (void**)&timestamps))) {
            renderer->sgtNanoseconds += (Uint64)((double)(timestamps[1]-timestamps[0])*1.0e9/(double)renderer->sgtFrequency);
            renderer->sgtPresents += commandBuffer->common.sgt_frame_end ? 1 : 0;
            ID3D12Resource_Unmap(commandBuffer->sgtReadback, 0, &written);
            SDL_SetNumberProperty(renderer->props, "sgt.gpu.elapsed_ns", renderer->sgtNanoseconds);
            SDL_SetNumberProperty(renderer->props, "sgt.gpu.presents", renderer->sgtPresents);
        } else SDL_SetBooleanProperty(renderer->props, "sgt.gpu.timing", false);
    }
    // Perform deferred texture data copies""",
        ),
        (
            "    // Create the SDL_GPU Device",
            """    if (SUCCEEDED(ID3D12CommandQueue_GetTimestampFrequency(renderer->commandQueue, &renderer->sgtFrequency)) && renderer->sgtFrequency)
        SDL_SetBooleanProperty(renderer->props, "sgt.gpu.timing", true);
    // Create the SDL_GPU Device""",
        ),
    ],
)

# Each pooled command buffer owns one pair of timestamp slots. Its completion
# fence already protects the CPU read and subsequent reuse of those slots.
d3d12 = root / "src/gpu/d3d12/SDL_gpu_d3d12.c"
source = d3d12.read_text()
if "Uint64 *sgtMappedTimestamps;" not in source:
    edits = [
        ("    ID3D12Resource *sgtReadback;",
         "    ID3D12Resource *sgtReadback;\n    Uint64 *sgtMappedTimestamps;"),
        ("(void**)&commandBuffer->sgtReadback);\n        if (FAILED(res))",
         """(void**)&commandBuffer->sgtReadback);
        if (SUCCEEDED(res)) {
            D3D12_RANGE range = {0, 2 * sizeof(Uint64)};
            res = ID3D12Resource_Map(commandBuffer->sgtReadback, 0, &range,
                                     (void **)&commandBuffer->sgtMappedTimestamps);
        }
        if (FAILED(res))"""),
        ("    if (commandBuffer->sgtReadback) ID3D12Resource_Release(commandBuffer->sgtReadback);",
         """    if (commandBuffer->sgtMappedTimestamps) {
        D3D12_RANGE written = {0, 0};
        ID3D12Resource_Unmap(commandBuffer->sgtReadback, 0, &written);
    }
    if (commandBuffer->sgtReadback) ID3D12Resource_Release(commandBuffer->sgtReadback);"""),
    ]
    start = source.index("    if (!cancel && renderer->sgtFrequency && commandBuffer->sgtReadback)")
    end = source.index("    }\n", source.index("} else SDL_SetBooleanProperty", start)) + len("    }\n")
    source = source[:start] + """    if (!cancel && renderer->sgtFrequency && commandBuffer->sgtMappedTimestamps) {
        const Uint64 *timestamps = commandBuffer->sgtMappedTimestamps;
        renderer->sgtNanoseconds += (Uint64)((double)(timestamps[1]-timestamps[0])*1.0e9/(double)renderer->sgtFrequency);
        renderer->sgtPresents += commandBuffer->common.sgt_frame_end ? 1 : 0;
        SDL_SetNumberProperty(renderer->props, "sgt.gpu.elapsed_ns", renderer->sgtNanoseconds);
        if (commandBuffer->common.sgt_frame_end)
            SDL_SetNumberProperty(renderer->props, "sgt.gpu.presents", renderer->sgtPresents);
    }
""" + source[end:]
    for old, new in edits:
        if source.count(old) != 1:
            raise RuntimeError(f"Unexpected DirectX timestamp readback anchor: {old!r}")
        source = source.replace(old, new)
    d3d12.write_text(source)

edit(
    "src/gpu/vulkan/SDL_gpu_vulkan_vkfuncs.h",
    [
        (
            "VULKAN_DEVICE_FUNCTION(vkGetSwapchainImagesKHR)",
            """VULKAN_DEVICE_FUNCTION(vkGetSwapchainImagesKHR)
VULKAN_DEVICE_FUNCTION(vkCreateQueryPool)
VULKAN_DEVICE_FUNCTION(vkDestroyQueryPool)
VULKAN_DEVICE_FUNCTION(vkCmdResetQueryPool)
VULKAN_DEVICE_FUNCTION(vkCmdWriteTimestamp)
VULKAN_DEVICE_FUNCTION(vkGetQueryPoolResults)""",
        )
    ],
)
edit(
    "src/gpu/vulkan/SDL_gpu_vulkan.c",
    [
        (
            "struct VulkanRenderer\n{",
            "struct VulkanRenderer\n{\n    Uint64 sgtNanoseconds, sgtPresents, sgtTimestampMask;",
        ),
        (
            "    VkCommandBuffer commandBuffer;\n    VulkanCommandPool *commandPool;",
            "    VkCommandBuffer commandBuffer;\n    VkQueryPool sgtQueries;\n    VulkanCommandPool *commandPool;",
        ),
        (
            "        commandBuffer = commandPool->inactiveCommandBuffers[i];",
            """        commandBuffer = commandPool->inactiveCommandBuffers[i];
        if (commandBuffer->sgtQueries) renderer->vkDestroyQueryPool(renderer->logicalDevice, commandBuffer->sgtQueries, NULL);""",
        ),
        (
            "    commandBuffer->commandBuffer = commandBufferHandle;",
            """    commandBuffer->commandBuffer = commandBufferHandle;
    commandBuffer->sgtQueries = VK_NULL_HANDLE;
    if (renderer->sgtTimestampMask) {
        VkQueryPoolCreateInfo query;
        SDL_zero(query); query.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        query.queryType = VK_QUERY_TYPE_TIMESTAMP; query.queryCount = 2;
        if (renderer->vkCreateQueryPool(renderer->logicalDevice, &query, NULL, &commandBuffer->sgtQueries) != VK_SUCCESS) {
            renderer->sgtTimestampMask = 0;
            SDL_SetBooleanProperty(renderer->props, "sgt.gpu.timing", false);
        }
    }""",
        ),
        (
            "    CHECK_VULKAN_ERROR_AND_RETURN(result, vkBeginCommandBuffer, false);",
            """    CHECK_VULKAN_ERROR_AND_RETURN(result, vkBeginCommandBuffer, false);
    if (commandBuffer->sgtQueries) {
        renderer->vkCmdResetQueryPool(commandBuffer->commandBuffer, commandBuffer->sgtQueries, 0, 2);
        renderer->vkCmdWriteTimestamp(commandBuffer->commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, commandBuffer->sgtQueries, 0);
    }""",
        ),
        (
            "    VkResult result = renderer->vkEndCommandBuffer(",
            "    if (commandBuffer->sgtQueries) renderer->vkCmdWriteTimestamp(commandBuffer->commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, commandBuffer->sgtQueries, 1);\n    VkResult result = renderer->vkEndCommandBuffer(",
        ),
        (
            "    if (commandBuffer->autoReleaseFence) {",
            """    if (!cancel && renderer->sgtTimestampMask && commandBuffer->sgtQueries) {
        Uint64 timestamps[2];
        if (renderer->vkGetQueryPoolResults(renderer->logicalDevice, commandBuffer->sgtQueries, 0, 2,
                sizeof(timestamps), timestamps, sizeof(Uint64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const Uint64 ticks = (timestamps[1]-timestamps[0]) & renderer->sgtTimestampMask;
            renderer->sgtNanoseconds += (Uint64)((double)ticks * renderer->physicalDeviceProperties.properties.limits.timestampPeriod);
            renderer->sgtPresents += commandBuffer->common.sgt_frame_end ? 1 : 0;
            SDL_SetNumberProperty(renderer->props, "sgt.gpu.elapsed_ns", renderer->sgtNanoseconds);
            SDL_SetNumberProperty(renderer->props, "sgt.gpu.presents", renderer->sgtPresents);
        } else SDL_SetBooleanProperty(renderer->props, "sgt.gpu.timing", false);
    }
    if (commandBuffer->autoReleaseFence) {""",
        ),
        (
            "    renderer->props = SDL_CreateProperties();",
            """    renderer->props = SDL_CreateProperties();
    {
        Uint32 count = 0;
        renderer->vkGetPhysicalDeviceQueueFamilyProperties(renderer->physicalDevice, &count, NULL);
        VkQueueFamilyProperties *families = SDL_calloc(count, sizeof(*families));
        if (families) {
            renderer->vkGetPhysicalDeviceQueueFamilyProperties(renderer->physicalDevice, &count, families);
            const Uint32 bits = families[renderer->queueFamilyIndex].timestampValidBits;
            renderer->sgtTimestampMask = bits == 64 ? ~(Uint64)0 : bits ? (((Uint64)1 << bits)-1) : 0;
            SDL_free(families);
        }
        SDL_SetBooleanProperty(renderer->props, "sgt.gpu.timing", renderer->sgtTimestampMask != 0);
    }""",
        ),
    ],
)
edit(
    "src/gpu/SDL_sysgpu.h",
    [("    bool submitted;", "    bool submitted;\n    bool sgt_frame_end;")],
)
edit(
    "src/gpu/SDL_gpu.c",
    [
        (
            "SDL_GPUCommandBuffer *SDL_AcquireGPUCommandBuffer(",
            """void SDL_SGTMarkGPUFrame(SDL_GPUCommandBuffer *command_buffer)
{
    ((CommandBufferCommonHeader *)command_buffer)->sgt_frame_end = true;
}

SDL_GPUCommandBuffer *SDL_AcquireGPUCommandBuffer(""",
        ),
        (
            "    commandBufferHeader->device = device;",
            "    commandBufferHeader->device = device;\n    commandBufferHeader->sgt_frame_end = false;",
        ),
    ],
)
edit(
    "src/render/gpu/SDL_render_gpu.c",
    [
        (
            "static bool GPU_RenderPresent(SDL_Renderer *renderer)",
            """extern void SDL_SGTMarkGPUFrame(SDL_GPUCommandBuffer *command_buffer);
static bool GPU_RenderPresent(SDL_Renderer *renderer)""",
        ),
        (
            "    GPU_RenderData *data = (GPU_RenderData *)renderer->internal;\n\n    if (renderer->window) {",
            """    GPU_RenderData *data = (GPU_RenderData *)renderer->internal;
    SDL_SGTMarkGPUFrame(data->state.command_buffer);

    if (renderer->window) {""",
        ),
    ],
)
print("SDL asynchronous D3D12/Vulkan GPU timing patch applied.")
