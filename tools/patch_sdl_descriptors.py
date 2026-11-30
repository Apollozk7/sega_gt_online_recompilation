"""Make SDL 3.4.16 D3D12 shader-visible descriptor heap rollover safe within a command buffer.
Upstream only replaces a heap once it is already full, while a draw may write a table past
its end, and replaced heaps leave previously set root tables pointing at an unbound heap.
This reserves each draw/dispatch's tables first, replaces only the exhausted heap type and
rewrites every table afterwards. Consecutive identical fragment sampler tables are reused.
The renderer can then record a frame without a submit every few dozen draws.
SDL remains zlib licensed.
"""

import sys
from pathlib import Path

root = Path(sys.argv[1])
relative = "src/gpu/d3d12/SDL_gpu_d3d12.c"
marker = "// SGT descriptor rollover v1"

changes = [
    (
        "    D3D12DescriptorHeap *gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER + 1];",
        """    D3D12DescriptorHeap *gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER + 1];
    D3D12DescriptorHeap *sgtSamplerTableHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE sgtSamplerTable[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    Uint32 sgtSamplerTableCount;
    D3D12_GPU_DESCRIPTOR_HANDLE sgtSamplerTableGPU;""",
    ),
    (
        "    commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV] = NULL;\n    commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER] = NULL;",
        "    commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV] = NULL;\n    commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER] = NULL;\n    commandBuffer->sgtSamplerTableHeap = NULL;",
    ),
    (
        "static void D3D12_INTERNAL_WriteGPUDescriptors(\n",
        """// Replace only the exhausted heap types. Callers must rewrite every root table afterwards.
static bool SGT_D3D12_ReserveDescriptors(D3D12CommandBuffer *commandBuffer, Uint32 views, Uint32 samplers)
{
    D3D12DescriptorHeap *view = commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
    D3D12DescriptorHeap *sampler = commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER];
    const bool replace_view = view->currentDescriptorIndex + views > view->maxDescriptors;
    const bool replace_sampler = sampler->currentDescriptorIndex + samplers > sampler->maxDescriptors;
    ID3D12DescriptorHeap *heaps[2];
    if (!replace_view && !replace_sampler) {
        return false;
    }
    if (replace_view) {
        commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV] =
            D3D12_INTERNAL_AcquireGPUDescriptorHeapFromPool(commandBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (replace_sampler) {
        commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER] =
            D3D12_INTERNAL_AcquireGPUDescriptorHeapFromPool(commandBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
    heaps[0] = commandBuffer->gpuDescriptorHeaps[0]->handle;
    heaps[1] = commandBuffer->gpuDescriptorHeaps[1]->handle;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(commandBuffer->graphicsCommandList, 2, heaps);
    commandBuffer->sgtSamplerTableHeap = NULL;
    return true;
}

static void D3D12_INTERNAL_WriteGPUDescriptors(
""",
    ),
    (
        """    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandles[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    D3D12_GPU_DESCRIPTOR_HANDLE gpuDescriptorHandle;
    D3D12_VERTEX_BUFFER_VIEW vertexBufferViews[MAX_VERTEX_BUFFERS];
""",
        """    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandles[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    D3D12_GPU_DESCRIPTOR_HANDLE gpuDescriptorHandle;
    D3D12_VERTEX_BUFFER_VIEW vertexBufferViews[MAX_VERTEX_BUFFERS];

    {
        const Uint32 samplers = graphicsPipeline->header.num_vertex_samplers + graphicsPipeline->header.num_fragment_samplers;
        const Uint32 views = samplers + graphicsPipeline->header.num_vertex_storage_textures + graphicsPipeline->header.num_vertex_storage_buffers +
                             graphicsPipeline->header.num_fragment_storage_textures + graphicsPipeline->header.num_fragment_storage_buffers;
        if (SGT_D3D12_ReserveDescriptors(commandBuffer, views, samplers)) {
            commandBuffer->needVertexSamplerBind = true;
            commandBuffer->needVertexStorageTextureBind = true;
            commandBuffer->needVertexStorageBufferBind = true;
            commandBuffer->needFragmentSamplerBind = true;
            commandBuffer->needFragmentStorageTextureBind = true;
            commandBuffer->needFragmentStorageBufferBind = true;
        }
    }
""",
    ),
    (
        """            for (Uint32 i = 0; i < graphicsPipeline->header.num_fragment_samplers; i += 1) {
                cpuHandles[i] = commandBuffer->fragmentSamplerDescriptorHandles[i];
            }

            D3D12_INTERNAL_WriteGPUDescriptors(
                commandBuffer,
                D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                cpuHandles,
                graphicsPipeline->header.num_fragment_samplers,
                &gpuDescriptorHandle);
""",
        """            const Uint32 count = graphicsPipeline->header.num_fragment_samplers;
            for (Uint32 i = 0; i < count; i += 1) {
                cpuHandles[i] = commandBuffer->fragmentSamplerDescriptorHandles[i];
            }

            if (commandBuffer->sgtSamplerTableHeap == commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER] &&
                commandBuffer->sgtSamplerTableCount == count &&
                SDL_memcmp(commandBuffer->sgtSamplerTable, cpuHandles, count * sizeof(*cpuHandles)) == 0) {
                gpuDescriptorHandle = commandBuffer->sgtSamplerTableGPU;
            } else {
                D3D12_INTERNAL_WriteGPUDescriptors(
                    commandBuffer,
                    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                    cpuHandles,
                    count,
                    &gpuDescriptorHandle);
                SDL_memcpy(commandBuffer->sgtSamplerTable, cpuHandles, count * sizeof(*cpuHandles));
                commandBuffer->sgtSamplerTableCount = count;
                commandBuffer->sgtSamplerTableHeap = commandBuffer->gpuDescriptorHeaps[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER];
                commandBuffer->sgtSamplerTableGPU = gpuDescriptorHandle;
            }
""",
    ),
    (
        """    D3D12ComputePipeline *pipeline = (D3D12ComputePipeline *)computePipeline;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandles[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    D3D12_GPU_DESCRIPTOR_HANDLE gpuDescriptorHandle;
""",
        """    D3D12ComputePipeline *pipeline = (D3D12ComputePipeline *)computePipeline;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandles[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    D3D12_GPU_DESCRIPTOR_HANDLE gpuDescriptorHandle;

    // Compute read-write tables are written once here; leave room for this pass's dispatches.
    SGT_D3D12_ReserveDescriptors(d3d12CommandBuffer, 1024, 256);
""",
    ),
    (
        """    D3D12ComputePipeline *computePipeline = commandBuffer->currentComputePipeline;

    /* Acquire GPU descriptor heaps if we haven't yet */
    if (commandBuffer->gpuDescriptorHeaps[0] == NULL) {
        D3D12_INTERNAL_SetGPUDescriptorHeaps(commandBuffer);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandles[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    D3D12_GPU_DESCRIPTOR_HANDLE gpuDescriptorHandle;
""",
        """    D3D12ComputePipeline *computePipeline = commandBuffer->currentComputePipeline;

    /* Acquire GPU descriptor heaps if we haven't yet */
    if (commandBuffer->gpuDescriptorHeaps[0] == NULL) {
        D3D12_INTERNAL_SetGPUDescriptorHeaps(commandBuffer);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandles[MAX_TEXTURE_SAMPLERS_PER_STAGE];
    D3D12_GPU_DESCRIPTOR_HANDLE gpuDescriptorHandle;

    {
        const Uint32 samplers = computePipeline->header.numSamplers;
        const Uint32 views = samplers + computePipeline->header.numReadonlyStorageTextures + computePipeline->header.numReadonlyStorageBuffers +
                             commandBuffer->computeReadWriteStorageTextureSubresourceCount + commandBuffer->computeReadWriteStorageBufferCount;
        if (SGT_D3D12_ReserveDescriptors(commandBuffer, views, samplers)) {
            commandBuffer->needComputeSamplerBind = true;
            commandBuffer->needComputeReadOnlyStorageTextureBind = true;
            commandBuffer->needComputeReadOnlyStorageBufferBind = true;
            if (computePipeline->header.numReadWriteStorageTextures > 0) {
                for (Uint32 i = 0; i < computePipeline->header.numReadWriteStorageTextures; i += 1) {
                    cpuHandles[i] = commandBuffer->computeReadWriteStorageTextureDescriptorHandles[i];
                }
                D3D12_INTERNAL_WriteGPUDescriptors(commandBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, cpuHandles,
                                                   commandBuffer->computeReadWriteStorageTextureSubresourceCount, &gpuDescriptorHandle);
                ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(commandBuffer->graphicsCommandList,
                                                                        computePipeline->rootSignature->readWriteStorageTextureRootIndex, gpuDescriptorHandle);
            }
            if (computePipeline->header.numReadWriteStorageBuffers > 0) {
                for (Uint32 i = 0; i < computePipeline->header.numReadWriteStorageBuffers; i += 1) {
                    cpuHandles[i] = commandBuffer->computeReadWriteStorageBufferDescriptorHandles[i];
                }
                D3D12_INTERNAL_WriteGPUDescriptors(commandBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, cpuHandles,
                                                   commandBuffer->computeReadWriteStorageBufferCount, &gpuDescriptorHandle);
                ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(commandBuffer->graphicsCommandList,
                                                                        computePipeline->rootSignature->readWriteStorageBufferRootIndex, gpuDescriptorHandle);
            }
        }
    }
""",
    ),
    (
        "    // Create the SDL_GPU Device",
        "    SDL_SetBooleanProperty(renderer->props, \"sgt.d3d12.descriptor_rollover\", true);\n    // Create the SDL_GPU Device",
    ),
]

p = root / relative
s = p.read_text()
if marker not in s:
    for old, new in changes:
        if s.count(old) != 1:
            raise RuntimeError(f"{relative}: expected one patch anchor: {old[:75]!r}, found {s.count(old)}")
        s = s.replace(old, new, 1)
    p.write_text(marker + ": local descriptor heap fix; original SDL license below.\n" + s)
print("SDL D3D12 descriptor rollover patch applied.")
