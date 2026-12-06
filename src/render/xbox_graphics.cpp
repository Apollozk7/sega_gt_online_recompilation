#include "render/xbox_graphics.h"
#include "render/dlss.h"
#include "render/xbox_shaders.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "render/road_markings.h"
#include "render/controller_icons.h"
#include "app/frame_capture.h"
#include "xbox/runtime.h"
#include "xbox/memory.h"
#include "x86_ops.h"
#ifdef _WIN32
#include <windows.h>
#include <intrin.h>
#else
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#endif
#include <DirectXPackedVector.h>
#include <algorithm>
#include <memory>
#include <exception>
#include <fstream>
#include <sstream>
#include <ostream>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace
{
enum class HostPageProt { ReadWrite, ReadOnly, NoAccess };

bool protect_host_pages(void* ptr, size_t bytes, HostPageProt prot)
{
    if (!ptr || !bytes) return true;
#ifdef _WIN32
    DWORD flags = PAGE_READWRITE;
    if (prot == HostPageProt::ReadOnly) flags = PAGE_READONLY;
    else if (prot == HostPageProt::NoAccess) flags = PAGE_NOACCESS;
    DWORD old_protect = 0;
    return VirtualProtect(ptr, bytes, flags, &old_protect) != 0;
#else
    const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t start = addr & ~(page_size - 1);
    const uintptr_t end = (addr + bytes + page_size - 1) & ~(page_size - 1);
    int flags = PROT_READ | PROT_WRITE;
    if (prot == HostPageProt::ReadOnly) flags = PROT_READ;
    else if (prot == HostPageProt::NoAccess) flags = PROT_NONE;
    return mprotect(reinterpret_cast<void*>(start), end - start, flags) == 0;
#endif
}

bool query_thread_cycles(uint64_t* out)
{
#ifdef _WIN32
    return QueryThreadCycleTime(GetCurrentThread(), out) != 0;
#else
    struct timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return false;
    *out = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    return true;
#endif
}
}

void XboxGraphics::request_race_capture()
{
    race_capture = SDL_getenv("SGT_CAPTURE_RACE_PNG");
    hdr_capture = SDL_getenv("SGT_CAPTURE_RACE_HDR_PFM");
    const char* frame = SDL_getenv("SGT_CAPTURE_RACE_FRAME");
    race_capture_frame = frame ? std::max(1, SDL_atoi(frame)) : 1;
}

namespace
{
constexpr SDL_Rect garage_car_region{160, 145, 390, 165};
// D3DDevice_SetRenderTarget repeats this sequence before publishing its cursor.
std::array<uint32_t, 24> surface_binding(uint32_t pitch, uint32_t color, uint32_t depth)
{
    return {0x40100, 0, 0x4020c, pitch, 0x40100, 0, 0x40110, 0,
            0x40100, 0, 0x40210, color, 0x40100, 0, 0x40110, 0,
            0x40100, 0, 0x40214, depth, 0x40100, 0, 0x40110, 0};
}

// The caller has already checked both endpoints and ruled out 16-bit wrap.
bool consecutive_strip_interior(const uint8_t* data, unsigned count, uint16_t first)
{
    unsigned i = 1;
    if (count >= 10)
    {
        auto expected = _mm_add_epi16(_mm_set1_epi16(static_cast<short>(first)),
                                      _mm_setr_epi16(1, 2, 3, 4, 5, 6, 7, 8));
        for (; i + 8 < count; i += 8)
        {
            const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 2 * i));
            if (_mm_movemask_epi8(_mm_cmpeq_epi16(words, expected)) != 0xffff) return false;
            expected = _mm_add_epi16(expected, _mm_set1_epi16(8));
        }
    }
    for (; i + 1 < count; ++i)
    {
        uint16_t word;
        std::memcpy(&word, data + 2 * i, sizeof(word));
        if (word != first + i) return false;
    }
    return true;
}

struct StripIndexRange { uint16_t lowest, highest; };

// At least eight words are available. Overlapping the last vector also
// covers an unaligned tail without reading beyond the guest mapping.
StripIndexRange strip_index_range(const uint8_t* data, unsigned count)
{
    if (count < 8)
    {
        uint16_t lo = UINT16_MAX, hi = 0;
        for (unsigned i = 0; i < count; ++i)
        {
            uint16_t v;
            std::memcpy(&v, data + 2 * i, sizeof(v));
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        return {lo, hi};
    }
    const auto biased_words = [](const uint8_t* p) {
        const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        return _mm_xor_si128(words, _mm_set1_epi16(INT16_MIN));
    };
    auto low = biased_words(data + 2 * (count - 8));
    auto high = low;
    for (unsigned i = 0; i < count - 8; i += 8)
    {
        const auto words = biased_words(data + 2 * i);
        low = _mm_min_epi16(low, words);
        high = _mm_max_epi16(high, words);
    }
    low = _mm_min_epi16(low, _mm_shuffle_epi32(low, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm_max_epi16(high, _mm_shuffle_epi32(high, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm_min_epi16(low, _mm_shufflelo_epi16(low, _MM_SHUFFLE(1, 0, 3, 2)));
    high = _mm_max_epi16(high, _mm_shufflelo_epi16(high, _MM_SHUFFLE(1, 0, 3, 2)));
    low = _mm_min_epi16(low, _mm_srli_si128(low, 2));
    high = _mm_max_epi16(high, _mm_srli_si128(high, 2));
    return {uint16_t(_mm_cvtsi128_si32(low) ^ 0x8000), uint16_t(_mm_cvtsi128_si32(high) ^ 0x8000)};
}

uint64_t thread_cycles()
{
    uint64_t cycles;
    if (!query_thread_cycles(&cycles))
        throw std::runtime_error("Unable to measure graphics thread cycles");
    return cycles;
}
SDL_GPUCompareOp comparison(uint32_t value)
{
    if (value < 0x200 || value > 0x207)
        throw std::runtime_error("Unsupported Xbox GPU comparison " + std::to_string(value));
    return static_cast<SDL_GPUCompareOp>(SDL_GPU_COMPAREOP_NEVER + value - 0x200);
}

SDL_GPUBlendFactor blend_factor(uint32_t value)
{
    switch (value)
    {
    case 0: return SDL_GPU_BLENDFACTOR_ZERO;
    case 1: return SDL_GPU_BLENDFACTOR_ONE;
    case 0x300: return SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case 0x301: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case 0x303: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case 0x305: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return SDL_GPU_BLENDFACTOR_DST_COLOR;
    case 0x307: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    case 0x8003: return SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    case 0x8004: return SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: throw std::runtime_error("Unsupported Xbox GPU blend factor " + std::to_string(value));
    }
}

}

// Keep consecutive Xbox draw calls in submission order. Independent uploads,
// readbacks and other commands submit the preceding draws before acquiring their buffer.
void XboxGraphics::end_mesh_pass()
{
    if (profile_end_ms && argument_count != group_start)
    {
        ++profile_group_pass_ends;
        ++profile_pass_end_reasons[next_pass_end_reason < profile_pass_end_reasons.size() ? next_pass_end_reason : 7];
    }
    next_pass_end_reason = 7;
    flush_mesh_group();
    if (mesh_pass) SDL_EndGPURenderPass(mesh_pass);
    mesh_pass = nullptr;
    if (active_query)
    {
        resolve_occlusion(pending_draws, active_query);
        visibility_queries.push_back(active_query);
        active_query = nullptr;
    }
    if (limit_hud) finish_hud();
    mesh_pipeline = nullptr;
    mesh_vertex_binding = nullptr;
    group_texture_count = 0;
    mesh_index_binding = nullptr;
    mesh_sampler_count = 0;
    mesh_blend_alpha = -1.0f;
    mesh_lighting_constants_current = false;
    mesh_vertex_constants_size = 0;
    mesh_fragment_constants_size = 0;
    mesh_draw_table_mode = 0;
    mesh_texture_slots_bound = false;
    mesh_color = mesh_depth = mesh_baseline = mesh_velocity = mesh_ssr_surface = nullptr;
}

void XboxGraphics::order_gpu_work()
{
    // NV097_WAIT_FOR_IDLE orders GPU state changes within the NV2A pipeline.
    // D3D12/SDL_GPU already orders draws and state within a render pass, and
    // target switches, clears, copies and readbacks end the active pass directly.
    if (profile_end_ms) ++profile_idle_methods;
}

void XboxGraphics::begin_mesh_copy()
{
    if (mesh_copy_pass) return;
    mesh_upload_commands = SDL_AcquireGPUCommandBuffer(device);
    if (!mesh_upload_commands) throw std::runtime_error(SDL_GetError());
    mesh_copy_pass = SDL_BeginGPUCopyPass(mesh_upload_commands);
    if (!mesh_copy_pass) throw std::runtime_error(SDL_GetError());
}

void XboxGraphics::create_draw_stream(SDL_GPUBuffer*& buffer, SDL_GPUTransferBuffer*& upload, SDL_GPUBufferUsageFlags usage, Uint32 size)
{
    upload = nullptr;
    if (create_mapped_draw && map_mapped_draw)
    {
        buffer = create_mapped_draw(device, usage, size);
        if (buffer) return;
    }
    SDL_GPUBufferCreateInfo gpu{usage, size};
    SDL_GPUTransferBufferCreateInfo staging{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size};
    buffer = SDL_CreateGPUBuffer(device, &gpu);
    upload = SDL_CreateGPUTransferBuffer(device, &staging);
    if (!buffer || !upload) throw std::runtime_error(SDL_GetError());
}

void* XboxGraphics::map_draw_stream(SDL_GPUBuffer* buffer, SDL_GPUTransferBuffer* upload, bool cycle)
{
    void* mapped = upload ? SDL_MapGPUTransferBuffer(device, upload, cycle) : map_mapped_draw(device, buffer, cycle);
    if (!mapped) throw std::runtime_error(SDL_GetError());
    return mapped;
}

void XboxGraphics::finish_draw_stream(SDL_GPUBuffer* buffer, SDL_GPUTransferBuffer* upload, Uint32 offset, Uint32 bytes, bool cycle)
{
    if (upload)
    {
        SDL_UnmapGPUTransferBuffer(device, upload);
        begin_mesh_copy();
        const SDL_GPUTransferBufferLocation source{upload, offset};
        const SDL_GPUBufferRegion destination{buffer, offset, bytes};
        SDL_UploadToGPUBuffer(mesh_copy_pass, &source, &destination, cycle);
    }
    else
    {
        mapped_draw_writes = true;
        if (profile_end_ms)
        {
            ++profile_direct_ranges;
            profile_direct_bytes += bytes;
        }
    }
}

void XboxGraphics::ensure_draw_table_buffers()
{
    if (!draw_table_buffer)
    {
        constexpr Uint32 table_bytes = draw_table_capacity * sizeof(DrawTableEntry);
        create_draw_stream(draw_table_buffer, draw_table_upload, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, table_bytes);
        draw_table_cpu.resize(max_draws_per_submission * 2);
    }
    if (!draw_lights_buffer)
    {
        constexpr Uint32 lights_bytes = draw_lights_capacity * sizeof(ShaderLight);
        create_draw_stream(draw_lights_buffer, draw_lights_upload, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, lights_bytes);
        draw_lights_cpu.resize(max_draws_per_submission * 8);
    }
}

void XboxGraphics::upload_draw_table()
{
    if (uploaded_draw_table == draw_table_count)
    {
        draw_table_mapped = nullptr;
        return;
    }
    const Uint32 bytes = (draw_table_count - uploaded_draw_table) * sizeof(DrawTableEntry);
    if (draw_table_mapped)
    {
        draw_table_mapped = nullptr;
        mapped_draw_writes = true;
        if (profile_end_ms)
        {
            ++profile_direct_ranges;
            profile_direct_bytes += bytes;
        }
        uploaded_draw_table = draw_table_count;
        return;
    }
    const bool cycle_transfer = draw_table_upload != nullptr && draw_table_base == 0 && uploaded_draw_table == 0;
    const Uint32 offset = (draw_table_base + uploaded_draw_table) * sizeof(DrawTableEntry);
    auto* mapped = static_cast<uint8_t*>(map_draw_stream(draw_table_buffer, draw_table_upload, cycle_transfer));
    std::memcpy(mapped + offset, draw_table_cpu.data() + uploaded_draw_table, bytes);
    // Keep GPU buffer handle stable across bindings by never cycling the GPU resource after binding.
    finish_draw_stream(draw_table_buffer, draw_table_upload, offset, bytes, false);
    uploaded_draw_table = draw_table_count;
}

void XboxGraphics::upload_draw_lights()
{
    if (uploaded_draw_lights == draw_lights_count)
    {
        draw_lights_mapped = nullptr;
        return;
    }
    const Uint32 bytes = (draw_lights_count - uploaded_draw_lights) * sizeof(ShaderLight);
    if (draw_lights_mapped)
    {
        draw_lights_mapped = nullptr;
        mapped_draw_writes = true;
        if (profile_end_ms)
        {
            ++profile_direct_ranges;
            profile_direct_bytes += bytes;
        }
        uploaded_draw_lights = draw_lights_count;
        return;
    }
    const bool cycle_transfer = draw_lights_upload != nullptr && draw_lights_base == 0 && uploaded_draw_lights == 0;
    const Uint32 offset = (draw_lights_base + uploaded_draw_lights) * sizeof(ShaderLight);
    auto* mapped = static_cast<uint8_t*>(map_draw_stream(draw_lights_buffer, draw_lights_upload, cycle_transfer));
    std::memcpy(mapped + offset, draw_lights_cpu.data() + uploaded_draw_lights, bytes);
    finish_draw_stream(draw_lights_buffer, draw_lights_upload, offset, bytes, false);
    uploaded_draw_lights = draw_lights_count;
}

void XboxGraphics::upload_draw_arguments(bool cycle)
{
    if (uploaded_arguments == group_start) return;
    if (!argument_buffer)
    {
        constexpr uint32_t capacity_bytes = argument_capacity * sizeof(draw_arguments[0]);
        create_draw_stream(argument_buffer, argument_upload, SDL_GPU_BUFFERUSAGE_INDIRECT, capacity_bytes);
    }
    auto* mapped = static_cast<uint8_t*>(map_draw_stream(argument_buffer, argument_upload, cycle));
    const auto offset = uint32_t((argument_base + uploaded_arguments) * sizeof(draw_arguments[0]));
    const auto bytes = uint32_t((group_start - uploaded_arguments) * sizeof(draw_arguments[0]));
    std::memcpy(mapped + offset, draw_arguments.data() + uploaded_arguments, bytes);
    finish_draw_stream(argument_buffer, argument_upload, offset, bytes, cycle);
    uploaded_arguments = group_start;
}

void XboxGraphics::flush_mesh_group()
{
    const auto count = (argument_count - group_start) / (group_indexed ? indexed_words : plain_words);
    if (!count) return;
    if (group_texture_count)
    {
        std::fill(group_textures.begin() + group_texture_count, group_textures.end(), group_textures[0]);
        if (profile_end_ms && group_texture_count > 1)
        {
            ++profile_multitexture_groups;
            profile_multitexture_draws += count;
        }
        std::array<SDL_GPUTextureSamplerBinding, 16> all_samplers{};
        std::copy_n(group_textures.begin(), group_textures.size(), all_samplers.begin());
        all_samplers[15] = stage_env_cube_binding(mesh_color);
        const auto same_pair = [](const auto& a, const auto& b) { return a.texture == b.texture && a.sampler == b.sampler; };
        if (mesh_sampler_count != all_samplers.size() ||
            !std::equal(all_samplers.begin(), all_samplers.end(), mesh_samplers.begin(), same_pair))
        {
            SDL_BindGPUFragmentSamplers(mesh_pass, 0, all_samplers.data(), Uint32(all_samplers.size()));
            mesh_samplers = all_samplers;
            mesh_sampler_count = Uint32(all_samplers.size());
        }
        group_texture_count = 0;
    }
    if (count == 1)
    {
        const auto* words = draw_arguments.data() + group_start;
        if (group_indexed)
        {
            SDL_GPUIndexedIndirectDrawCommand draw;
            std::memcpy(&draw, words, sizeof(draw));
            SDL_DrawGPUIndexedPrimitives(mesh_pass, draw.num_indices, 1, draw.first_index, draw.vertex_offset, draw.first_instance);
        }
        else
        {
            SDL_GPUIndirectDrawCommand draw;
            std::memcpy(&draw, words, sizeof(draw));
            SDL_DrawGPUPrimitives(mesh_pass, draw.num_vertices, 1, draw.first_vertex, draw.first_instance);
        }
        argument_count = group_start;
        return;
    }
    const bool cycle = !argument_buffer || (!group_start && argument_base > argument_capacity - draw_arguments.size());
    if (cycle) argument_base = 0;
    const auto offset = uint32_t((argument_base + group_start) * sizeof(draw_arguments[0]));
    group_start = argument_count;
    // Select the GPU backing before its first indirect draw is recorded.
    // Reuse disjoint ranges across submissions and upload them together.
    if (cycle) upload_draw_arguments(true);
    if (group_indexed) SDL_DrawGPUIndexedPrimitivesIndirect(mesh_pass, argument_buffer, offset, count);
    else SDL_DrawGPUPrimitivesIndirect(mesh_pass, argument_buffer, offset, count);
    if (profile_end_ms)
    {
        ++profile_indirect_groups;
        profile_indirect_draws += count;
    }
}

void XboxGraphics::record_strip_indices(bool cycle)
{
    if (!strip_index_mapped) return;
    strip_index_mapped = nullptr;
    finish_draw_stream(strip_index_buffer, strip_index_upload, strip_index_start * 2, (strip_index_cursor - strip_index_start) * 2, cycle);
}

void XboxGraphics::stage_strip_indices()
{
    constexpr uint32_t capacity = 512 * 1024;
    const auto count = uint32_t(strip_indices.size());
    const Uint32 bytes = count * sizeof(uint16_t);
    // Repeated meshes share index patterns even when their vertex data changes.
    // The hash selects a candidate. Compare every index before reusing GPU data.
    uint32_t first, middle, last;
    std::memcpy(&first, strip_indices.data(), 4);
    std::memcpy(&middle, strip_indices.data() + count / 2, 4);
    std::memcpy(&last, strip_indices.data() + count - 2, 4);
    const uint32_t hash = ((first * 31u + middle) * 31u + last + count) * 2654435761u;
    auto& entry = resident_indices[(uint64_t(hash) * resident_indices.size()) >> 32];
    if (entry.generation == strip_index_generation && entry.size == count &&
        !std::memcmp(strip_index_shadow.get() + entry.offset, strip_indices.data(), bytes))
    {
        strip_first_index = entry.offset;
        if (profile_end_ms) ++profile_index_reuses;
        return;
    }
    if (!strip_index_buffer)
    {
        strip_index_shadow.reset(new uint16_t[capacity]);
        create_draw_stream(strip_index_buffer, strip_index_upload, SDL_GPU_BUFFERUSAGE_INDEX, capacity * 2);
    }
    if (count > capacity - strip_index_cursor)
    {
        submit_draws();
        strip_index_cursor = 0;
        ++strip_index_generation;
    }
    if (!strip_index_mapped)
    {
        strip_index_mapped = static_cast<uint16_t*>(map_draw_stream(strip_index_buffer, strip_index_upload, !strip_index_cursor));
        strip_index_start = strip_index_cursor;
    }
    strip_first_index = strip_index_cursor;
    std::memcpy(strip_index_mapped + strip_index_cursor, strip_indices.data(), bytes);
    std::memcpy(strip_index_shadow.get() + strip_index_cursor, strip_indices.data(), bytes);
    entry = {strip_first_index, count, strip_index_generation};
    strip_index_cursor += count;
    if (count & 1) strip_index_mapped[strip_index_cursor++] = 0;
    // Select the new GPU backing before recording draws that bind it.
    if (!strip_first_index) record_strip_indices(true);
}

void XboxGraphics::prepare_polygon_indices()
{
    if (polygon_indices) return;
    constexpr Uint32 bytes = (fan_index_offset + 3 * (polygon_vertices - 2)) * sizeof(uint16_t);
    SDL_GPUBufferCreateInfo gpu{SDL_GPU_BUFFERUSAGE_INDEX, bytes};
    polygon_indices = SDL_CreateGPUBuffer(device, &gpu);
    if (!polygon_indices) throw std::runtime_error(SDL_GetError());
    SDL_GPUTransferBufferCreateInfo transfer{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes};
    auto* upload = SDL_CreateGPUTransferBuffer(device, &transfer);
    if (!upload) throw std::runtime_error(SDL_GetError());
    auto* indices = static_cast<uint16_t*>(SDL_MapGPUTransferBuffer(device, upload, false));
    if (!indices)
    {
        SDL_ReleaseGPUTransferBuffer(device, upload);
        throw std::runtime_error(SDL_GetError());
    }
    for (unsigned v = 0; v < polygon_vertices; v += 4)
    {
        for (unsigned corner : {0u, 1u, 2u, 0u, 2u, 3u}) *indices++ = uint16_t(v + corner);
    }
    for (unsigned v = 1; v + 1 < polygon_vertices; ++v)
    {
        *indices++ = 0;
        *indices++ = uint16_t(v);
        *indices++ = uint16_t(v + 1);
    }
    SDL_UnmapGPUTransferBuffer(device, upload);
    begin_mesh_copy();
    const SDL_GPUTransferBufferLocation from{upload, 0};
    const SDL_GPUBufferRegion to{polygon_indices, 0, bytes};
    SDL_UploadToGPUBuffer(mesh_copy_pass, &from, &to, false);
    SDL_ReleaseGPUTransferBuffer(device, upload);
}

void XboxGraphics::record_mesh_upload(bool cycle)
{
    if (!mesh_mapped) return;
    mesh_mapped = nullptr;
    const auto bytes = mesh_cursor - mesh_upload_start;
    finish_draw_stream(mesh_buffer, mesh_upload, mesh_upload_start, bytes, cycle);
    if (profile_end_ms)
    {
        ++profile_uploads;
        profile_vertex_bytes += bytes;
    }
}

std::shared_ptr<XboxGraphics::SharedFence> XboxGraphics::submit_draws(bool acquire_fence, SubmitPurpose purpose)
{
    const bool has_deferred = !pending_semaphores.empty() || !pending_visibility_reports.empty();
    const bool need_fence = acquire_fence || has_deferred;
    const Uint64 start = need_fence && profile_end_ms ? SDL_GetTicksNS() : 0;
    next_pass_end_reason = 4;
    end_mesh_pass();
    const Uint64 pass_end = start ? SDL_GetTicksNS() : 0;
    record_mesh_upload(false);
    record_strip_indices(false);
    upload_draw_arguments(false);
    upload_draw_table();
    upload_draw_lights();
    if (mapped_draw_writes)
    {
        // Publish write-combined CPU stores before the queue reads these ranges.
        _mm_sfence();
        mapped_draw_writes = false;
    }
    argument_base += group_start;
    argument_count = group_start = uploaded_arguments = 0;
    draw_table_base += draw_table_count;
    if (draw_table_base + max_draws_per_submission * 2 > draw_table_capacity)
    {
        draw_table_base = 0;
        draw_table_cycle_pending = true;
    }
    draw_table_count = uploaded_draw_table = 0;
    draw_lights_base += draw_lights_count;
    if (draw_lights_base + max_draws_per_submission * 8 > draw_lights_capacity)
    {
        draw_lights_base = 0;
        draw_lights_cycle_pending = true;
    }
    draw_lights_count = uploaded_draw_lights = 0;
    draw_lights_last_revision = 0;
    feedback_snapshot_target = nullptr;
    feedback_dirty_rects.clear();
    // All mesh uploads in this batch target disjoint ranges (or cycled
    // buffers). Submit their copy pass before the draws that reference them.
    if (mesh_copy_pass) SDL_EndGPUCopyPass(mesh_copy_pass);
    mesh_copy_pass = nullptr;
    static_upload_cursor = 0;
    auto* uploads = mesh_upload_commands;
    mesh_upload_commands = nullptr;
    auto* commands = pending_draws;
    pending_draws = nullptr;
    if (profile_end_ms && (commands || uploads))
    {
        const unsigned bucket = pending_draw_count == 0 ? 0 : pending_draw_count <= 4 ? 1 :
            pending_draw_count <= 16 ? 2 : pending_draw_count < max_draws_per_submission ? 3 : 4;
        ++profile_submission_sizes[need_fence][bucket];
        if (commands && uploads) ++profile_split_uploads;
    }
    pending_draw_count = 0;
    pending_idle_polls = 0;
    last_pending_draw_count = 0;
    if (uploads && commands && !SDL_SubmitGPUCommandBuffer(uploads))
        throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
    if (!commands) commands = uploads;
    const Uint64 submit_start = start ? SDL_GetTicksNS() : 0;
    if (start)
    {
        profile_fences.pass_ns += pass_end - start;
        profile_fences.upload_ns += submit_start - pass_end;
    }
    if (need_fence)
    {
        SDL_GPUFence* raw_fence = nullptr;
        // A release with no pending draws still follows earlier submissions.
        if (!commands && signal_queue)
        {
            raw_fence = signal_queue(device);
            if (!raw_fence) throw std::runtime_error(SDL_GetError());
            if (start)
            {
                ++profile_queue_signals;
                profile_fences.signal_ns += SDL_GetTicksNS() - submit_start;
            }
        }
        else
        {
            if (!commands) commands = SDL_AcquireGPUCommandBuffer(device);
            if (!commands) throw std::runtime_error(SDL_GetError());
            if (start && mark_submission)
            {
                const auto tag = purpose != SubmitPurpose::general ? purpose :
                    (!pending_visibility_reports.empty() ? SubmitPurpose::visibility : SubmitPurpose::semaphore);
                mark_submission(commands, Uint32(tag));
            }
            raw_fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
            if (start) profile_fences.submit_ns += SDL_GetTicksNS() - submit_start;
            if (!raw_fence) throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
        }
        auto shared = std::make_shared<SharedFence>(device, raw_fence);
        if (!pending_semaphores.empty())
        {
            semaphore_releases.push_back({shared, std::move(pending_semaphores)});
            pending_semaphores.clear();
            if (profile_end_ms)
                profile_fences.max_pending = (std::max)(profile_fences.max_pending, uint64_t(semaphore_releases.size()));
        }
        if (!pending_visibility_reports.empty())
        {
            for (auto& report : pending_visibility_reports)
            {
                report.fence = shared;
                visibility_reports.push_back(std::move(report));
            }
            pending_visibility_reports.clear();
            if (profile_end_ms)
                profile_visibility_depth = (std::max)(profile_visibility_depth, visibility_reports.size());
        }
        return shared;
    }
    if (commands && !SDL_SubmitGPUCommandBuffer(commands))
        throw std::runtime_error(std::string(SDL_GetError()) + " [last_gpu_pass=" + last_gpu_pass + "]");
    return nullptr;
}

void XboxGraphics::cancel_draws()
{
    if (strip_index_mapped)
    {
        if (strip_index_upload) SDL_UnmapGPUTransferBuffer(device, strip_index_upload);
        strip_index_mapped = nullptr;
    }
    argument_count = group_start = uploaded_arguments = 0;
    draw_table_count = uploaded_draw_table = 0;
    draw_lights_count = uploaded_draw_lights = 0;
    draw_lights_last_revision = 0;
    feedback_snapshot_target = nullptr;
    feedback_dirty_rects.clear();
    draw_table_mapped = nullptr;
    draw_lights_mapped = nullptr;
    if (mesh_mapped)
    {
        if (mesh_upload) SDL_UnmapGPUTransferBuffer(device, mesh_upload);
        mesh_mapped = nullptr;
    }
    end_mesh_pass();
    if (mesh_copy_pass) SDL_EndGPUCopyPass(mesh_copy_pass);
    if (mesh_upload_commands) SDL_CancelGPUCommandBuffer(mesh_upload_commands);
    mesh_copy_pass = nullptr;
    mesh_upload_commands = nullptr;
    static_upload_cursor = 0;
    if (pending_draws) SDL_CancelGPUCommandBuffer(pending_draws);
    pending_draws = nullptr;
    pending_draw_count = 0;
    pending_semaphores.clear();
    for (const auto& report : pending_visibility_reports)
    {
        if (report.buffer) SDL_ReleaseGPUTransferBuffer(device, report.buffer);
        for (auto* query : report.queries) SDL_ReleaseGPUTransferBuffer(device, query);
    }
    pending_visibility_reports.clear();
}

SDL_GPUCommandBuffer* XboxGraphics::draw_commands()
{
    feedback_snapshot_target = nullptr;
    feedback_dirty_rects.clear();
    next_pass_end_reason = 5;
    end_mesh_pass();
    if (!pending_draws) pending_draws = SDL_AcquireGPUCommandBuffer(device);
    if (!pending_draws) throw std::runtime_error(SDL_GetError());
    return pending_draws;
}

SDL_GPUCommandBuffer* XboxGraphics::acquire_commands()
{
    submit_draws();
    return SDL_AcquireGPUCommandBuffer(device);
}

unsigned XboxGraphics::target_scale(SDL_GPUTexture* target) const
{
    if (target == bound_color_texture) return bound_color_scale;
    const auto it = target_scales.find(target);
    return it == target_scales.end() ? 1 : it->second;
}

void XboxGraphics::cache_color_binding()
{
    if (color_target == bound_color_texture) return;
    bound_color_scale = target_scale(color_target);
    bound_color_texture = color_target;
    bound_color_revision = &texture_revisions[color_target];
}

SDL_Rect XboxGraphics::raster_rect(SDL_Rect guest, SDL_GPUTexture* target) const
{
    if (target && (target == active_dlss_scene_color || target == active_dlss_scene_depth) &&
        active_dlss_guest_w && active_dlss_guest_h && active_dlss_scene_w && active_dlss_scene_h)
    {
        const double sx = double(active_dlss_scene_w) / double(active_dlss_guest_w);
        const double sy = double(active_dlss_scene_h) / double(active_dlss_guest_h);
        const int x0 = std::clamp(int(std::floor(double(guest.x) * sx)), 0, int(active_dlss_scene_w));
        const int y0 = std::clamp(int(std::floor(double(guest.y) * sy)), 0, int(active_dlss_scene_h));
        const int x1 = std::clamp(int(std::ceil(double(guest.x + guest.w) * sx)), x0, int(active_dlss_scene_w));
        const int y1 = std::clamp(int(std::ceil(double(guest.y + guest.h) * sy)), y0, int(active_dlss_scene_h));
        return {x0, y0, x1 - x0, y1 - y0};
    }
    const int scale = int(target_scale(target));
    return {guest.x * scale, guest.y * scale, guest.w * scale, guest.h * scale};
}

std::vector<uint32_t> XboxGraphics::read_target(SDL_GPUTexture* texture, int width, int height, bool physical_bgra, unsigned words_per_pixel, unsigned x, unsigned y)
{
    // Screenshots and Xbox reference hashes use guest pixel coordinates.
    const unsigned scale = physical_bgra ? 1 : target_scale(texture);
    if (physical_bgra || scale > 1 || hdr_surfaces.count(texture))
    {
        SDL_GPUTextureCreateInfo desc{};
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
        desc.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = width;
        desc.height = height;
        desc.layer_count_or_depth = desc.num_levels = 1;
        const auto release = [this](SDL_GPUTexture* p) { SDL_ReleaseGPUTexture(device, p); };
        std::unique_ptr<SDL_GPUTexture, decltype(release)> snapshot(SDL_CreateGPUTexture(device, &desc), release);
        if (!snapshot) throw std::runtime_error(SDL_GetError());
        if (!copy_pipeline)
        {
            auto vs = sgt::render::load_shader(device, "fxaa", SDL_GPU_SHADERSTAGE_VERTEX, 0, 0);
            auto fs = sgt::render::load_shader(device, "xbox_copy", SDL_GPU_SHADERSTAGE_FRAGMENT, 1, 1);
            SDL_GPUColorTargetDescription target{};
            target.format = desc.format;
            SDL_GPUGraphicsPipelineCreateInfo info{};
            info.vertex_shader = vs.get();
            info.fragment_shader = fs.get();
            info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            info.target_info.color_target_descriptions = &target;
            info.target_info.num_color_targets = 1;
            copy_pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
            if (!copy_pipeline) throw std::runtime_error(SDL_GetError());
        }
        auto* command = draw_commands();
        SDL_GPUColorTargetInfo target{};
        target.texture = snapshot.get();
        target.load_op = SDL_GPU_LOADOP_DONT_CARE;
        target.store_op = SDL_GPU_STOREOP_STORE;
        auto* pass = SDL_BeginGPURenderPass(command, &target, 1, nullptr);
        if (!pass) throw std::runtime_error(SDL_GetError());
        SDL_BindGPUGraphicsPipeline(pass, copy_pipeline);
        const SDL_GPUTextureSamplerBinding binding{texture, point_sampler()};
        SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
        const float rect[4]{float(x * scale), float(y * scale), float(desc.width * scale), float(desc.height * scale)};
        SDL_PushGPUFragmentUniformData(command, 0, rect, sizeof(rect));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(pass);
        // Record the conversion and its download on the same ordered GPU list.
        return read_target(snapshot.get(), width, height);
    }
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = uint32_t(width * height * 4) * words_per_pixel;
    const auto release = [this](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(device, p); };
    std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> buffer(SDL_CreateGPUTransferBuffer(device, &info), release);
    if (!buffer) throw std::runtime_error(SDL_GetError());
    auto* command = draw_commands();
    auto* pass = SDL_BeginGPUCopyPass(command);
    if (!pass) throw std::runtime_error(SDL_GetError());
    SDL_GPUTextureRegion region{};
    region.texture = texture;
    region.x = x;
    region.y = y;
    region.w = width;
    region.h = height;
    region.d = 1;
    SDL_GPUTextureTransferInfo destination{};
    destination.transfer_buffer = buffer.get();
    SDL_DownloadFromGPUTexture(pass, &region, &destination);
    SDL_EndGPUCopyPass(pass);
    auto fence = submit_draws(true, SubmitPurpose::target_readback);
    const bool ready = SDL_WaitForGPUFences(device, true, &fence->fence, 1);
    if (!ready) throw std::runtime_error(SDL_GetError());
    const auto* pixels = static_cast<const uint32_t*>(SDL_MapGPUTransferBuffer(device, buffer.get(), false));
    if (!pixels) throw std::runtime_error(SDL_GetError());
    std::vector<uint32_t> result(pixels, pixels + size_t(width) * height * words_per_pixel);
    SDL_UnmapGPUTransferBuffer(device, buffer.get());
    return result;
}

void XboxGraphics::verify_target_color(SDL_GPUTexture* texture, int width, int height, uint32_t expected)
{
    const auto pixels = read_target(texture, width, height);
    if (!std::all_of(pixels.begin(), pixels.end(), [expected](uint32_t p) { return p == expected; }))
        throw std::runtime_error("GPU target pixels differ from the expected Xbox output");
}

void XboxGraphics::observe_logo_draw(Cpu& cpu)
{
    const auto object = cpu.r[1];
    if (cpu.rd32(0x5230d0) != 14 || cpu.rd32(object + 0x18) != 3) return;
    const auto stage = cpu.rd32(object + 0x1c);
    if (stage < checked_logos.size() && !checked_logos[stage]) pending_logo = int(stage);
}

void XboxGraphics::observe_menu_draw(Cpu& cpu)
{
    const auto menu = cpu.r[1];
    if (!verified_menu_frame && cpu.rd32(0x5230d0) == 14 &&
        cpu.rd32(menu + 0x10) == 5 && cpu.rd32(menu + 0x1c) == 1)
        pending_menu_frame = true;
}

void XboxGraphics::inspect_garage_scanout(std::vector<uint32_t> current, std::ostream& log)
{
    // A single bad game frame may appear in several successive scanouts.
    // Compare neighboring distinct images of the car and workshop.
    if (current != garage_middle)
    {
        if (!garage_previous.empty())
        {
            unsigned changed = 0;
            for (size_t i = 0; i < current.size(); ++i)
            {
                const auto a = garage_previous[i], b = garage_middle[i], c = current[i];
                if (a == b || b == c) continue;
                for (unsigned shift : {0u, 8u, 16u})
                {
                    const int first = (a >> shift) & 255, middle = (b >> shift) & 255, last = (c >> shift) & 255;
                    if (std::abs(middle - first) > 64 && std::abs(middle - last) > 64 && std::abs(first - last) < 16)
                    {
                        ++changed;
                        break;
                    }
                }
            }
            if (!garage_peak_frame || changed > garage_peak_pixels)
            {
                garage_peak_pixels = changed;
                garage_peak_frame = garage_middle_frame;
            }
        }
        garage_previous.swap(garage_middle);
        garage_middle.swap(current);
        garage_middle_frame = garage_scanouts;
        ++garage_distinct_frames;
    }
    if (garage_scanouts == 600)
        log << "My Garage inspected consecutive scanouts 30-600 (" << garage_distinct_frames
            << " distinct images): peak transient " << garage_peak_pixels << " of " << garage_car_region.w * garage_car_region.h
            << " pixels at frame " << garage_peak_frame << ".\n" << std::flush;
}

void XboxGraphics::set_display_mode(uint32_t mode, uint32_t format, uint32_t pitch, uint32_t address)
{
    // The SDK mode table at 0x213348 supplies these PAL60 640x480 modes.
    const auto raster = mode & ~0x10000000u;
    for (size_t i = 0; i < display_textures.size(); ++i)
    {
        if (raster == 0x08010119 && format == 0x12 && display_textures[i] &&
            surface_addresses[i] == address && surface_pitches[i] == pitch &&
            (surface_extents[i] & 0xffffff) == (479u << 12 | 639u))
        {
            programmed_scanout = display_textures[i];
            display_refresh_hz = 60;
            return;
        }
    }
    std::ostringstream message;
    message << "Unsupported Xbox display mode 0x" << std::hex << mode << ", format 0x" << format
            << ", pitch " << std::dec << pitch << ", buffer 0x" << std::hex << address;
    throw std::runtime_error(message.str());
}

void XboxGraphics::blank_scanout(bool blank)
{
    if (blank != scanout_blanked)
    {
        struct Blank { SDL_Renderer* renderer; SDL_Texture* image; bool ok = false; } request{renderer, blank ? nullptr : programmed_scanout};
        const auto clear = [](void* data) {
            auto& r = *static_cast<Blank*>(data);
            r.ok = SDL_SetRenderDrawColor(r.renderer, 0, 0, 0, 255) &&
                   SDL_RenderClear(r.renderer) && (!r.image || SDL_RenderTexture(r.renderer, r.image, nullptr, nullptr)) &&
                   SDL_RenderPresent(r.renderer);
        };
        if (!SDL_RunOnMainThread(clear, &request, true) || !request.ok)
            throw std::runtime_error("Unable to blank the Xbox video output");
    }
    scanout_blanked = blank;
}

void XboxGraphics::update_hdr_display()
{
    if (!hdr_output) return;
    const auto properties = SDL_GetRendererProperties(renderer);
    paper_white_nits = 80.f * (std::max)(1.f, SDL_GetFloatProperty(properties, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.f));
    display_headroom = (std::max)(1.f, SDL_GetFloatProperty(properties, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1.f));
}

void XboxGraphics::configure_frame_generation_for_present(bool scene_valid)
{
    if (!sgt::host::frame_generation::active())
    {
        fg_prepared_frame = false;
        return;
    }

    int sw = 0, sh = 0;
    bool hdr = false;
    int out_w = 0, out_h = 0;
    if (!scene_valid || !fg_prepared_frame || !fg_hudless_scene ||
        !sgt::host::frame_generation::swapchain_info(sw, sh, hdr) ||
        !SDL_GetRenderOutputSize(renderer, &out_w, &out_h) ||
        sw <= 0 || sh <= 0 || out_w != sw || out_h != sh)
    {
        sgt::host::frame_generation::end_frame(nullptr, SDL_Rect{0, 0, 0, 0}, false, 0.f);
        fg_prepared_frame = false;
        return;
    }

    // Lazily wrap the HUD-less 3D GPU texture into an SDL_Texture on the main thread.
    if (fg_hudless_display_src != fg_hudless_scene)
    {
        if (fg_hudless_display)
        {
            SDL_DestroyTexture(fg_hudless_display);
            fg_hudless_display = nullptr;
        }
        const auto props = SDL_CreateProperties();
        if (props &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) &&
            SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, fg_hudless_scene) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, float_scene ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_BGRA32) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, fg_hudless_w) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, fg_hudless_h))
        {
            fg_hudless_display = SDL_CreateTextureWithProperties(renderer, props);
        }
        if (props) SDL_DestroyProperties(props);
        if (fg_hudless_display)
        {
            SDL_SetTextureBlendMode(fg_hudless_display, SDL_BLENDMODE_NONE);
            fg_hudless_display_src = fg_hudless_scene;
        }
    }

    // Ensure swapchain-matched HUD-less render target (exact format & colorspace of swapchain).
    if (!fg_hudless_target || fg_target_w != sw || fg_target_h != sh || fg_target_hdr != hdr)
    {
        if (fg_hudless_target)
        {
            SDL_DestroyTexture(fg_hudless_target);
            fg_hudless_target = nullptr;
        }
        const auto props = SDL_CreateProperties();
        if (props &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_TARGET) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, hdr ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_BGRA32) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, hdr ? SDL_COLORSPACE_SRGB_LINEAR : SDL_COLORSPACE_SRGB) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, sw) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, sh))
        {
            fg_hudless_target = SDL_CreateTextureWithProperties(renderer, props);
        }
        if (props) SDL_DestroyProperties(props);
        if (fg_hudless_target)
        {
            SDL_SetTextureBlendMode(fg_hudless_target, SDL_BLENDMODE_NONE);
            fg_target_w = sw;
            fg_target_h = sh;
            fg_target_hdr = hdr;
        }
    }

    if (!fg_hudless_display || !fg_hudless_target)
    {
        sgt::host::frame_generation::end_frame(nullptr, SDL_Rect{0, 0, 0, 0}, false, 0.f);
        fg_prepared_frame = false;
        return;
    }

    SDL_FRect frect{0.f, 0.f, float(sw), float(sh)};
    SDL_GetRenderLogicalPresentationRect(renderer, &frect);
    if (frect.w <= 0.f || frect.h <= 0.f)
    {
        frect = {0.f, 0.f, float(sw), float(sh)};
    }

    SDL_SetRenderTarget(renderer, fg_hudless_target);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    SDL_RenderTexture(renderer, fg_hudless_display, nullptr, &frect);
    SDL_SetRenderTarget(renderer, nullptr);

    SDL_Rect gen_rect{};
    gen_rect.x = std::clamp(int(std::lround(frect.x)), 0, sw);
    gen_rect.y = std::clamp(int(std::lround(frect.y)), 0, sh);
    gen_rect.w = std::clamp(int(std::lround(frect.w)), 0, sw - gen_rect.x);
    gen_rect.h = std::clamp(int(std::lround(frect.h)), 0, sh - gen_rect.y);

    const auto props = SDL_GetRendererProperties(renderer);
    const float sdr_white = SDL_GetFloatProperty(props, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1.f);
    const float headroom = SDL_GetFloatProperty(props, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1.f);
    const float max_nits = hdr ? (sdr_white * 80.f * headroom) : 250.f;

    auto* hudless_gpu = static_cast<SDL_GPUTexture*>(
        SDL_GetPointerProperty(SDL_GetTextureProperties(fg_hudless_target), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
    sgt::host::frame_generation::end_frame(hudless_gpu, gen_rect, true, max_nits);
    fg_prepared_frame = false;
}

void XboxGraphics::present(Cpu& cpu, uint32_t address, std::ostream& log)
{
    finish_mirror();
    submit_draws();
    if (!semaphore_releases.empty() || !visibility_reports.empty())
        retire_semaphores(cpu, log, false);
    size_t slot = 0;
    while (slot < display_textures.size() && surface_addresses[slot] != address) ++slot;
    if (flip_pending || slot == display_textures.size() || !display_textures[slot])
        cpu.stop(cpu.eip, "Unknown Xbox scanout surface");
    programmed_scanout = display_textures[slot];
    const bool previous_motion_blur = use_motion_blur;
    const bool frame_is_3d = current_camera.valid && !scanout_blanked;
    const bool was_interp_recording = interp_recording_active();
    const bool skip_invalidated_frame = !was_interp_recording && interp.enabled && interp.skip_until_present;
    bool presented = false;
    if (was_interp_recording)
    {
        if (interp.photo_recording_frame)
        {
            std::unique_ptr<XboxFrameRecording> photo_rec = std::move(interp.current);
            interp.photo_recording_frame = false;
            if (interp.photo_active && interp.photo_rerender_in_flight)
            {
                interp.photo_rerender_in_flight = false;
                if (photo_rec)
                {
                    if (frame_is_3d)
                    {
                        populate_interp_frame_metadata(*photo_rec, surfaces[slot]);
                        photo_rec->photo_guest_cam_applied = interp.photo_guest_cam_applied;
                        if (interp.photo_rec)
                        {
                            interp.pool.push_back(std::move(interp.photo_rec));
                        }
                        interp.photo_rec = std::move(photo_rec);
                        interp.photo_rec->uploaded = false;
                    }
                    else
                    {
                        interp.pool.push_back(std::move(photo_rec));
                    }
                }
                interp.photo_has_rendered_cam = true;
                interp.photo_rendered_view = interp.photo_requested_view;
                interp.photo_rendered_proj = interp.photo_requested_proj;
                drive_photo_mode_loop(cpu, log, true);
                if (!interp.photo_active)
                {
                    interp.scene_active = interp.enabled && frame_is_3d;
                    if (interp.enabled && interp.scene_active && !interp.current)
                    {
                        begin_interp_recording();
                    }
                }
            }
            else
            {
                interp.scene_active = interp.enabled && frame_is_3d;
                if (photo_rec)
                {
                    if (frame_is_3d && photo_mode)
                    {
                        populate_interp_frame_metadata(*photo_rec, surfaces[slot]);
                        begin_photo_mode_session(cpu, std::move(photo_rec), log);
                    }
                    else
                    {
                        interp.pool.push_back(std::move(photo_rec));
                    }
                }
                if (!interp.photo_active && interp.enabled && interp.scene_active && !interp.current)
                {
                    begin_interp_recording();
                }
            }
        }
        else
        {
            finish_interp_recording(surfaces[slot], log, frame_is_3d);
            if (photo_mode && photo_mode->consume_enter_request() && frame_is_3d && !interp.ready.empty())
            {
                std::unique_ptr<XboxFrameRecording> photo_rec = std::move(interp.ready.back());
                interp.ready.pop_back();
                begin_photo_mode_session(cpu, std::move(photo_rec), log);
            }
            if (!interp.photo_active && interp.enabled && interp.scene_active && !interp.current)
            {
                begin_interp_recording();
            }
        }
        draw_unused_catalog_name = false;
        refresh_sprite_offsets(cpu);
        presented = true;
    }
    else if (skip_invalidated_frame)
    {
        interp.skip_until_present = false;
        interp.scene_active = frame_is_3d;
        if (interp.scene_active)
            begin_interp_recording();
        draw_unused_catalog_name = false;
        refresh_sprite_offsets(cpu);
        presented = true;
    }
    else
    {
    struct Frame
    {
        SDL_Renderer* renderer;
        SDL_Texture* texture;
        sgt::host::FrameStats& stats;
        Uint64 guest_cpu;
        Uint64& next_present;
        unsigned& previous_limit;
        int& observed_vsync;
        std::ostream& log;
        bool& anisotropic_filtering;
        bool& mirror;
        bool& road_paint;
        bool& pbr;
        bool& hd_textures;
        bool& headlight;
        bool& live_reflections;
        bool& track_lighting;
        bool& fxaa;
        bool& tonemap;
        bool& cas;
        bool& bloom;
        bool& exposure;
        bool& motion_blur;
        bool& dof;
        bool& ssr;
        bool& ssgi;
        bool& rtgi;
        bool& shafts;
        bool& gtao;
        bool& ao_bent_normals;
        float& ao_radius;
        float& ao_intensity;
        bool& shadows;
        sgt::host::OcclusionSettings& shadow_settings;
        Uint64& next_shadow_settings;
        XboxGraphics& graphics;
        const char* hdr_capture;
        bool probe_pixels = false;
        uint64_t probe_frame_index = 0;
        int xbox_probe_non_black = -1;
        int xbox_probe_total = 0;
        uint32_t xbox_probe_sample = 0;
        bool presented = false;
        std::string error;
    } frame{renderer, scanout_blanked ? nullptr : display_textures[slot], frame_stats, sgt::host::FrameStats::cpu_time(),
            next_present, previous_frame_limit, observed_vsync, log, anisotropic_filtering, use_mirror, use_road_paint, use_pbr, use_hd_textures, use_projector, live_reflections, use_track_lighting, use_fxaa, use_tonemap, use_cas, use_bloom, use_exposure, use_motion_blur, use_dof, use_ssr, use_ssgi, use_rtgi, use_shafts, use_gtao, ao_bent_normals, ao_radius, ao_intensity, use_shadows, shadow_settings, next_shadow_settings, *this, race_capture_frame == 1 ? hdr_capture : nullptr};
    if (!scanout_blanked && surfaces[slot] &&
        (presented_frame_count == 60 || presented_frame_count == 180 || presented_frame_count == 360))
    {
        const auto extent = surface_extents[slot];
        const int sw = int((extent & 4095) + 1);
        const int sh = int(((extent >> 12) & 4095) + 1);
        if (sw > 0 && sh > 0)
        {
            const auto patch = read_target(surfaces[slot], sw, sh, false, 1, 0, 0);
            int non_black = 0;
            uint32_t sample_px = 0;
            for (uint32_t px : patch)
            {
                if ((px & 0x00ffffffu) != 0)
                {
                    ++non_black;
                    if (!sample_px) sample_px = px;
                }
            }
            frame.probe_pixels = true;
            frame.probe_frame_index = presented_frame_count;
            frame.xbox_probe_non_black = non_black;
            frame.xbox_probe_total = int(patch.size());
            frame.xbox_probe_sample = sample_px;
        }
    }
    const auto display = [](void* data)
    {
        auto& f = *static_cast<Frame*>(data);
        static const bool verify_display = SDL_getenv("SGT_VERIFY_DISPLAY") != nullptr;
        static const bool verify_gameplay_camera = SDL_getenv("SGT_VERIFY_GAMEPLAY_CAMERA") != nullptr;
        const auto settings_time = SDL_GetTicksNS();
        if (f.next_shadow_settings == 0 || settings_time >= f.next_shadow_settings)
        {
            f.next_shadow_settings = settings_time + 100000000;
            f.graphics.update_hdr_display();
            sgt::host::poll_graphics_settings(f.renderer);
            f.graphics.active_camera_aspect.store(sgt::host::renderer_camera_aspect(f.renderer), std::memory_order_relaxed);
            f.graphics.active_speedometer_mph.store(sgt::host::renderer_speedometer_mph(f.renderer), std::memory_order_relaxed);
            f.mirror = sgt::host::renderer_graphics_upgrades(f.renderer);
            f.graphics.high_quality_fonts = SDL_GetBooleanProperty(SDL_GetRendererProperties(f.renderer), "sgt.high_quality_fonts", true);
            f.anisotropic_filtering = sgt::host::renderer_anisotropic_filtering(f.renderer);
            f.graphics.playstation_prompts = sgt::host::active_prompt_style == sgt::host::PromptStyle::playstation &&
                                             sgt::host::renderer_qol(f.renderer, "modern_controls") &&
                                             sgt::host::renderer_qol(f.renderer, "ps5_controller_prompts");
            f.road_paint = sgt::host::renderer_qol(f.renderer, "grounded_road_markings");
            f.pbr = sgt::host::renderer_pbr(f.renderer);
            {
                bool hd_on = sgt::host::renderer_hd_textures(f.renderer);
                if (const char* env_hd = SDL_getenv("SGT_HD_TEXTURES"); env_hd && *env_hd)
                    hd_on = env_hd[0] != '0';
                f.hd_textures = hd_on;
            }
            f.ssr = sgt::host::renderer_ssr(f.renderer);
            f.ssgi = sgt::host::renderer_ssgi(f.renderer);
            {
                bool rtgi_on = sgt::host::renderer_path_traced_gi(f.renderer);
                if (const char* env_rtgi = SDL_getenv("SGT_PATH_TRACED_GI"); env_rtgi && *env_rtgi)
                    rtgi_on = env_rtgi[0] != '0';
                f.rtgi = rtgi_on;
                if (rtgi_on) f.ssr = false;
            }
            f.shafts = sgt::host::renderer_volumetric_lighting(f.renderer);
            f.gtao = sgt::host::renderer_gtao(f.renderer);
            f.shadows = sgt::host::renderer_shadows(f.renderer);
            if (f.shadows)
                f.shadow_settings = sgt::host::renderer_occlusion_settings(f.renderer);
            if (f.gtao)
            {
                const auto props = SDL_GetRendererProperties(f.renderer);
                const sgt::host::OcclusionSettings defaults;
                f.ao_bent_normals = SDL_GetBooleanProperty(props, "sgt.gtao_bent_normals", defaults.gtao_bent_normals);
                f.ao_radius = SDL_GetFloatProperty(props, "sgt.gtao_radius", defaults.gtao_radius);
                f.ao_intensity = SDL_GetFloatProperty(props, "sgt.gtao_intensity", defaults.gtao_intensity);
            }
            f.live_reflections = !f.mirror || sgt::host::renderer_dynamic_reflections(f.renderer);
            f.headlight = !f.mirror || sgt::host::renderer_headlight_illumination(f.renderer);
            f.track_lighting = sgt::host::renderer_track_lighting(f.renderer);
            f.fxaa = sgt::host::renderer_fxaa(f.renderer);
            f.tonemap = sgt::host::renderer_gt7_tonemapping(f.renderer);
            f.cas = sgt::host::renderer_cas(f.renderer);
            f.motion_blur = sgt::host::renderer_motion_blur(f.renderer);
            f.dof = sgt::host::renderer_depth_of_field(f.renderer);
            f.bloom = sgt::host::renderer_bloom(f.renderer);
            f.exposure = sgt::host::renderer_auto_exposure(f.renderer);
            const auto limit = sgt::host::renderer_race_frame_limit(f.renderer);
            if (limit != f.previous_limit)
            {
                f.next_present = 0;
                f.previous_limit = limit;
            }
            f.graphics.update_interpolation_policy(true, &f.log);
        }
        if (f.graphics.prompt_asset_id)
        {
            if (verify_gameplay_camera)
                f.log << "Original Xbox sprite " << f.graphics.prompt_asset_id << " bound the native PlayStation button texture.\n" << std::flush;
            f.graphics.prompt_asset_id = 0;
        }
        const auto limit = f.previous_limit;
        if (verify_display)
        {
            int interval;
            if (!SDL_GetRenderVSync(f.renderer, &interval))
            {
                f.error = SDL_GetError();
                return;
            }
            if (interval != f.observed_vsync)
            {
                if (sgt::host::renderer_hdr(f.renderer) && SDL_GetBooleanProperty(
                        SDL_GetRendererProperties(f.renderer), SDL_PROP_RENDERER_HDR_ENABLED_BOOLEAN, false))
                    f.log << "SDL active HDR display output.\n";
                else if (!sgt::host::renderer_hdr(f.renderer))
                    f.log << "SDL active SDR display output.\n";
                f.log << "SDL presentation VSync interval " << interval << ".\n" << std::flush;
                f.observed_vsync = interval;
            }
        }
        const auto now = settings_time;
        // Allow small scheduling jitter so exact divisors of 60 Hz (30, 45, 60) do not drop frames.
        constexpr Uint64 jitter_ns = 2000000ull;
        if (limit && now + jitter_ns < f.next_present) return;
        if (limit)
        {
            const auto interval = Uint64(1000000000) / limit;
            if (!f.next_present || now >= f.next_present + interval)
                f.next_present = now + interval;
            else
                f.next_present += interval;
        }
        if (f.texture)
        {
            if (!SDL_RenderTexture(f.renderer, f.texture, nullptr, nullptr))
            {
                f.error = SDL_GetError();
                return;
            }
        }
        else if (!SDL_SetRenderDrawColor(f.renderer, 0, 0, 0, 255) || !SDL_RenderClear(f.renderer))
        {
            f.error = SDL_GetError();
            return;
        }
        const XboxQolOverlay qol_ov = f.graphics.qol ? f.graphics.qol->overlay_snapshot() : XboxQolOverlay{};
        const uint8_t ov_alpha = static_cast<uint8_t>(std::clamp(std::lround(qol_ov.ui_alpha * 255.f), 0l, 255l));
        const std::string_view caption = f.graphics.draw_unused_catalog_name ? "Unreleased & unfinished" :
                                         !f.graphics.backup_hint.empty() ? std::string_view(f.graphics.backup_hint) :
                                         std::string_view(qol_ov.hint);
        if (ov_alpha > 2 && (!caption.empty() || !qol_ov.garage_bar.empty() || qol_ov.comparison.visible || qol_ov.parts_preview.visible))
        {
            SDL_Rect safe{};
            SDL_GetRenderSafeArea(f.renderer, &safe);
            SDL_SetRenderDrawBlendMode(f.renderer, SDL_BLENDMODE_BLEND);
            const auto fill_alpha = [&](uint8_t a) -> uint8_t {
                return static_cast<uint8_t>((unsigned(a) * ov_alpha) / 255u);
            };
            float qol_hint_left = 1e9f;
            if (!caption.empty())
            {
                const bool is_qol_hint = !f.graphics.draw_unused_catalog_name && f.graphics.backup_hint.empty();
                const float w = float(caption.size() * 8 + 14);
                const float x = is_qol_hint ? (std::max)(float(safe.x) + 12.f, float(safe.x + safe.w) - w - 12.f)
                                            : float(safe.x) + 12.f;
                const float y = is_qol_hint ? float(safe.y) + 15.f : float(safe.y + safe.h) - 28.f;
                if (is_qol_hint) qol_hint_left = x;
                SDL_FRect backing{x, y - 5.f, w, 20.f};
                SDL_SetRenderDrawColor(f.renderer, 12, 16, 24, fill_alpha(215));
                SDL_RenderFillRect(f.renderer, &backing);
                SDL_SetRenderDrawColor(f.renderer, 72, 92, 124, fill_alpha(180));
                SDL_RenderRect(f.renderer, &backing);
                SDL_SetRenderDrawColor(f.renderer, 255, 255, 255, ov_alpha);
                SDL_RenderDebugText(f.renderer, x + 7.f, y, caption.data());
            }
            if (!qol_ov.garage_bar.empty())
            {
                const float x = float(safe.x) + 12.f;
                const float bar_w = float(qol_ov.garage_bar.size() * 8 + 16);
                const float y = (x + bar_w + 8.f > qol_hint_left) ? (float(safe.y) + 36.f) : (float(safe.y) + 12.f);
                SDL_FRect bar{x, y, bar_w, 22.f};
                SDL_SetRenderDrawColor(f.renderer, 12, 16, 24, fill_alpha(220));
                SDL_RenderFillRect(f.renderer, &bar);
                if (qol_ov.garage_favourite)
                    SDL_SetRenderDrawColor(f.renderer, 245, 200, 70, fill_alpha(220));
                else
                    SDL_SetRenderDrawColor(f.renderer, 80, 115, 165, fill_alpha(190));
                SDL_RenderRect(f.renderer, &bar);
                SDL_SetRenderDrawColor(f.renderer, 255, 255, 255, ov_alpha);
                SDL_RenderDebugText(f.renderer, x + 8.f, y + 7.f, qol_ov.garage_bar.c_str());
            }
            if (qol_ov.comparison.visible)
            {
                const auto& cmp = qol_ov.comparison;
                const auto drive_str = [](uint8_t d) -> const char* {
                    switch (d)
                    {
                    case 0: return "FF";
                    case 1: return "FR";
                    case 2: return "MR";
                    case 3: return "4WD";
                    case 4: return "RR";
                    default: return "---";
                    }
                };
                const float w = 276.f, h = 98.f;
                const float x = float(safe.x + safe.w) - w - 14.f;
                const float y = float(safe.y) + 102.f;
                SDL_FRect card{x, y, w, h};
                SDL_SetRenderDrawColor(f.renderer, 12, 16, 24, fill_alpha(220));
                SDL_RenderFillRect(f.renderer, &card);
                SDL_SetRenderDrawColor(f.renderer, 86, 124, 178, fill_alpha(200));
                SDL_RenderRect(f.renderer, &card);
                SDL_SetRenderDrawColor(f.renderer, 160, 198, 255, ov_alpha);
                SDL_RenderDebugText(f.renderer, x + 10.f, y + 8.f, "VS ACTIVE CAR");

                const auto draw_row = [&](float ry, const char* label, const std::string& val, const std::string& delta, int sign) {
                    SDL_SetRenderDrawColor(f.renderer, 190, 200, 215, ov_alpha);
                    SDL_RenderDebugText(f.renderer, x + 10.f, ry, label);
                    SDL_SetRenderDrawColor(f.renderer, 255, 255, 255, ov_alpha);
                    SDL_RenderDebugText(f.renderer, x + 76.f, ry, val.c_str());
                    if (sign > 0) SDL_SetRenderDrawColor(f.renderer, 110, 235, 130, ov_alpha);
                    else if (sign < 0) SDL_SetRenderDrawColor(f.renderer, 245, 110, 110, ov_alpha);
                    else SDL_SetRenderDrawColor(f.renderer, 175, 185, 200, ov_alpha);
                    SDL_RenderDebugText(f.renderer, x + 180.f, ry, delta.c_str());
                };

                const int dp = cmp.shop_power - cmp.active_power;
                const int dt = cmp.shop_torque_tenths - cmp.active_torque_tenths;
                const int dw = cmp.shop_weight - cmp.active_weight;
                const auto fmt_signed = [](int v) -> std::string {
                    if (v > 0) return "+" + std::to_string(v);
                    if (v < 0) return std::to_string(v);
                    return "0";
                };
                const auto fmt_tenths = [](int t, bool force_plus) -> std::string {
                    const int a = std::abs(t);
                    std::string s = std::to_string(a / 10) + "." + std::to_string(a % 10);
                    if (t < 0) return "-" + s;
                    if (force_plus && t > 0) return "+" + s;
                    return s;
                };
                draw_row(y + 26.f, "POWER", std::to_string(cmp.shop_power) + (cmp.is_ps_unit ? " PS" : " HP"),
                         "(" + fmt_signed(dp) + ")", dp > 0 ? 1 : dp < 0 ? -1 : 0);
                draw_row(y + 44.f, "TORQUE", fmt_tenths(cmp.shop_torque_tenths, false) + (cmp.is_lbft_unit ? " lb-ft" : " kgm"),
                         "(" + fmt_tenths(dt, true) + ")", dt > 0 ? 1 : dt < 0 ? -1 : 0);
                draw_row(y + 62.f, "WEIGHT", std::to_string(cmp.shop_weight) + " kg",
                         "(" + fmt_signed(dw) + ")", dw < 0 ? 1 : dw > 0 ? -1 : 0);
                draw_row(y + 80.f, "DRIVE", drive_str(cmp.shop_drive),
                         std::string("vs ") + drive_str(cmp.active_drive), 0);
            }
            if (qol_ov.parts_preview.visible)
            {
                draw_parts_shop_overlay(f.renderer, qol_ov, ov_alpha);
            }
        }
        if (f.graphics.paint_studio)
        {
            f.graphics.paint_studio->draw_overlay(f.renderer, f.graphics.is_photo_active());
        }
        if (f.hdr_capture && f.texture)
        {
            // Read the composed floating-point SDL backbuffer, including the HUD.
            // PFM stores bottom-up, little-endian linear RGB relative to SDR white.
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> pixels(
                SDL_RenderReadPixels(f.renderer, nullptr), SDL_DestroySurface);
            if (!pixels || pixels->format != SDL_PIXELFORMAT_RGBA64_FLOAT)
            {
                f.error = "HDR capture requires an RGBA16F backbuffer";
                return;
            }
            const auto props = SDL_GetRendererProperties(f.renderer);
            const float white = SDL_GetFloatProperty(props, SDL_PROP_RENDERER_SDR_WHITE_POINT_FLOAT, 1);
            std::ofstream file(std::filesystem::u8path(f.hdr_capture), std::ios::binary);
            file << "PF\n" << pixels->w << " " << pixels->h << "\n-1.0\n";
            std::vector<float> row(size_t(pixels->w) * 3);
            unsigned highlights = 0;
            float peak = 0;
            for (int y = pixels->h - 1; y >= 0; --y)
            {
                const auto* src = reinterpret_cast<const uint16_t*>(
                    static_cast<const uint8_t*>(pixels->pixels) + size_t(y) * pixels->pitch);
                for (int x = 0; x < pixels->w; ++x)
                {
                    auto* rgb = row.data() + 3*x;
                    for (int c = 0; c < 3; ++c)
                        rgb[c] = DirectX::PackedVector::XMConvertHalfToFloat(src[4*x+c]) / white;
                    const float luma = .2126f*rgb[0] + .7152f*rgb[1] + .0722f*rgb[2];
                    peak = (std::max)(peak, luma);
                    highlights += luma > 1.01f;
                }
                file.write(reinterpret_cast<const char*>(row.data()), row.size() * sizeof(float));
            }
            file.close();
            if (!file) { f.error = "Cannot save HDR race capture"; return; }
            f.log << "HDR race backbuffer: " << highlights << " pixels above SDR white, peak "
                  << peak << " x SDR white (" << white * 80 << " nits), display headroom "
                  << SDL_GetFloatProperty(props, SDL_PROP_RENDERER_HDR_HEADROOM_FLOAT, 1) << ".\n" << std::flush;

        }
        if (f.probe_pixels && f.texture)
        {
            int out_w = 0, out_h = 0;
            SDL_GetCurrentRenderOutputSize(f.renderer, &out_w, &out_h);
            const int rw = (std::min)(512, out_w) & ~63;
            const int rh = (std::min)(256, out_h);
            const auto dev_props = SDL_GetGPUDeviceProperties(f.graphics.device);
            if (rw > 0 && rh > 0)
            {
                const SDL_Rect rect{(out_w - rw) / 2, (out_h - rh) / 2, rw, rh};
                std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> snap(
                    SDL_RenderReadPixels(f.renderer, &rect), SDL_DestroySurface);
                if (!snap)
                {
                    f.log << "Frame " << f.probe_frame_index << " pixel probe: xbox_surface="
                          << f.xbox_probe_non_black << "/" << f.xbox_probe_total
                          << " (sample=0x" << std::hex << f.xbox_probe_sample << std::dec
                          << "), sdl_backbuffer=READ_FAILED (" << SDL_GetError()
                          << "), out=" << out_w << "x" << out_h
                          << ", present_ok=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_ok", 0)
                          << ", present_fail=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_fail", 0)
                          << ", last_hr=0x" << std::hex << SDL_GetNumberProperty(dev_props, "sgt.d3d12.last_present_hr", 0) << std::dec
                          << ", upload_realigns=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_realigns", 0)
                          << ", upload_directs=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_directs", 0)
                          << ".\n" << std::flush;
                }
                else
                {
                    int non_black = 0;
                    const int total = snap->w * snap->h;
                    if (snap->format == SDL_PIXELFORMAT_RGBA64_FLOAT)
                    {
                        for (int y = 0; y < snap->h; ++y)
                        {
                            const auto* row = reinterpret_cast<const uint16_t*>(
                                static_cast<const uint8_t*>(snap->pixels) + size_t(y) * snap->pitch);
                            for (int x = 0; x < snap->w; ++x)
                            {
                                if (((row[4 * x] | row[4 * x + 1] | row[4 * x + 2]) & 0x7fffu) != 0)
                                    ++non_black;
                            }
                        }
                    }
                    else if (SDL_BYTESPERPIXEL(snap->format) == 4)
                    {
                        for (int y = 0; y < snap->h; ++y)
                        {
                            const auto* row = reinterpret_cast<const uint32_t*>(
                                static_cast<const uint8_t*>(snap->pixels) + size_t(y) * snap->pitch);
                            for (int x = 0; x < snap->w; ++x)
                            {
                                if ((row[x] & 0x00ffffffu) != 0)
                                    ++non_black;
                            }
                        }
                    }
                    f.log << "Frame " << f.probe_frame_index << " pixel probe: xbox_surface="
                          << f.xbox_probe_non_black << "/" << f.xbox_probe_total
                          << " (sample=0x" << std::hex << f.xbox_probe_sample << std::dec
                          << "), sdl_backbuffer=" << non_black << "/" << total
                          << " (fmt=" << SDL_GetPixelFormatName(snap->format)
                          << ", out=" << out_w << "x" << out_h
                          << ", present_ok=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_ok", 0)
                          << ", present_fail=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.present_fail", 0)
                          << ", last_hr=0x" << std::hex << SDL_GetNumberProperty(dev_props, "sgt.d3d12.last_present_hr", 0) << std::dec
                          << ", upload_realigns=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_realigns", 0)
                          << ", upload_directs=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.upload_directs", 0)
                          << ").\n" << std::flush;
                }
            }
        }
        sgt::host::capture_requested_photo(f.renderer);
        f.graphics.configure_frame_generation_for_present(f.texture != nullptr);
        if (!SDL_RenderPresent(f.renderer))
            f.error = SDL_GetError();
        else
        {
            f.presented = true;
            f.stats.presented(f.guest_cpu, f.graphics.completed_draw_count, f.graphics.car_submission_count);
        }
    };
    if (!SDL_RunOnMainThread(display, &frame, true)) throw std::runtime_error(SDL_GetError());
    if (use_mirror != prev_use_mirror)
    {
        prev_use_mirror = use_mirror;
        if (!use_mirror)
        {
            release_enhanced_resources();
        }
    }
    if (profiling_grid && frame_stats.profile_finished())
    {
        profiling_grid = false;
        begin_race_profile();
    }
    draw_unused_catalog_name = false;
    refresh_sprite_offsets(cpu);
    if (!frame.error.empty()) throw std::runtime_error("Presenting Xbox scanout: " + frame.error);
    presented = frame.presented;
    if (presented) ++presented_frame_count;
    if (interp.enabled && frame_is_3d && presented)
    {
        interp.scene_active = true;
        begin_interp_recording();
    }
    else if (photo_mode && photo_mode->consume_enter_request())
    {
        if (frame_is_3d && presented && !local_grid_players)
        {
            interp.photo_recording_frame = true;
            interp.scene_active = true;
            begin_interp_recording();
        }
    }
    if (local_grid_players && presented)
    {
        if (scanout_blanked) throw std::runtime_error("Split-screen race scanout is blanked");
        const int columns = local_grid_players == 2 ? 1 : 2;
        const auto extent = surface_extents[slot];
        const int width = int((extent & 4095) + 1) / columns;
        const int height = int(((extent >> 12) & 4095) + 1) / 2;
        bool visible = true;
        for (int i = 0; i < columns * 2; ++i)
        {
            const auto region = read_target(surfaces[slot], width / 2, height / 2, false, 1,
                width * (i % columns) + width / 4, height * (i / columns) + height / 4);
            const auto different = std::count_if(region.begin(), region.end(), [&](uint32_t p) {
                return ((p ^ region.front()) & 0xffffff) != 0;
            });
            visible &= different > int(region.size() / 8);
        }
        local_grid_frames = visible ? local_grid_frames + 1 : 0;
        if (local_grid_frames == 2)
        {
            log << "Split-screen scanout showed " << columns * 2 << " populated views after GO.\n" << std::flush;
            local_grid_players = 0;
        }
    }
    }
    if (!use_gtao)
    {
        ao_frame = 0;
        ao_apply.verified = verified_parked_ao = false;
    }
    if (!use_ssgi && !use_rtgi)
    {
        ssgi_frame = 0;
        rtgi_frame = 0;
        ssgi_apply.verified = false;
    }
    if (!use_rtgi)
    {
        rtgi_frame = 0;
        rtgi_history_valid = false;
    }
    if (!use_ssr)
    {
        ssr_frame = 0;
        ssr_history_frame = 0;
        if (xbox_ssr) xbox_ssr->reset();
    }
    if (check_geometry && previous_motion_blur != use_motion_blur)
    {
        camera_blur.verified = false;
        log << "Race camera motion blur switched " << (use_motion_blur ? "on" : "off") << ".\n" << std::flush;
    }
    ++guest_frame;
    scene_depths.clear();
    filtered_scene_source = nullptr;
    filtered_scene_output = nullptr;
    shadow_casters.clear();
    shadow_casters_target = nullptr;
    rt_dynamic_mesh.positions.clear();
    rt_dynamic_mesh.indices.clear();
    rt_dynamic_mesh.tri_attrs.clear();
    rt_dynamic_target = nullptr;
    split_shadow_viewports.clear();
    last_split_stage_slot = 0;
    // Wrap dynamic vertex/index ring buffers cleanly between frames before they cross
    // half capacity so shadow casters recorded early in a frame are never invalidated mid-frame.
    if (!mesh_mapped && mesh_capacity && mesh_cursor > mesh_capacity / 2u)
    {
        mesh_cursor = 0;
        ++mesh_generation;
    }
    if (!strip_index_mapped && strip_index_cursor > 256u * 1024u)
    {
        strip_index_cursor = 0;
        ++strip_index_generation;
    }
    frame_mirror_view = {};
    pending_dof = {};
    modern_dof_applied = false;
    player_car_dof_z = 0.f;
    player_car_dof_target = nullptr;
    cached_color_target = nullptr;
    cached_color_target_depth_ready = false;
    baseline_source = baseline_depth = nullptr;
    ssr_surface_source = ssr_surface_depth = nullptr;
    velocity_source = velocity_depth = nullptr;
    previous_camera = current_camera;
    current_camera.valid = camera_moved = camera_continuous = false;
    previous_jitter_ndc = current_jitter_ndc;
    current_jitter = {};
    current_jitter_ndc = {};
    previous_vp980 = current_vp980;
    previous_viewport_offset = current_viewport_offset;
    previous_size_scale = current_size_scale;
    previous_raster_origin = current_raster_origin;
    previous_vp980_valid = current_vp980_valid;
    current_vp980_valid = static_prev_clip_valid = false;
    std::swap(prev_draw_transforms, curr_draw_transforms);
    prev_motion_epoch = curr_motion_epoch;
    ++curr_motion_epoch;
    prev_car_worlds = curr_car_worlds;
    curr_car_worlds = {};
    frame_wheel_hubs = {};
    deferred_car_meshes = {};
    end_deferred_car_material();
    previous_headlights = sampled_headlights;
    sampled_headlights = {};
    frame_headlights = {};
    flush_deferred_textures(false);
    const char* preview_capture = nullptr;
    if (verified_reflections && preview_scanouts < 16 && ++preview_scanouts == 16)
        preview_capture = SDL_getenv("SGT_CAPTURE_PREVIEW_PPM");
    if (presented) ++reflection_frame;
    if (garage_capture && presented) ++garage_scanouts;
    const bool capture_hub = career_hub_capture && presented && ++career_hub_scanouts >= 30;
    const bool capture_garage = garage_capture && presented &&
        (garage_scanouts % 30 == 0 || (garage_scanouts > 30 && garage_scanouts < 60) ||
         (garage_scanouts > 360 && garage_scanouts < 390));
    const bool inspect_garage = garage_capture && presented && garage_scanouts >= 30;
    const auto read_garage_region = [&] {
        const auto& r = garage_car_region;
        return read_target(surfaces[slot], r.w, r.h, false, 1, r.x, r.y);
    };
    if (inspect_garage && !capture_garage) inspect_garage_scanout(read_garage_region(), log);
    const bool capture_due = (race_capture || hdr_capture) && presented && !scanout_blanked &&
        (race_capture_frame > 1 ? (--race_capture_frame, false) : true);
    const bool capture_race = capture_due && race_capture;
    if (capture_due) hdr_capture = nullptr;
    if (capture_race || capture_hub || capture_garage || pending_logo >= 0 || pending_movie_frame || pending_font_frame || pending_menu_frame || (pending_result_frame && presented) || preview_capture ||
        (logged_textured_draw && !verified_visible_scanout && check_gpu_clear))
    {
        const auto header = cpu.rd32(0x214f90 + 0x1a18);
        const auto extent = cpu.rd32(header + 16);
        const int width = (extent & 0xfff) + 1, height = ((extent >> 12) & 0xfff) + 1;
        auto pixels = read_target(surfaces[slot], width, height);
        if (capture_race)
        {
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> image(
                SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_XRGB8888,
                                      pixels.data(), width * 4), SDL_DestroySurface);
            if (!image || !SDL_SavePNG(image.get(), race_capture))
                throw std::runtime_error(std::string("Cannot save race scanout: ") + SDL_GetError());
            race_capture = nullptr;
            log << "Saved race scanout.\n" << std::flush;
        }
        if (capture_garage)
        {
            if (width != 640 || height != 480) throw std::runtime_error("Unexpected My Garage scanout extent");
            const auto& r = garage_car_region;
            std::vector<uint32_t> region(r.w * r.h);
            for (int y = 0; y < r.h; ++y)
                std::copy_n(&pixels[(r.y + y) * width + r.x], r.w, &region[y * r.w]);
            if (garage_scanouts == 30 && read_garage_region() != region)
                throw std::runtime_error("Garage subregion differs from full scanout");
            inspect_garage_scanout(std::move(region), log);
        }
        const auto different = std::count_if(pixels.begin(), pixels.end(), [&](uint32_t p) {
            return ((p ^ pixels.front()) & 0xffffff) != 0;
        });
        if (pending_logo >= 0)
        {
            if (different <= width) throw std::runtime_error("Original logo hold phase presented an empty image");
            const auto* data = reinterpret_cast<const uint8_t*>(pixels.data());
            log << "Xbox logo stage " << pending_logo << " hold-frame SHA-256 "
                << sha256({data, data + pixels.size() * 4}) << '\n' << std::flush;
            checked_logos[pending_logo] = true;
            pending_logo = -1;
        }
        const char* capture = nullptr;
        // Exclude the near-black first frames of the opening fade from captures.
        if (pending_movie_frame && different > width &&
            std::count_if(pixels.begin(), pixels.end(), [](uint32_t p) {
                return ((p >> 16) & 255) >= 128 || ((p >> 8) & 255) >= 128 || (p & 255) >= 128;
            }) > width * height / 20)
        {
            log << "Xbox presented a nonuniform movie frame: " << different << " pixels differ from the corner.\n" << std::flush;
            verified_movie_frame = true;
            capture = SDL_getenv("SGT_CAPTURE_MOVIE_PPM");
        }
        pending_movie_frame = false;
        if (pending_font_frame && different > width)
        {
            captured_font_frame = true;
            capture = SDL_getenv("SGT_CAPTURE_FONT_PPM");
        }
        pending_font_frame = false;
        if (!verified_visible_scanout && different > width)
        {
            log << "Xbox presented a nonuniform boot image: " << different << " pixels differ from the corner.\n" << std::flush;
            if (!capture) capture = SDL_getenv("SGT_CAPTURE_BOOT_PPM");
            verified_visible_scanout = true;
        }
        if (pending_menu_frame && different > width)
        {
            log << "Xbox presented the interactive main menu at selection 1: "
                << different << " pixels differ from the corner.\n" << std::flush;
            verified_menu_frame = true;
            capture = SDL_getenv("SGT_CAPTURE_MENU_PPM");
        }
        if (pending_result_frame && presented && different > width)
        {
            log << (local_result_frame ? "Original local result rows presented: " : "Original Watch result row presented: ")
                << different << " RGB pixels differ from the corner.\n" << std::flush;
            verified_result_frame = true;
            pending_result_frame = false;
            capture = SDL_getenv("SGT_CAPTURE_RESULT_PPM");
        }
        pending_menu_frame = false;
        if (preview_capture) capture = preview_capture;
        std::string garage_file;
        if (capture_hub)
        {
            garage_file = std::string(career_hub_capture) + "hub-" + std::to_string(career_hub_scanouts) + ".ppm";
            capture = garage_file.c_str();
        }
        if (capture_garage)
        {
            garage_file = std::string(garage_capture) + std::to_string(garage_scanouts) + ".ppm";
            capture = garage_file.c_str();
        }
        if (capture)
        {
            std::ofstream out(capture, std::ios::binary);
            out << "P6\n" << width << ' ' << height << "\n255\n";
            for (const auto p : pixels)
            {
                const char rgb[] = {char(p >> 16), char(p >> 8), char(p)};
                out.write(rgb, sizeof(rgb));
            }
            if (!out) throw std::runtime_error("Cannot write Xbox frame capture");
            if (capture_hub && career_hub_scanouts == 59)
            {
                career_hub_capture = nullptr;
                log << "Owned career hub capture sequence finished.\n" << std::flush;
            }
            if (capture_garage && garage_scanouts == 600)
            {
                garage_capture = nullptr;
                log << "Main menu garage capture sequence finished.\n" << std::flush;
            }
        }
    }
    flip_pending = true;
    flip_read = (flip_read + 1) % flip_modulo;
    if (!logged_present)
    {
        log << "SDL presented Xbox scanout at 0x" << std::hex << address << std::dec << std::endl;
        logged_present = true;
    }
}

XboxGraphics::~XboxGraphics()
{
    stop_background_warmup();
    if (phys_host_base)
    {
        for (uint32_t p = 0; p < phys_pages; ++p)
        {
            if (page_prot[p] == 1)
            {
                protect_host_pages(phys_host_base + (size_t(p) << 12), 4096, HostPageProt::ReadWrite);
                page_prot[p] = 0;
            }
        }
    }
    for (const auto& entry : pending_swizzled_downloads)
    {
        if (entry.host_ptr && entry.bytes) protect_host_pages(entry.host_ptr, entry.bytes, HostPageProt::ReadWrite);
    }
    pending_swizzled_downloads.clear();
    for (const auto& entry : prompt_images) SDL_DestroyTexture(entry.second.owner);
    hd_texture_pack.release(device);
    semaphore_releases.clear();
    if (mirror_color) SDL_ReleaseGPUTexture(device, mirror_color);
    if (mirror_depth) SDL_ReleaseGPUTexture(device, mirror_depth);
    if (hud_background) SDL_ReleaseGPUTexture(device, hud_background);
    if (hud_limit) SDL_ReleaseGPUGraphicsPipeline(device, hud_limit);
    if (mirror_resolve) SDL_ReleaseGPUGraphicsPipeline(device, mirror_resolve);
    if (mirror_point) SDL_ReleaseGPUSampler(device, mirror_point);
    if (strip_index_buffer) SDL_ReleaseGPUBuffer(device, strip_index_buffer);
    if (strip_index_upload) SDL_ReleaseGPUTransferBuffer(device, strip_index_upload);
    if (texture_slots) SDL_ReleaseGPUBuffer(device, texture_slots);
    if (dummy_table_texture) SDL_ReleaseGPUTexture(device, dummy_table_texture);
    if (dummy_table_sampler) SDL_ReleaseGPUSampler(device, dummy_table_sampler);
    if (polygon_indices) SDL_ReleaseGPUBuffer(device, polygon_indices);
    if (mesh_buffer) SDL_ReleaseGPUBuffer(device, mesh_buffer);
    if (static_packed_vb) SDL_ReleaseGPUBuffer(device, static_packed_vb);
    if (static_expanded_vb) SDL_ReleaseGPUBuffer(device, static_expanded_vb);
    if (static_ib) SDL_ReleaseGPUBuffer(device, static_ib);
    if (static_upload) SDL_ReleaseGPUTransferBuffer(device, static_upload);
    if (argument_upload) SDL_ReleaseGPUTransferBuffer(device, argument_upload);
    if (argument_buffer) SDL_ReleaseGPUBuffer(device, argument_buffer);
    if (draw_table_upload) SDL_ReleaseGPUTransferBuffer(device, draw_table_upload);
    if (draw_table_buffer) SDL_ReleaseGPUBuffer(device, draw_table_buffer);
    if (draw_lights_upload) SDL_ReleaseGPUTransferBuffer(device, draw_lights_upload);
    if (draw_lights_buffer) SDL_ReleaseGPUBuffer(device, draw_lights_buffer);
    if (mesh_upload) SDL_ReleaseGPUTransferBuffer(device, mesh_upload);
    if (surface_download) SDL_ReleaseGPUTransferBuffer(device, surface_download);
    if (texture_upload) SDL_ReleaseGPUTransferBuffer(device, texture_upload);
    if (visibility_target) SDL_ReleaseGPUTexture(device, visibility_target);
    if (visibility_reduce) SDL_ReleaseGPUComputePipeline(device, visibility_reduce);
    if (visibility_total) SDL_ReleaseGPUComputePipeline(device, visibility_total);
    if (visibility_groups) SDL_ReleaseGPUBuffer(device, visibility_groups);
    if (visibility_count) SDL_ReleaseGPUBuffer(device, visibility_count);
    for (const auto& report : pending_visibility_reports)
    {
        if (report.buffer) SDL_ReleaseGPUTransferBuffer(device, report.buffer);
        for (auto* query : report.queries) SDL_ReleaseGPUTransferBuffer(device, query);
    }
    pending_visibility_reports.clear();
    for (const auto& report : visibility_reports)
    {
        if (report.buffer) SDL_ReleaseGPUTransferBuffer(device, report.buffer);
        for (auto* query : report.queries) SDL_ReleaseGPUTransferBuffer(device, query);
    }
    visibility_reports.clear();
    if (active_query) SDL_ReleaseGPUTransferBuffer(device, active_query);
    for (auto* query : visibility_queries) SDL_ReleaseGPUTransferBuffer(device, query);
    for (auto* buffer : available_visibility_buffers) SDL_ReleaseGPUTransferBuffer(device, buffer);
    temporal.reset();
    sgt::host::Dlss::shutdown_device(device);
    xbox_ssr.reset();
    cortao.reset();
    rtgi.reset();
    if (ssr_prepare_pipeline) SDL_ReleaseGPUComputePipeline(device, ssr_prepare_pipeline);
    for (auto* texture : {ssr_prep_depth, ssr_prep_normals[0], ssr_prep_normals[1], ssr_prep_material[0], ssr_prep_material[1], ssr_prep_baseline, ssr_zero_velocity})
        if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : temporal_textures)
        if (texture) SDL_ReleaseGPUTexture(device, texture);
    if (temporal_prepare) SDL_ReleaseGPUGraphicsPipeline(device, temporal_prepare);
    if (copy_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, copy_pipeline);
    if (histogram) SDL_ReleaseGPUBuffer(device, histogram);
    if (previous_exposure) SDL_ReleaseGPUTexture(device, previous_exposure);
    if (contact_pipeline) SDL_ReleaseGPUComputePipeline(device, contact_pipeline);
    if (contact_mask) SDL_ReleaseGPUTexture(device, contact_mask);
    if (sky_ibl_pipeline) SDL_ReleaseGPUComputePipeline(device, sky_ibl_pipeline);
    if (stage_ibl_buffer) SDL_ReleaseGPUBuffer(device, stage_ibl_buffer);
    if (stage_ibl_zero_buffer) SDL_ReleaseGPUBuffer(device, stage_ibl_zero_buffer);
    if (stage_ibl_upload) SDL_ReleaseGPUTransferBuffer(device, stage_ibl_upload);
    if (dummy_ibl_cube) SDL_ReleaseGPUTexture(device, dummy_ibl_cube);
    if (stage_env_sampler) SDL_ReleaseGPUSampler(device, stage_env_sampler);
    if (sun_shadow_atlas) SDL_ReleaseGPUTexture(device, sun_shadow_atlas);
    if (player_shadow_map) SDL_ReleaseGPUTexture(device, player_shadow_map);
    if (point_shadow_atlas) SDL_ReleaseGPUTexture(device, point_shadow_atlas);
    if (headlight_shadow_atlas) SDL_ReleaseGPUTexture(device, headlight_shadow_atlas);
    if (shadow_compare_sampler) SDL_ReleaseGPUSampler(device, shadow_compare_sampler);
    release_course_shadow_cache();
    for (const auto& entry : shadow_depth_pipelines) if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
    if (clear_histogram) SDL_ReleaseGPUComputePipeline(device, clear_histogram);
    if (build_histogram) SDL_ReleaseGPUComputePipeline(device, build_histogram);
    if (race_baseline) SDL_ReleaseGPUTexture(device, race_baseline);
    if (pbr_spec_target) SDL_ReleaseGPUTexture(device, pbr_spec_target);
    if (ssr_surface_target) SDL_ReleaseGPUTexture(device, ssr_surface_target);
    if (scene_velocity) SDL_ReleaseGPUTexture(device, scene_velocity);
    if (dof_near_pre) SDL_ReleaseGPUTexture(device, dof_near_pre);
    if (dof_near_bokeh) SDL_ReleaseGPUTexture(device, dof_near_bokeh);
    if (dof_near_smooth) SDL_ReleaseGPUTexture(device, dof_near_smooth);
    if (motion_tile_compute) SDL_ReleaseGPUComputePipeline(device, motion_tile_compute);
    if (gt7_cas_fused_compute) SDL_ReleaseGPUComputePipeline(device, gt7_cas_fused_compute);
    for (auto* texture : filter_color_pool) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : pre_dlss_color_pool) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : bloom_down) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* texture : bloom_up) if (texture) SDL_ReleaseGPUTexture(device, texture);
    for (auto* filter : {&temporal_output, &ssr_apply, &visible_reflection, &shafts_trace, &shafts_apply, &ssgi_trace, &ssgi_resolve, &ssgi_temporal, &old_ssgi_temporal, &ssgi_apply, &headlights_apply, &contact_apply, &old_ao_geometry, &ao_apply, &ao_geometry, &camera_blur, &motion_neighbors, &motion_tiles, &race_velocity, &camera_velocity, &scene_depth, &dof_prefilter, &dof_prefilter_far, &dof_dilate_h, &dof_dilate_v, &dof_bokeh, &dof_bokeh_far, &dof_postfilter, &dof_postfilter_far, &dof_composite, &percentile, &adapt, &exposure_output, &fxaa, &bloom_extract, &bloom_filter, &bloom_composite, &tonemap, &cas, &photo_grade})
    {
        if (filter->output) SDL_ReleaseGPUTexture(device, filter->output);
        if (filter->pipeline) SDL_ReleaseGPUGraphicsPipeline(device, filter->pipeline);
    }
    for (auto* texture : display_textures) if (texture) SDL_DestroyTexture(texture);
    if (fg_hudless_target) SDL_DestroyTexture(fg_hudless_target);
    if (fg_hudless_display) SDL_DestroyTexture(fg_hudless_display);
    if (fg_hudless_scene) SDL_ReleaseGPUTexture(device, fg_hudless_scene);
    for (auto* texture : fg_retired_scenes) if (texture) SDL_ReleaseGPUTexture(device, texture);
    if (fg_depth) SDL_ReleaseGPUTexture(device, fg_depth);
    if (fg_motion) SDL_ReleaseGPUTexture(device, fg_motion);
    if (fg_prepare_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, fg_prepare_pipeline);
    for (const auto& entry : clear_pipelines) if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
    if (screen_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, screen_pipeline);
    if (replay_depth_pipeline) SDL_ReleaseGPUGraphicsPipeline(device, replay_depth_pipeline);
    for (const auto& entry : textured_pipelines) if (entry.second) SDL_ReleaseGPUGraphicsPipeline(device, entry.second);
    for (const auto& entry : texture_samplers) if (entry.second) SDL_ReleaseGPUSampler(device, entry.second);
    for (const auto& entry : sampled_textures)
    {
        if (entry.second.texture) SDL_ReleaseGPUTexture(device, entry.second.texture);
        if (entry.second.glyph) SDL_ReleaseGPUTexture(device, entry.second.glyph);
        if (entry.second.hd_sprite) SDL_ReleaseGPUTexture(device, entry.second.hd_sprite);
    }
    for (const auto& entry : greek_font_atlases)
    {
        if (entry.second.gpu) SDL_ReleaseGPUTexture(device, entry.second.gpu);
    }
    for (const auto& entry : custom_sprite_textures)
    {
        if (entry.second.gpu) SDL_ReleaseGPUTexture(device, entry.second.gpu);
    }
    for (const auto& entry : preview_cubes) if (entry.second.texture) SDL_ReleaseGPUTexture(device, entry.second.texture);
    if (screen_sampler) SDL_ReleaseGPUSampler(device, screen_sampler);
    for (const auto& entry : feedback_copies) if (entry.second) SDL_ReleaseGPUTexture(device, entry.second);
    for (auto* surface : surfaces) if (surface) SDL_ReleaseGPUTexture(device, surface);
    for (const auto& entry : offscreen_surfaces) SDL_ReleaseGPUTexture(device, entry.second);
    release_interpolation_resources();
}

void XboxGraphics::release_enhanced_resources()
{
    invalidate_interpolation();
    submit_draws();
    SDL_WaitForGPUIdle(device);
    temporal.reset();
    xbox_ssr.reset();
    cortao.reset();
    rtgi.reset();
    xbox_ssr_width = xbox_ssr_height = 0;
    ssr_history_frame = 0;
    for (auto** tex : {&ssr_prep_depth, &ssr_prep_normals[0], &ssr_prep_normals[1], &ssr_prep_material[0], &ssr_prep_material[1], &ssr_prep_baseline, &ssr_zero_velocity})
    {
        if (*tex)
        {
            SDL_ReleaseGPUTexture(device, *tex);
            *tex = nullptr;
        }
    }
    ssr_prep_index = 0;
    for (auto*& tex : temporal_textures)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    temporal_width = temporal_height = 0;
    for (auto** tex : {&sun_shadow_atlas, &player_shadow_map, &point_shadow_atlas, &headlight_shadow_atlas,
                       &contact_mask, &race_baseline, &pbr_spec_target, &ssr_surface_target, &scene_velocity,
                       &dof_near_pre, &dof_near_bokeh, &dof_near_smooth})
    {
        if (*tex)
        {
            SDL_ReleaseGPUTexture(device, *tex);
            *tex = nullptr;
        }
    }
    contact_width = contact_height = 0;
    baseline_width = baseline_height = 0;
    pbr_spec_width = pbr_spec_height = 0;
    ssr_surface_width = ssr_surface_height = 0;
    velocity_width = velocity_height = 0;
    dof_near_width = dof_near_height = 0;
    release_course_shadow_cache();
    for (auto*& tex : filter_color_pool)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    filter_color_pool_w = filter_color_pool_h = 0;
    for (auto*& tex : pre_dlss_color_pool)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    pre_dlss_color_pool_w = pre_dlss_color_pool_h = 0;
    for (auto*& tex : bloom_down)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    for (auto*& tex : bloom_up)
    {
        if (tex)
        {
            SDL_ReleaseGPUTexture(device, tex);
            tex = nullptr;
        }
    }
    bloom_width = bloom_height = 0;
    for (auto* filter : {&temporal_output, &ssr_apply, &visible_reflection, &shafts_trace, &shafts_apply,
                         &ssgi_trace, &ssgi_resolve, &ssgi_temporal, &old_ssgi_temporal, &ssgi_apply,
                         &headlights_apply, &contact_apply, &old_ao_geometry,
                         &ao_apply, &ao_geometry, &camera_blur, &motion_neighbors,
                         &motion_tiles, &race_velocity, &camera_velocity, &scene_depth, &dof_prefilter,
                         &dof_prefilter_far, &dof_dilate_h, &dof_dilate_v, &dof_bokeh, &dof_bokeh_far,
                         &dof_postfilter, &dof_postfilter_far, &dof_composite, &percentile, &adapt,
                         &exposure_output, &fxaa, &bloom_extract, &bloom_filter, &bloom_composite,
                         &tonemap, &cas, &photo_grade})
    {
        if (filter->output)
        {
            SDL_ReleaseGPUTexture(device, filter->output);
            filter->output = nullptr;
        }
        filter->width = filter->height = 0;
    }
    filtered_scene_source = filtered_scene_output = nullptr;
    filtered_scene_revision = filtered_scene_frame = 0;
    geom_frame = ao_frame = ssgi_frame = 0;
    ao_history_valid = ssgi_history_valid = false;
}

void XboxGraphics::reserve_push_buffer(Cpu& cpu, XboxVirtualMemory& memory)
{
    guest_memory = &memory;
    vertex_pages.fill({});
    vertex_page_revision = memory.dma_mapping_revision();
    // Reserve the GPU command arena at the top of the virtual retail RAM.
    const auto base = memory.allocate_contiguous(cpu, push_capacity + 4096, (64u << 20) - push_capacity - 4096, 0x03ffffff, 4096);
    if (!base) throw std::runtime_error("Cannot reserve Xbox GPU command arena");
    push_base = base;
}

uint32_t XboxGraphics::create_device(Cpu& cpu, std::ostream& log)
{
    const auto object = cpu.r[1], pp = cpu.rd32(cpu.r[4] + 4);
    const auto buffers = cpu.rd32(pp + 12);
    if (object != 0x214f90 || !buffers || buffers > 2 || surfaces[0])
        return cpu.stop(cpu.eip, "Unsupported Xbox D3D presentation configuration");
    const uint32_t colors = buffers + 1;
    flip_modulo = colors;
    struct Request
    {
        XboxGraphics& graphics;
        std::array<SDL_GPUTextureCreateInfo, 4> desc{};
        std::string error;
    } request{*this};
    std::array<uint32_t, 4> headers{};
    for (unsigned i = 0; i < 4; ++i)
    {
        const bool depth = i == 3;
        if (!depth && i >= colors) continue;
        const auto header = cpu.rd32(pp + 0x34 + i * 4);
        if (!header && depth && !cpu.rd32(pp + 0x20)) continue;
        if (!header || (cpu.rd32(header) & 0x70000) != 0x50000)
            return cpu.stop(cpu.eip, "Xbox presentation surface header");
        const auto format = (cpu.rd32(header + 12) >> 8) & 255;
        if (format != (depth ? 0x2eu : 0x12u))
            throw std::runtime_error("Unhandled Xbox presentation surface format " + std::to_string(format));
        headers[i] = header;
        const auto extent = cpu.rd32(header + 16);
        surface_addresses[i] = cpu.rd32(header + 4);
        surface_extents[i] = extent;
        surface_pitches[i] = ((extent >> 24) + 1) * 64;
        auto& desc = request.desc[i];
        desc.type = SDL_GPU_TEXTURETYPE_2D;
        desc.format = depth ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT : rgba_target_format;
        desc.usage = depth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER :
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        desc.width = (extent & 0xfff) + 1;
        desc.height = ((extent >> 12) & 0xfff) + 1;
        desc.layer_count_or_depth = 1;
        desc.num_levels = 1;
        desc.sample_count = SDL_GPU_SAMPLECOUNT_1;
    }
    if (!device) throw std::runtime_error("Xbox D3D presentation requires an SDL GPU renderer");
    const auto allocate = [](void* data)
    {
        auto& r = *static_cast<Request*>(data);
        auto& g = r.graphics;
        for (size_t i = 0; i < r.desc.size(); ++i)
        {
            auto desc = r.desc[i];
            if (!desc.width) continue;
            if (i == 3 && !SDL_GPUTextureSupportsFormat(g.device, desc.format, desc.type, desc.usage))
                desc.format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
            r.desc[i].format = desc.format;
            const auto limit = SDL_GetNumberProperty(SDL_GetRendererProperties(g.renderer),
                                                      SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 0);
            if (limit > 0 && uint64_t((std::max)(desc.width, desc.height)) * g.render_scale > uint64_t(limit))
            {
                r.error = "Selected render resolution exceeds the GPU texture size limit";
                break;
            }
            desc.width *= g.render_scale;
            desc.height *= g.render_scale;
            g.surfaces[i] = SDL_CreateGPUTexture(g.device, &desc);
            if (!g.surfaces[i])
            {
                r.error = SDL_GetError();
                break;
            }
            g.target_scales.emplace(g.surfaces[i], g.render_scale);
            if (i == 3) continue;
            if (g.float_scene) g.hdr_surfaces.insert(g.surfaces[i]);
            const auto props = SDL_CreateProperties();
            if (props && SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_SRGB) &&
                SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_GPU_TEXTURE_POINTER, g.surfaces[i]) &&
                SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, g.float_scene ? SDL_PIXELFORMAT_RGBA64_FLOAT : SDL_PIXELFORMAT_BGRA32) &&
                SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, desc.width) &&
                SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, desc.height))
                g.display_textures[i] = SDL_CreateTextureWithProperties(g.renderer, props);
            if (props) SDL_DestroyProperties(props);
            if (!g.display_textures[i] || !SDL_SetTextureBlendMode(g.display_textures[i], SDL_BLENDMODE_NONE))
            {
                r.error = SDL_GetError();
                break;
            }
        }
    };
    if (!SDL_RunOnMainThread(allocate, &request, true))
        throw std::runtime_error(SDL_GetError());
    if (!request.error.empty()) throw std::runtime_error("Creating Xbox GPU surface: " + request.error);
    color_target = surfaces[0];
    cache_color_binding();
    depth_target = surfaces[3];
    display_depth_format = depth_format = request.desc[3].format;
    // 0x20a580 copies the supplied headers into the D3D device, takes a
    // resource reference and binds the first color and depth surfaces.
    cpu.wr32(object + 0x1a10, colors);
    for (unsigned i = 0; i < 4; ++i)
    {
        if (!headers[i]) continue;
        const auto copy = object + 0x1a24 + i * 24;
        std::memcpy(cpu.host(copy), cpu.host(headers[i]), 24);
        cpu.wr32(copy, cpu.rd32(copy) + 1);
        cpu.wr32(object + 0x1a14 + i * 4, copy);
    }
    cpu.wr32(object + 0x1a04, cpu.rd32(object + 0x1a14));
    cpu.wr32(object + 0x1a08, cpu.rd32(object + 0x1a20));
    // Device creation reaches SDK helper 0x20b260 after setting the total and segment sizes.
    push_bytes = cpu.rd32(0x217740);
    const auto segment = cpu.rd32(0x21773c);
    if (!push_bytes || push_bytes > push_capacity || segment < 0x400 || segment > push_bytes || (segment & 3))
    {
        log << "Xbox push-buffer bytes " << push_bytes << ", segment " << segment << '\n';
        cpu.stop(cpu.eip, "Xbox push-buffer dimensions");
    }
    get = push_base;
    const auto dma = push_base + push_capacity;
    cpu.wr32(object + 0x1c20, dma);
    cpu.wr32(dma + 0x40, get & 0x0fffffff);
    cpu.wr32(dma + 0x44, get & 0x0fffffff);
    // 0x20ab20 allocates three adjacent 32-byte semaphore/notification areas.
    const auto notifications = dma + 0x100;
    cpu.wr32(object + 0x2488, notifications);
    cpu.wr32(object + 0x30, notifications);
    cpu.wr32(object + 0x248c, notifications + 0x40);
    cpu.wr32(object + 0x2490, notifications + 0x20);
    cpu.wr32(object, get);
    cpu.wr32(object + 4, push_base + segment - 0x204);
    cpu.wr32(object + 0x24, push_base);
    cpu.wr32(object + 0x28, push_base + push_bytes);
    cpu.wr32(object + 0x2c, 5);
    cpu.wr32(notifications, 3);
    uint32_t fence_slots = 2;
    while (uint64_t(fence_slots) * segment < push_bytes) fence_slots *= 2;
    if (fence_slots * 8 > 0xe00) cpu.stop(cpu.eip, "Xbox push-buffer fence table size");
    cpu.wr32(object + 0x38, fence_slots - 1);
    cpu.wr32(object + 0x48, dma + 0x200);
    cpu.wr32(object + 0x954, request.desc[0].width);
    cpu.wr32(object + 0x958, request.desc[0].height);
    cpu.wrf32(object + 0x95c, 1.0f);
    cpu.wrf32(object + 0x960, 1.0f);
    const auto sample_mode = cpu.rd32(pp + 16) ? cpu.rd32(pp + 16) : 0x11u;
    if (sample_mode != 0x11) cpu.stop(cpu.eip, "Xbox multisampled presentation surface");
    cpu.wr32(object + 0x196c, sample_mode);
    cpu.wrf32(object + 0x96c, float((sample_mode >> 4) & 15));
    cpu.wrf32(object + 0x970, float(sample_mode & 15));
    // 0x20a380 supplies the retail identity matrix to transform slots 0 through 9
    // and sets both screen-space offsets to the SDK's rasterization bias.
    auto dirty = cpu.rd32(0x214ae8);
    for (unsigned i = 0; i < 10; ++i)
    {
        std::memcpy(cpu.host(object + 0xc60 + 64 * i), cpu.host(0x212c88), 64);
        dirty |= cpu.rd32(0x212c50 + 4 * i);
    }
    cpu.wr32(0x214ae8, dirty | 0x200);
    // Deferred texture-stage constants are a table of bytes in this XBE.
    // The original default combiner modulates stage 0 and disables stages 1 through 3.
    for (unsigned stage = 0; stage < 4; ++stage)
        for (unsigned state = 0; state < 0x16; ++state)
            cpu.wr32(0x214af0 + stage * 128 + state * 4, cpu.rd8(0x213068 + state));
    cpu.wr32(0x214b20, 4);
    cpu.wr32(0x214b30, 2);
    cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | 0x480f);
    // 0x20a380 initializes these cached D3D states from the retail default
    // table. The checking dialog restores front/back fill and two-sided
    // lighting through 0x204940. 0x205140 uses the line and sample states.
    // D3DRS_FRONTFACE (0x92 -> 0x900 CW) and D3DRS_CULLMODE (0x93 -> 0x901 CCW)
    // must match 0x20a380 so D3DDevice_SetRenderState_CullMode(0x901) (used by
    // 0x1794f0 for fontpack.afs text quads) keeps clockwise quads instead of culling them.
    for (const unsigned state : {0x8bu, 0x8cu, 0x8du, 0x92u, 0x93u, 0x98u, 0x99u, 0x9du, 0x9eu})
        cpu.wr32(0x214cf0 + state * 4, cpu.rd32(0x213088 + (state - 0x39) * 4));
    const auto default_front = cpu.rd32(0x214f38);
    const auto default_cull = cpu.rd32(0x214f3c);
    rasterizer.front_face = default_front == 0x900 ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    cull_enabled = default_cull != 0;
    cull_face = default_cull != default_front ? SDL_GPU_CULLMODE_BACK : SDL_GPU_CULLMODE_FRONT;
    rasterizer.cull_mode = cull_enabled ? cull_face : SDL_GPU_CULLMODE_NONE;
    // SetRenderStateNotInline caches the simple states too. The game saves
    // and restores COLORWRITEENABLE across its inline draws.
    for (unsigned state = 0x39; state <= 0x52; ++state)
        cpu.wr32(0x214cf0 + state * 4, cpu.rd32(0x213088 + (state - 0x39) * 4));
    depth_stencil.compare_op = comparison(cpu.rd32(0x213088)); // Default D3DRS_ZFUNC.
    blend.color_blend_op = blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    // Deferred point state is consumed together by D3D_LazySetPointParams.
    for (unsigned state = 0x74; state <= 0x7b; ++state)
    {
        cpu.wr32(0x214cf0 + state * 4, cpu.rd32(0x213088 + (state - 0x39) * 4));
        cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | cpu.rd32(0x29a828 + state * 4));
    }
    cpu.wr32(object + 8, cpu.rd32(object + 8) | 2);
    cpu.wrf32(object + 0x93c, 1.0f);
    cpu.wrf32(object + 0x940, 1.0f);
    cpu.wrf32(object + 0x944, 1.0f);
    cpu.wr32(object + 0xef8, cpu.rd32(0x212bd4));
    cpu.wr32(object + 0xefc, cpu.rd32(0x212bd4));
    if (headers[3]) cpu.wr32(object + 0x948, 0x4b7fffff); // D24S8: 0x20c77f.
    // The SDK ends device creation with SetVertexShader(D3DFVF_XYZ).
    constexpr uint32_t fvf = 0x217620;
    cpu.wr32(object + 0x794, fvf);
    cpu.wr32(object + 0x798, 2);
    for (int i = 0; i < 16; ++i) cpu.wr32(fvf + 0x1c + 16 * i, i ? 2 : 0x32);
    cpu.wr32(object + 0x1970, cpu.rd32(pp + 0x14));
    cpu.wr32(0x214eec, cpu.rd32(pp + 0x30));
    const auto requested_hz = cpu.rd32(pp + 0x2c);
    display_refresh_hz = requested_hz == 50 ? 50u : 60u;
    // The last Clear in 0x20ab20 initializes depth to 1 (0 in reversed-Z) and stencil to 0.
    if (surfaces[3])
    {
        SDL_GPUDepthStencilTargetInfo target{};
        target.texture = surfaces[3];
        target.clear_depth = display_reversed_depth() ? 0.0f : 1.0f;
        target.load_op = target.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
        target.store_op = target.stencil_store_op = SDL_GPU_STOREOP_STORE;
        auto* commands = acquire_commands();
        if (!commands) throw std::runtime_error(SDL_GetError());
        auto* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &target);
        if (!pass)
        {
            const std::string error = SDL_GetError();
            SDL_CancelGPUCommandBuffer(commands);
            throw std::runtime_error(error);
        }
        SDL_EndGPURenderPass(pass);
        if (!SDL_SubmitGPUCommandBuffer(commands)) throw std::runtime_error(SDL_GetError());
    }
    log << "SDL scanout render target " << request.desc[0].width * render_scale << "x"
        << request.desc[0].height * render_scale << " (" << render_scale << "x).\n";
    log << "Xbox D3D created " << colors << " SDL color surfaces at " << request.desc[0].width
        << "x" << request.desc[0].height << ", depth " << request.desc[3].width << "x"
        << request.desc[3].height << " on " << SDL_GetGPUDeviceDriver(device) << ".\n";
    {
        const auto dev_props = SDL_GetGPUDeviceProperties(device);
        const auto ren_props = SDL_GetRendererProperties(renderer);
        auto* win = SDL_GetRenderWindow(renderer);
        const int sc_fmt = win ? int(SDL_GetGPUSwapchainTextureFormat(device, win)) : -1;
        const int out_cs = int(SDL_GetNumberProperty(ren_props, SDL_PROP_RENDERER_OUTPUT_COLORSPACE_NUMBER, 0));
        log << "Xbox GPU caps: float_scene=" << int(float_scene)
            << ", hdr_output=" << int(hdr_output)
            << ", swapchain_fmt=" << sc_fmt
            << ", output_colorspace=" << out_cs
            << ", gpu_upload_heap=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.gpu_upload_heap", false))
            << ", mapped_draw=" << int(create_mapped_draw != nullptr)
            << ", vram_mb=" << dedicated_vram_mb
            << ", low_vram=" << int(low_vram)
            << ", unrestricted_copy_pitch=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.unrestricted_copy_pitch", false))
            << ", blit_shaders_ok=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.blit_shaders_ok", false))
            << ", tearing=" << int(SDL_GetBooleanProperty(dev_props, "sgt.d3d12.supports_tearing", false))
            << ", sc=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_width", 0)
            << "x" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_height", 0)
            << " dxgi_fmt=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_dxgi_fmt", -1)
            << " bufs=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_buffers", 0)
            << " effect=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_effect", -1)
            << " flags=0x" << std::hex << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_flags", 0) << std::dec
            << " pmode=" << SDL_GetNumberProperty(dev_props, "sgt.d3d12.sc_present_mode", -1)
            << ".\n" << std::flush;
    }
    const unsigned warm_w = (std::max)(request.desc[0].width, request.desc[3].width) * render_scale;
    const unsigned warm_h = (std::max)(request.desc[0].height, request.desc[3].height) * render_scale;
    if (warm_w && warm_h && use_mirror && temporal_provider != "off")
        start_temporal_async(warm_w, warm_h);
    cpu.r[0] = 0;
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t XboxGraphics::wait_for_idle(Cpu& cpu, std::ostream& log)
{
    if (profile_end_ms) ++profile_host_idle;
    submit_draws();
    if (!SDL_WaitForGPUIdle(device)) throw std::runtime_error(SDL_GetError());
    retire_semaphores(cpu, log, true);
    return cpu.pop32();
}

uint32_t XboxGraphics::kick_off(Cpu& cpu, std::ostream& log)
{
    if (profile_end_ms) ++profile_kicks;
    const auto object = cpu.r[1];
    if (object != 0x214f90 || (cpu.rd32(object + 8) & 0x2004) || cpu.rd32(0x214ae0))
        return cpu.stop(cpu.eip, "Xbox deferred or debug GPU kick-off");
    consume_commands(cpu, log);
    const auto sp = cpu.r[4], caller = cpu.rd32(sp);
    // MakeRequestedSpace sets the indexed-fence bit and kicks the ring before
    // returning through BeginStateBig. Both return sequences only restore
    // registers. The indexed SDK continuation can append to the same GPU list.
    const auto allocator = caller == 0x20b9c9 ? cpu.rd32(sp + 16) : 0;
    const auto resume = allocator == 0x20ba40 ? cpu.rd32(sp + 32) :
                        allocator == 0x20b9fe ? cpu.rd32(sp + 28) : 0;
    if (!separate_indexed_kick && pending_draws && allocator == 0x20ba40 &&
        (resume == 0x207923 || resume == 0x207aae) && cpu.r[6] == object &&
        (cpu.rd32(object + 8) & 0x1000) && !fragmented_strip)
    {
        publish_dma_cursor(cpu, object);
        cpu.r[0] = cpu.rd32(object); // MOV EAX,[ESI] at 0x20b9c9
        cpu.r[7] = cpu.rd32(sp + 4);
        cpu.r[1] = cpu.rd32(sp + 12);
        cpu.r[6] = cpu.rd32(sp + 28); // POP ESI at 0x20ba40
        cpu.r[4] = sp + 40;
        cpu.eip = resume;
        auto next = draw_indexed_vertices(cpu, log);
        // A bulk copy can reserve its final short tail directly. Consume only
        // that tail here; another ring refill returns to the regular dispatcher.
        if (next == 0x207aae && cpu.rd32(cpu.r[5] + 12) < 1022)
        {
            cpu.eip = next;
            next = draw_indexed_vertices(cpu, log);
        }
        if (profile_end_ms) ++profile_combined_indexed_kicks;
        return next;
    }
    publish_dma_cursor(cpu, object);
    return cpu.pop32();
}

void XboxGraphics::publish_dma_cursor(Cpu& cpu, uint32_t object)
{
    // Retail KickOff publishes PUT after the write-combined command memory.
    // GET records what the SDL consumer fetched. The semaphore tracks completion.
    cpu.wr32(cpu.r[4] - 4, cpu.r[6]); // PUSH ESI, restored before RET.
    cpu.r[1] = cpu.rd32(object + 0x1c20);
    cpu.r[2] = cpu.rd32(object) & 0x0fffffff;
    cpu.wr32(cpu.r[1] + 0x40, cpu.r[2]);
    cpu.wr32(cpu.r[1] + 0x44, get & 0x0fffffff);
    cpu.r[0] = 0; // The admitted non-debug path ends with TEST EAX,EAX.
    x86_compare_flags<4>(cpu, 0, 0);
}

void XboxGraphics::consume_texture_factor(Cpu& cpu, std::ostream& log, uint32_t ring, uint32_t factor)
{
    if (cpu.rd32(0x214f88) == 0x214f90 && get == ring && !fragmented_strip && push_bytes &&
        ring >= push_base && !(ring & 3) && uint64_t(ring) + 68 <= uint64_t(push_base) + push_bytes &&
        cpu.rd32(0x214f90) == ring + 68)
    {
        // The SDK broadcasts the same constant to both inputs of all eight combiners.
        for (auto& stage : combiners)
        {
            set_combiner_word(stage.factor0, factor);
            stage.factor1 = factor;
        }
        get += 68;
        if (profile_end_ms) ++profile_factor_packets;
    }
    consume_commands(cpu, log);
}

void XboxGraphics::consume_texture_coordinates(Cpu& cpu, std::ostream& log, uint32_t stage,
                                              bool generated, uint32_t generator, uint32_t ring)
{
    const uint32_t bytes = generated ? 24 : 16;
    if (cpu.rd32(0x214f88) == 0x214f90 && stage < texture_units.size() && !fragmented_strip &&
        get == ring && push_bytes && ring >= push_base && !(ring & 3) &&
        uint64_t(ring) + bytes <= uint64_t(push_base) + push_bytes && cpu.rd32(0x214f90) == ring + bytes)
    {
        // The optional packed attribute is (0, 0, 0, 1). The SDK then sets
        // S, T and R generation together, leaving the Q register untouched.
        if (generated) vertex_attributes[9 + stage] = {0, 0, 0, 1};
        std::fill_n(texture_units[stage].texgen.begin(), 3, generator);
        get += bytes;
        if (profile_end_ms) ++profile_texgen_packets;
    }
    consume_commands(cpu, log);
}

uint32_t XboxGraphics::bind_texture(Cpu& cpu, std::ostream& log)
{
    const auto sp = cpu.r[4], stage = cpu.rd32(sp + 4), texture = cpu.rd32(sp + 8);
    const auto device_address = cpu.rd32(0x214f88);
    cpu.r[4] -= 8;
    x86_compare_flags<4>(cpu, sp, 8);
    if (device_address != 0x214f90 || stage >= texture_units.size() || !push_bytes || fragmented_strip)
        return 0x206753;

    const auto ring = cpu.rd32(device_address), slot = device_address + stage * 4;
    const auto previous = cpu.rd32(slot + 0xf88);
    // Resource destruction and ring wrap can run callbacks before the packet is written.
    if (ring != get || ring >= cpu.rd32(device_address + 4) || ring < push_base || (ring & 3) ||
        uint64_t(ring) + 36 > uint64_t(push_base) + push_bytes ||
        (previous && !((cpu.rd32(previous) - 0x80000) & 0x78ffff)))
        return 0x206753;

    cpu.wr32(sp - 12, cpu.r[3]);
    cpu.wr32(sp - 16, cpu.r[5]);
    cpu.wr32(sp - 20, cpu.r[6]);
    cpu.wr32(sp - 8, device_address);
    cpu.wr32(sp - 4, previous);
    if (previous)
    {
        const auto references = cpu.rd32(previous) - 0x80000;
        cpu.wr32(previous + 8, cpu.rd32(device_address + 0x2c));
        cpu.wr32(previous, references);
        cpu.r[1] = references;
    }
    cpu.wr32(slot + 0xf88, texture);
    const auto base = 0x1b00u + stage * 64;
    auto cursor = ring;
    const auto word = [&](uint32_t value) { cpu.wr32(cursor, value); cursor += 4; };
    const auto reg = [&](uint32_t offset, uint32_t value) {
        word(0x40000 + base + offset);
        word(value);
        set_texture_register(cpu, base + offset, value, false);
    };
    if (!texture)
    {
        reg(12, 0);
        cpu.r[2] = 0x40000 + base + 12;
        cpu.wr32(slot + 12, 0x80000000);
        cpu.r[0] = cpu.rd32(0x214ae8) | 0x4800;
        cpu.wr32(0x214ae8, cpu.r[0]);
    }
    else
    {
        cpu.wr32(texture, cpu.rd32(texture) + 0x80000);
        cpu.wr32(sp - 24, cpu.r[7]);
        const auto address = cpu.rd32(texture + 4), format = cpu.rd32(texture + 12);
        word(0x80000 + base);
        word(address);
        word(format);
        set_texture_register(cpu, base, address, false);
        set_texture_register(cpu, base + 4, format, false);
        cpu.r[2] = address;
        if (const auto extent = cpu.rd32(texture + 16))
        {
            const auto height = ((extent >> 12) & 4095) + 1;
            cpu.wr32(sp + 4, height);
            cpu.r[2] = ((extent >> 24) + 1) << 22;
            reg(16, cpu.r[2]);
            reg(28, (((extent & 4095) + 1) << 16) | height);
        }
        cpu.r[0] = format & 0x20f4;
        cpu.r[1] = cpu.rd32(slot + 12);
        if (cpu.r[1] != cpu.r[0])
        {
            if (cpu.r[0] & 0x2000)
            {
                cpu.r[0] &= ~0x2000u;
                const auto type = format & 0xff00;
                if (type >= 0x2a00 && type <= 0x3100) cpu.r[0] |= 0x40000000;
            }
            cpu.wr32(slot + 12, cpu.r[0]);
            cpu.r[1] = cpu.rd32(0x214ae8) | 0x4000;
            cpu.wr32(0x214ae8, cpu.r[1]);
            cpu.r[0] = previous;
            if (!previous)
            {
                reg(12, cpu.rd32(slot + 0x774));
                cpu.r[0] = cpu.r[1] | 0x800;
                cpu.wr32(0x214ae8, cpu.r[0]);
            }
        }
    }
    // No draw can observe an intermediate register in this SDK binding.
    resolve_texture_target(texture_units[stage]);
    get = cursor;
    cpu.wr32(device_address, cursor);
    if (profile_end_ms) ++profile_sdk_texture_binds;
    // Both successful SDK paths restore ESP with ADD ESP, 8 and return two arguments.
    const auto locals = cpu.r[4];
    cpu.r[4] = sp;
    x86_compare_flags<4>(cpu, sp, 0u);
    cpu.cf = sp < locals;
    cpu.af = ((locals ^ 8u ^ sp) >> 4) & 1;
    cpu.of = ((locals ^ sp) & (8u ^ sp)) >> 31;
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    consume_commands(cpu, log);
    return caller;
}

uint32_t XboxGraphics::write_surface_bindings(Cpu& cpu)
{
    const auto sp = cpu.r[4], ring = cpu.r[2], device_address = cpu.r[7];
    const auto header = cpu.rd32(sp + 0x20);
    cpu.r[0] = header;
    if (device_address != 0x214f90 || cpu.r[6] || cpu.r[5] != 0x40100 || cpu.r[3] != 0x40110 ||
        cpu.rd32(sp + 0x14) != 2 || !push_bytes || ring != cpu.rd32(device_address) ||
        ring < push_base || (ring & 3) || uint64_t(ring) + 192 > uint64_t(push_base) + push_bytes)
        return 0x205ea4;

    const auto extent = cpu.rd32(header + 0x10);
    uint32_t pitch = ((extent >> 24) + 1) * 64;
    if (!extent)
    {
        const auto descriptor = cpu.rd32(header + 12);
        const unsigned width = 1u << ((descriptor >> 20) & 15);
        const unsigned format = (descriptor >> 8) & 255;
        if (format == 12) pitch = width * 2;
        else if (format == 14 || format == 15) pitch = width * 4;
        else pitch = (cpu.rd8(0x212ae0 + format) & 0x3c) * width / 8;
    }
    const auto words = surface_binding((cpu.rd32(device_address + 0x94c) << 16) | (pitch & 0xffff),
                                       cpu.rd32(sp + 0x18), cpu.rd32(sp + 0x10));
    std::memcpy(cpu.host(ring), words.data(), sizeof(words));
    std::memcpy(cpu.host(ring + sizeof(words)), words.data(), sizeof(words));
    cpu.r[2] += 2 * sizeof(words);
    cpu.wr32(sp + 0x14, 0);
    cpu.r[0] = 0;
    cpu.r[1] = device_address;
    // DEC 1 leaves a zero result. The preceding ring increment cannot wrap.
    x86_compare_flags<4>(cpu, 1, 1);
    // 0x205010 appends the raster control word to this reservation. The SDK
    // then publishes depth and stencil enable, and optionally a flip stall.
    const auto control_ring = cpu.r[2];
    if (uint64_t(control_ring) + 32 > uint64_t(push_base) + push_bytes ||
        (uint64_t(control_ring) < uint64_t(sp) + 40 && uint64_t(control_ring) + 32 > sp - 12u))
        return 0x205f85;
    cpu.wr32(sp - 4, 0x205f8a);
    cpu.wr32(sp - 8, cpu.r[6]);
    uint32_t control = cpu.rd32(0x214f70) ? 0x10100001 : 0x100001;
    if (cpu.rd32(0x214f2c) == 2) control |= 0x10000;
    const auto depth_header = cpu.rd32(device_address + 0x1a08);
    if (depth_header)
    {
        const auto format = cpu.rd8(depth_header + 13);
        if (format >= 0x2b && format <= 0x31 && (format & 1)) control |= 0x1000;
    }
    cpu.wr32(control_ring, 0x40290);
    cpu.wr32(control_ring + 4, control);
    const auto depth_test = cpu.rd32(0x214f2c) && cpu.rd32(device_address + 0x1a08);
    cpu.wr32(control_ring + 8, 0x4030c);
    cpu.wr32(control_ring + 12, depth_test);
    const auto stencil_test = cpu.rd32(0x214f30) && cpu.rd32(device_address + 0x1a08);
    cpu.wr32(control_ring + 16, 0x4032c);
    cpu.wr32(control_ring + 20, stencil_test);

    auto cursor = control_ring + 24;
    cpu.r[1] = cpu.rd32(device_address + 8);
    x86_compare_flags<1>(cpu, (cpu.r[1] >> 8) & 1u, 0);
    if (!cpu.zf)
    {
        cpu.r[2] = cpu.rd32(sp + 0x20);
        x86_compare_flags<4>(cpu, cpu.r[2], cpu.rd32(device_address + 0x1a14));
        if (cpu.zf)
        {
            cpu.wr32(device_address + 8, cpu.r[1] & ~0x100u);
            cpu.wr32(cursor, 0x40130);
            cpu.wr32(cursor + 4, 0);
            const auto previous = cursor;
            cursor += 8;
            x86_compare_flags<4>(cpu, cursor, 0);
            cpu.cf = cursor < previous;
            cpu.of = ((previous ^ cursor) & (8u ^ cursor)) >> 31;
            cpu.af = ((previous ^ 8u ^ cursor) >> 4) & 1;
        }
    }
    cpu.r[1] = cpu.rd32(sp + 0x20);
    cpu.wr32(device_address, cursor);
    cpu.r[0] = cpu.rd32(sp + 0x24);
    cpu.push32(cpu.r[0]);
    cpu.push32(cpu.r[1]);
    cpu.push32(0x20600c);
    if (profile_end_ms) ++profile_surface_publications;
    // Resolve the SDK's surface-format tables before entering multisample setup.
    const uint32_t surface_format_id = cpu.rd8(cpu.r[1] + 13);
    const auto color_case = cpu.rd8(0x20c725 + surface_format_id);
    const auto entry = cpu.rd32(0x20c6fc + 4u * color_case);
    uint32_t format;
    bool swizzled = false;
    switch (entry)
    {
    case 0x20c656: format = 8; swizzled = true; break;
    case 0x20c6a9: format = 4; swizzled = true; break;
    case 0x20c6b7: format = 3; swizzled = true; break;
    case 0x20c6c5: format = 1; swizzled = true; break;
    case 0x20c67d: format = 8; break;
    case 0x20c6b0: format = 4; break;
    case 0x20c6be: format = 3; break;
    case 0x20c6cc: format = 1; break;
    case 0x20c6d3: format = 9; break;
    case 0x20c6da: format = 10; break;
    default: return 0x20c640;
    }
    if (swizzled)
    {
        const auto descriptor = cpu.rd32(cpu.r[1] + 12);
        cpu.wr32(cpu.r[4] - 4, cpu.r[6]);
        format |= 0x200 | ((descriptor & 0xf00000) >> 4) | (descriptor & 0xf000000);
    }
    else format |= 0x100;

    const auto depth = cpu.rd32(cpu.r[4] + 8);
    uint32_t depth_bits = 0;
    if (depth)
    {
        const uint32_t depth_index = uint32_t(cpu.rd8(depth + 13)) - 0x2a;
        x86_compare_flags<4>(cpu, depth_index, 7);
        if (depth_index <= 7)
        {
            const auto depth_case = cpu.rd8(0x20c74c + depth_index);
            const auto target = cpu.rd32(0x20c744 + 4u * depth_case);
            if (target == 0x20c6e1) depth_bits = 0x20;
            else if (target == 0x20c6f5) depth_bits = 0x10;
            else
            {
                cpu.r[0] = format;
                cpu.r[1] = depth_case;
                cpu.r[2] = surface_format_id;
                return target;
            }
        }
    }
    else depth_bits = (cpu.rd8(0x212ae0 + surface_format_id) & 0x3c) == 0x20 ? 0x20 : 0x10;
    format |= depth_bits;
    if (depth_bits) x86_compare_flags<4>(cpu, format, 0);
    cpu.r[4] += 12;
    cpu.r[0] = format;
    cpu.r[1] = device_address;
    cpu.r[2] = 0x212bbc;
    cpu.wr32(device_address + 0x1a0c, format);
    cpu.push32(0x20601e);
    return 0x205140;
}

void XboxGraphics::download_swizzled_texture(Cpu& cpu, SDL_GPUTexture* texture, uint32_t address, unsigned width, unsigned height, std::ostream* log)
{
    const Uint64 start = profile_end_ms ? SDL_GetTicksNS() : 0;
    const unsigned pitch = (width * 2 + 255) & ~255u;
    const unsigned bytes = pitch * height;
    if (bytes > surface_download_size)
    {
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        info.size = bytes;
        auto* buffer = SDL_CreateGPUTransferBuffer(device, &info);
        if (!buffer) throw std::runtime_error(SDL_GetError());
        if (surface_download) SDL_ReleaseGPUTransferBuffer(device, surface_download);
        surface_download = buffer;
        surface_download_size = bytes;
    }

    auto* commands = draw_commands();
    auto* pass = SDL_BeginGPUCopyPass(commands);
    if (!pass) throw std::runtime_error(SDL_GetError());
    SDL_GPUTextureRegion region{};
    region.texture = texture;
    region.w = width;
    region.h = height;
    region.d = 1;
    SDL_GPUTextureTransferInfo transfer{};
    transfer.transfer_buffer = surface_download;
    transfer.pixels_per_row = pitch / 2;
    transfer.rows_per_layer = height;
    SDL_DownloadFromGPUTexture(pass, &region, &transfer);
    SDL_EndGPUCopyPass(pass);
    auto fence = submit_draws(true, SubmitPurpose::surface_readback);
    const bool ready = SDL_WaitForGPUFences(device, true, &fence->fence, 1);
    if (!ready) throw std::runtime_error(SDL_GetError());

    const auto* pixels = static_cast<const uint16_t*>(SDL_MapGPUTransferBuffer(device, surface_download, false));
    if (!pixels) throw std::runtime_error(SDL_GetError());
    unsigned mask_x = 0, mask_y = 0, next = 1;
    for (unsigned bit = 1; bit < width || bit < height; bit <<= 1)
    {
        if (bit < width) { mask_x |= next; next <<= 1; }
        if (bit < height) { mask_y |= next; next <<= 1; }
    }
    auto* destination = cpu.host(address);
    // Each four-by-two tile is contiguous in the Xbox RGB565 layout.
    // Interleave two pairs from each row into one 16-byte destination store.
    if (width >= 4 && height >= 2)
    {
        const unsigned tile_x = mask_x & ~5u, tile_y = mask_y & ~2u;
        for (unsigned y = 0, sy = 0; y < height; y += 2, sy = (sy - tile_y) & tile_y)
        {
            const auto* top = pixels + y * (pitch / 2);
            const auto* bottom = top + pitch / 2;
            for (unsigned x = 0, sx = 0; x < width; x += 4, sx = (sx - tile_x) & tile_x)
            {
                const auto a = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(top + x));
                const auto b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(bottom + x));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(destination + 2 * (sx | sy)), _mm_unpacklo_epi32(a, b));
            }
        }
    }
    else
    {
        for (unsigned y = 0, sy = 0; y < height; ++y, sy = (sy - mask_y) & mask_y)
            for (unsigned x = 0, sx = 0; x < width; ++x, sx = (sx - mask_x) & mask_x)
                std::memcpy(destination + 2 * (sx | sy), pixels + y * (pitch / 2) + x, 2);
    }
    SDL_UnmapGPUTransferBuffer(device, surface_download);
    if (start)
    {
        ++profile_surface_readbacks;
        profile_surface_readback_ns += SDL_GetTicksNS() - start;
    }

    if (check_geometry && !verified_surface_download && log)
    {
        const auto reference = read_target(texture, width, height);
        const auto* linear = reinterpret_cast<const uint8_t*>(reference.data());
        bool colored = false;
        for (unsigned y = 0, sy = 0; y < height; ++y, sy = (sy - mask_y) & mask_y)
            for (unsigned x = 0, sx = 0; x < width; ++x, sx = (sx - mask_x) & mask_x)
            {
                if (std::memcmp(destination + 2 * (sx | sy), linear, 2))
                    cpu.stop(cpu.eip, "SDL RGB565 surface download differs from reference");
                colored |= linear[0] != 0 || linear[1] != 0;
                linear += 2;
            }
        if (colored)
        {
            verified_surface_download = true;
            *log << "Swizzled RGB565 download matched " << width * height << " reference pixels.\n" << std::flush;
        }
    }
}

void XboxGraphics::download_swizzled_surface(Cpu& cpu, std::ostream& log)
{
    // The Xbox photo manager can read these RGB565 bytes without LockRect.
    const unsigned width = 1u << ((swizzled_color_descriptor >> 20) & 15);
    const unsigned height = 1u << ((swizzled_color_descriptor >> 24) & 15);
    const uint32_t bytes = width * height * 2;
    const auto address = guest_memory->dma_address(cpu, swizzled_color_offset, bytes);
    if ((check_geometry && !verified_surface_download) || (address & 4095) || (bytes & 4095))
    {
        prepare_guest_memory(cpu, address, bytes, true, &log);
        download_swizzled_texture(cpu, color_target, address, width, height, &log);
        return;
    }
    for (auto it = pending_swizzled_downloads.begin(); it != pending_swizzled_downloads.end(); )
    {
        if (it->address == address && it->bytes == bytes)
        {
            it->offset = swizzled_color_offset;
            it->descriptor = swizzled_color_descriptor;
            it->width = width;
            it->height = height;
            it->texture = color_target;
            return;
        }
        const uint64_t a0 = it->address, a1 = a0 + it->bytes;
        const uint64_t b0 = address, b1 = b0 + bytes;
        if (a0 < b1 && b0 < a1)
        {
            protect_host_pages(it->host_ptr, it->bytes, HostPageProt::ReadWrite);
            it = pending_swizzled_downloads.erase(it);
        }
        else ++it;
    }
    auto* host_ptr = cpu.host(address);
    unprotect_write_barrier(address, bytes, false);
    if (!protect_host_pages(host_ptr, bytes, HostPageProt::NoAccess))
    {
        download_swizzled_texture(cpu, color_target, address, width, height, &log);
        return;
    }
    pending_swizzled_downloads.push_back({address, bytes, swizzled_color_offset, swizzled_color_descriptor,
                                          width, height, color_target, host_ptr});
}

bool XboxGraphics::handle_write_fault(uint32_t address)
{
    if (!phys_host_base || address < phys_base || address >= phys_base + (phys_pages << 12))
        return false;
    const uint32_t page = (address - phys_base) >> 12;
    if (page_prot[page] != 1) return false;
    protect_host_pages(phys_host_base + (size_t(page) << 12), 4096, HostPageProt::ReadWrite);
    ++texture_write_epoch;
    page_write_epoch[page] = texture_write_epoch;
    if (++page_fault_count[page] >= 4) page_prot[page] = 2;
    else page_prot[page] = 0;
    return true;
}

bool XboxGraphics::arm_write_barrier(Cpu& cpu, uint32_t guest_address, uint32_t bytes, uint32_t& first_page, uint32_t& last_page)
{
    if (!watch_texture_writes || !bytes || guest_address < phys_base) return false;
    const uint64_t end = uint64_t(guest_address) + bytes;
    if (end > uint64_t(phys_base) + (uint64_t(phys_pages) << 12)) return false;
    if (!phys_host_base) phys_host_base = cpu.host(phys_base);
    first_page = (guest_address - phys_base) >> 12;
    last_page = uint32_t((end - 1 - phys_base) >> 12);
    for (uint32_t p = first_page; p <= last_page; ++p)
        if (page_prot[p] == 2) return false;
    uint32_t p = first_page;
    while (p <= last_page)
    {
        if (page_prot[p] == 1) { ++p; continue; }
        const uint32_t run_start = p;
        while (p <= last_page && page_prot[p] == 0) ++p;
        if (!protect_host_pages(phys_host_base + (size_t(run_start) << 12), size_t(p - run_start) << 12, HostPageProt::ReadOnly))
            return false;
        for (uint32_t q = run_start; q < p; ++q) page_prot[q] = 1;
    }
    return true;
}

bool XboxGraphics::range_pages_clean_slow(uint32_t first_page, uint32_t last_page, uint64_t& validated_epoch) const
{
    for (uint32_t p = first_page; p <= last_page; ++p)
        if (page_prot[p] != 1 || page_write_epoch[p] > validated_epoch) return false;
    validated_epoch = texture_write_epoch;
    return true;
}

void XboxGraphics::unprotect_write_barrier(uint32_t address, uint32_t bytes, bool discard)
{
    if (!phys_host_base || !bytes) return;
    const uint64_t start = address, end = start + bytes;
    const uint64_t p_lo = phys_base, p_hi = p_lo + (uint64_t(phys_pages) << 12);
    if (end <= p_lo || start >= p_hi) return;
    const uint32_t first_page = uint32_t(((std::max)(start, p_lo) - p_lo) >> 12);
    const uint32_t last_page = uint32_t(((std::min)(end, p_hi) - 1 - p_lo) >> 12);
    bool changed = false;
    uint32_t p = first_page;
    while (p <= last_page)
    {
        if (page_prot[p] == 1)
        {
            const uint32_t run_start = p;
            while (p <= last_page && page_prot[p] == 1) ++p;
            if (!discard)
            {
                protect_host_pages(phys_host_base + (size_t(run_start) << 12), size_t(p - run_start) << 12, HostPageProt::ReadWrite);
            }
            for (uint32_t q = run_start; q < p; ++q) page_prot[q] = 0;
            changed = true;
        }
        else
        {
            if (discard) { page_prot[p] = 0; page_fault_count[p] = 0; }
            ++p;
        }
    }
    if (changed || discard)
    {
        ++texture_write_epoch;
        for (uint32_t q = first_page; q <= last_page; ++q)
        {
            page_write_epoch[q] = texture_write_epoch;
            if (discard) page_fault_count[q] = 0;
        }
    }
}

SDL_GPUTexture* XboxGraphics::find_pending_swizzled_texture(uint32_t offset, uint32_t format, unsigned levels) const
{
    if (levels != 1 || pending_swizzled_downloads.empty()) return nullptr;
    for (const auto& entry : pending_swizzled_downloads)
    {
        if (entry.offset == offset && (entry.descriptor & ~0xf0000u) == (format & ~0xf0000u))
            return entry.texture;
    }
    return nullptr;
}

bool XboxGraphics::handle_swizzled_fault(Cpu& cpu, uint32_t address, std::ostream* log)
{
    if (pending_swizzled_downloads.empty()) return false;
    for (size_t i = 0; i < pending_swizzled_downloads.size(); ++i)
    {
        const auto entry = pending_swizzled_downloads[i];
        if (address >= entry.address && uint64_t(address) < uint64_t(entry.address) + entry.bytes)
        {
            pending_swizzled_downloads.erase(pending_swizzled_downloads.begin() + ptrdiff_t(i));
            protect_host_pages(entry.host_ptr, entry.bytes, HostPageProt::ReadWrite);
            download_swizzled_texture(cpu, entry.texture, entry.address, entry.width, entry.height, log);
            return true;
        }
    }
    return false;
}

void XboxGraphics::prepare_guest_memory(Cpu& cpu, uint32_t address, uint32_t bytes, bool write, std::ostream* log)
{
    if (!bytes) return;
    if (write) unprotect_write_barrier(address, bytes, false);
    if (pending_swizzled_downloads.empty()) return;
    const uint64_t b0 = address, b1 = b0 + bytes;
    for (size_t i = 0; i < pending_swizzled_downloads.size(); )
    {
        const auto entry = pending_swizzled_downloads[i];
        const uint64_t a0 = entry.address, a1 = a0 + entry.bytes;
        if (a0 < b1 && b0 < a1)
        {
            pending_swizzled_downloads.erase(pending_swizzled_downloads.begin() + ptrdiff_t(i));
            protect_host_pages(entry.host_ptr, entry.bytes, HostPageProt::ReadWrite);
            if (!(write && b0 <= a0 && b1 >= a1))
                download_swizzled_texture(cpu, entry.texture, entry.address, entry.width, entry.height, log);
        }
        else ++i;
    }
}

void XboxGraphics::discard_guest_memory(uint32_t address, uint32_t bytes)
{
    if (!bytes) return;
    unprotect_write_barrier(address, bytes, true);
    if (pending_swizzled_downloads.empty()) return;
    const uint64_t b0 = address, b1 = b0 + bytes;
    for (auto it = pending_swizzled_downloads.begin(); it != pending_swizzled_downloads.end(); )
    {
        const uint64_t a0 = it->address, a1 = a0 + it->bytes;
        if (a0 < b1 && b0 < a1) it = pending_swizzled_downloads.erase(it);
        else ++it;
    }
}

void XboxGraphics::bind_surface(Cpu& cpu, uint32_t value, bool depth, std::ostream& log)
{
    if (!depth && swizzled_color_descriptor && texture_revisions[color_target] != swizzled_bind_revision)
    {
        download_swizzled_surface(cpu, log);
    }
    auto& target = depth ? depth_target : color_target;
    target = nullptr;
    if (!depth)
    {
        swizzled_color_descriptor = 0;
        color_format = rgba_target_format;
        color_shape = 0;
    }
    else depth_format = display_depth_format;
    if (depth && !value)
    {
        if (mirror_active) finish_mirror();
        return;
    }
    for (unsigned slot = depth ? 3 : 0; slot < (depth ? 4u : 3u); ++slot)
    {
        if (surfaces[slot] && surface_addresses[slot] == value &&
            surface_pitches[slot] == (depth ? depth_pitch : color_pitch))
        {
            target = surfaces[slot];
            break;
        }
    }
    if (!target)
    {
        const auto header = cpu.rd32(0x214f90 + (depth ? 0x1a08 : 0x1a04));
        const auto extent = header ? cpu.rd32(header + 16) : 0;
        const auto descriptor = header ? cpu.rd32(header + 12) : 0;
        const auto format = (descriptor >> 8) & 255;
        const bool swizzled = !depth && (descriptor & 0xfffb) == 0x0529 && !extent;
        const unsigned width = swizzled ? 1u << ((descriptor >> 20) & 15) : (extent & 0xfff) + 1;
        const unsigned height = swizzled ? 1u << ((descriptor >> 24) & 15) : ((extent >> 12) & 0xfff) + 1;
        if (header && (cpu.rd32(header) & 0x70000) == 0x50000 && cpu.rd32(header + 4) == value &&
            (((depth ? format == 0x30 : (format == 0x11 || format == 0x12 || format == 0x1e)) && extent &&
              ((extent >> 24) + 1) * 64 == (depth ? depth_pitch : color_pitch)) ||
             (swizzled && width * 2 == color_pitch)))
        {
            if (format == 0x11 || swizzled) color_format = SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM;
            if (swizzled)
            {
                color_shape = (((descriptor >> 20) & 15) << 16) | (descriptor & 0x0f000000);
                if (!(descriptor & 4))
                {
                    swizzled_color_offset = value;
                    swizzled_color_descriptor = descriptor;
                }
            }
            if (depth) depth_format = SDL_GPU_TEXTUREFORMAT_D16_UNORM;
            // Linear ARGB and XRGB views share the same four bytes per pixel.
            const std::array<uint32_t, 3> key{value, format == 0x1e ? 0x12u : format,
                                              swizzled ? descriptor : extent};
            auto& texture = offscreen_surfaces[key];
            if (!texture)
            {
                SDL_GPUTextureCreateInfo desc{};
                desc.type = SDL_GPU_TEXTURETYPE_2D;
                desc.format = depth ? depth_format : color_format;
                desc.usage = depth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER :
                                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
                // A separate full-sized scene image can be sampled by the PAL
                // display copy. Reflection cube faces retain their Xbox dimensions.
                unsigned scale = 1;
                for (size_t i = 0; !swizzled && i < surfaces.size(); ++i)
                    if (surfaces[i] && (surface_extents[i] & 0xffffff) == (extent & 0xffffff))
                        scale = render_scale;
                desc.width = width * scale;
                desc.height = height * scale;
                desc.layer_count_or_depth = desc.num_levels = 1;
                desc.sample_count = SDL_GPU_SAMPLECOUNT_1;
                texture = SDL_CreateGPUTexture(device, &desc);
                if (!texture) throw std::runtime_error(SDL_GetError());
                target_scales.emplace(texture, scale);
                if (float_scene && desc.format == rgba_target_format) hdr_surfaces.insert(texture);
            }
            target = texture;
            if (!depth && swizzled_color_descriptor) swizzled_bind_revision = texture_revisions[target];
        }
    }
    if (mirror_active && target != (depth ? mirror_destination_depth : mirror_destination)) finish_mirror();
    if (!target)
    {
        std::ostringstream message;
        message << "Xbox " << (depth ? "depth" : "color") << " target at 0x"
                << std::hex << value << " with pitch " << std::dec << (depth ? depth_pitch : color_pitch);
        const auto header = cpu.rd32(0x214f90 + (depth ? 0x1a08 : 0x1a04));
        if (header) message << ", resource 0x" << std::hex << cpu.rd32(header)
            << ", data 0x" << cpu.rd32(header + 4) << ", format 0x" << cpu.rd32(header + 12)
            << ", extent 0x" << cpu.rd32(header + 16);
        cpu.stop(cpu.eip, message.str().c_str());
    }
    if (!depth) cache_color_binding();
}

SDL_FColor XboxGraphics::unpack_clear_color() const
{
    if (color_format == SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM)
        return {((clear_color >> 11) & 31) / 31.f, ((clear_color >> 5) & 63) / 63.f,
                (clear_color & 31) / 31.f, 1.f};
    return {((clear_color >> 16) & 255) / 255.f, ((clear_color >> 8) & 255) / 255.f,
            (clear_color & 255) / 255.f, zero_target_alpha ? 0.f : (clear_color >> 24) / 255.f};
}

float XboxGraphics::unpack_clear_depth() const
{
    const float z = depth_format == SDL_GPU_TEXTUREFORMAT_D16_UNORM ? (clear_zstencil & 65535) / 65535.f :
                                                                      (clear_zstencil >> 8) / 16777215.f;
    return reversed_depth() ? 1.f - z : z;
}

void XboxGraphics::set_scene_viewport(Cpu& cpu, std::ostream& log)
{
    const auto sp = cpu.r[4];
    SDL_Rect view{int(cpu.rd32(sp + 4)), int(cpu.rd32(sp + 8)), int(cpu.rd32(sp + 12)), int(cpu.rd32(sp + 16))};
    const auto slot = cpu.rd32(0x4e42f4);
    if (mirror_active && !SDL_RectsEqual(&view, &mirror_view)) finish_mirror();
    if (cpu.rd32(sp) == 0x67abf && slot >= 7 && slot <= 13)
    {
        if (!SDL_RectsEqual(&view, &mirror_view)) verified_mirror_resolve = false;
        mirror_view = view;
        frame_mirror_view = view;
        if (check_mirror && !logged_mirror_view)
        {
            logged_mirror_view = true;
            log << "Original mirror viewport " << slot << " at " << view.x << ',' << view.y
                << ' ' << view.w << 'x' << view.h << ".\n" << std::flush;
        }
    }
    else if (!SDL_RectsEqual(&view, &mirror_view))
    {
        if (mirror_cleared_surface && !verified_mirror_pixels && mirror_view.x >= 0 && mirror_view.y >= 0)
        {
            const int width = mirror_view.x + mirror_view.w, height = mirror_view.y + mirror_view.h;
            const auto pixels = read_target(mirror_cleared_surface, width, height);
            unsigned left = 0, right = 0;
            for (int y = mirror_view.y; y < height; ++y)
                for (int x = 0; x < mirror_view.w; ++x)
                    if (((pixels[y * width + mirror_view.x + x] ^ mirror_clear_rgb) & 0xffffff) != 0)
                        ++(x < mirror_view.w / 2 ? left : right);
            if (left && right)
            {
                verified_mirror_pixels = true;
                log << "Rear-view mesh draws at the requested resolution: " << mirror_scaled_draws << '/' << mirror_guest_draws << ".\n";
                if (verified_mirror_resolve && mirror_scaled_draws && mirror_scaled_draws == mirror_guest_draws)
                    log << "Resolved rear-view target " << mirror_width << 'x' << mirror_height << " at "
                        << mirror_scale << "x to the original viewport.\n";
                log << "Original rear-view geometry changed " << left << " left and " << right
                    << " right pixels before HUD composition.\n" << std::flush;
            }
        }
        mirror_cleared_surface = nullptr;
        mirror_view = {};
    }
}

void XboxGraphics::clear_surface(Cpu& cpu, uint32_t mask, std::ostream& log)
{
    const auto channels = mask & 0xf0;
    if (mask & ~0xf3u) cpu.stop(cpu.eip, "Xbox GPU surface clear mask");
    if (check_mirror && mirror_view.w && channels == 0xf0 && SDL_RectsEqual(&clear_rect, &mirror_view) &&
        color_format == rgba_target_format)
    {
        mirror_cleared_surface = color_target;
        mirror_clear_rgb = clear_color;
        mirror_guest_draws = mirror_scaled_draws = 0;
    }
    if (!mask) return;
    if (mirror_active) finish_mirror();
    SDL_GPUColorTargetInfo color{};
    SDL_GPUDepthStencilTargetInfo depth{};
    const auto full = [&](uint32_t binding)
    {
        const auto header = cpu.rd32(0x214f90 + binding);
        if (!header) return false;
        const auto extent = cpu.rd32(header + 16);
        if (binding == 0x1a04 && !extent && color_format == SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM)
        {
            const auto descriptor = cpu.rd32(header + 12);
            return clear_rect.x == 0 && clear_rect.y == 0 &&
                   clear_rect.w == (1 << ((descriptor >> 20) & 15)) &&
                   clear_rect.h == (1 << ((descriptor >> 24) & 15));
        }
        return clear_rect.x == 0 && clear_rect.y == 0 &&
               clear_rect.w == int((extent & 0xfff) + 1) && clear_rect.h == int(((extent >> 12) & 0xfff) + 1);
    };
    if ((channels && !color_target) || ((mask & 3) && !depth_target))
        cpu.stop(cpu.eip, "Xbox clear without a bound target");
    const bool clear_baseline_color = baseline_source && baseline_source == color_target && (channels & 0x70);
    const bool clear_baseline_depth = baseline_depth && baseline_depth == depth_target && (mask & 1);
    if (clear_baseline_color || clear_baseline_depth)
    {
        if ((clear_baseline_color && full(0x1a04)) || (clear_baseline_depth && full(0x1a08)))
            baseline_source = baseline_depth = nullptr;
        else if (!interp_recording_active()) clear_region(0xf0, 1);
    }
    const bool clear_pbr_spec_color = pbr_spec_source && pbr_spec_source == color_target && (channels & 0x70);
    const bool clear_pbr_spec_depth = pbr_spec_depth && pbr_spec_depth == depth_target && (mask & 1);
    if (clear_pbr_spec_color || clear_pbr_spec_depth)
    {
        if ((clear_pbr_spec_color && full(0x1a04)) || (clear_pbr_spec_depth && full(0x1a08)))
            pbr_spec_source = pbr_spec_depth = nullptr;
    }
    const bool clear_ssr_surface_color = ssr_surface_source && ssr_surface_source == color_target && (channels & 0x70);
    const bool clear_ssr_surface_depth = ssr_surface_depth && ssr_surface_depth == depth_target && (mask & 1);
    if (clear_ssr_surface_color || clear_ssr_surface_depth)
    {
        if ((clear_ssr_surface_color && full(0x1a04)) || (clear_ssr_surface_depth && full(0x1a08)))
            ssr_surface_source = ssr_surface_depth = nullptr;
        else if (!interp_recording_active()) clear_region(0xf0, 4);
    }
    const bool clear_velocity_color = velocity_source && velocity_source == color_target && (channels & 0x70);
    const bool clear_velocity_depth = velocity_depth && velocity_depth == depth_target && (mask & 1);
    if (clear_velocity_color || clear_velocity_depth)
    {
        if ((clear_velocity_color && full(0x1a04)) || (clear_velocity_depth && full(0x1a08)))
            velocity_source = velocity_depth = nullptr;
        else if (!interp_recording_active()) clear_region(0xf0, 3);
    }
    if ((channels && (channels != 0xf0 || !full(0x1a04))) || ((mask & 3) && !full(0x1a08)))
    {
        clear_region(mask);
        if (use_mirror && mirror_view.w && channels == 0xf0 && (mask & 1) && depth_target &&
            SDL_RectsEqual(&clear_rect, &mirror_view))
            begin_mirror(mask);
        if (channels) last_cleared_color = nullptr;
        return;
    }
    if (interp_recording_active() && is_guest_surface_recordable(channels ? color_target : depth_target))
    {
        XboxInterpClearOp cop{};
        cop.color_target = channels ? color_target : nullptr;
        cop.depth_target = (mask & 3) ? depth_target : nullptr;
        cop.color_format = color_format;
        cop.depth_format = depth_format;
        cop.mask = mask;
        if (channels) cop.clear_color = unpack_clear_color();
        if (mask & 3)
        {
            cop.clear_depth = unpack_clear_depth();
            cop.clear_stencil = uint8_t(clear_zstencil);
        }
        cop.partial = false;
        cop.clears_scene = clear_baseline_color || clear_baseline_depth || clear_pbr_spec_color || clear_pbr_spec_depth ||
                           clear_ssr_surface_color || clear_ssr_surface_depth || clear_velocity_color || clear_velocity_depth ||
                           (channels && (color_target == surfaces[0] || color_target == surfaces[1] || color_target == surfaces[2])) ||
                           ((mask & 1) && depth_target == surfaces[3]);
        record_interp_clear(cop);
    }
    if (channels)
    {
        color.texture = color_target;
        color.clear_color = unpack_clear_color();
        color.load_op = SDL_GPU_LOADOP_CLEAR;
        color.store_op = SDL_GPU_STOREOP_STORE;
    }
    if (mask & 3)
    {
        depth.texture = depth_target;
        depth.clear_depth = unpack_clear_depth();
        depth.clear_stencil = uint8_t(clear_zstencil);
        depth.load_op = mask & 1 ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth.stencil_load_op = mask & 2 ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth.store_op = depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    }
    auto* commands = draw_commands();
    auto* pass = SDL_BeginGPURenderPass(commands, channels ? &color : nullptr, channels ? 1 : 0,
                                        depth.texture ? &depth : nullptr);
    if (!pass)
    {
        const std::string error = SDL_GetError();
        cancel_draws();
        throw std::runtime_error(error);
    }
    SDL_EndGPURenderPass(pass);
    if (++pending_draw_count >= max_draws_per_submission) submit_draws();
    if (channels)
    {
        scene_images.erase(color.texture);
        scene_depths.erase(color.texture);
        if (color.texture == shadow_casters_target)
        {
            shadow_casters.clear();
            shadow_casters_target = nullptr;
        }
        split_shadow_viewports.erase(
            std::remove_if(split_shadow_viewports.begin(), split_shadow_viewports.end(),
                           [&](const SplitShadowViewport& vp) { return vp.color_target == color.texture; }),
            split_shadow_viewports.end());
        if (color.texture == cached_color_target)
        {
            cached_color_target_scene = false;
            cached_color_target_depth_ready = false;
        }
        ++texture_revisions[color.texture];
        last_cleared_color = color.texture;
        last_color_value = clear_color;
    }
    if (!logged_clear)
    {
        if (channels && check_gpu_clear)
        {
            verify_target_color(color.texture, clear_rect.w, clear_rect.h, clear_color);
            log << "Xbox GPU clear readback matched " << clear_rect.w * clear_rect.h << " pixels.\n";
        }
        log << "Xbox GPU submitted surface clear " << clear_rect.w << "x" << clear_rect.h
            << ", mask " << mask << ".\n";
        logged_clear = true;
    }
}

void XboxGraphics::set_texture_register(Cpu& cpu, uint32_t method, uint32_t value, bool resolve_target)
{
    auto& unit = texture_units[(method - 0x1b00) / 64];
    switch (method & 63)
    {
    case 0x00: unit.offset = value; break;
    case 0x04: unit.format = value; break;
    case 0x08: unit.address_mode = value; break;
    case 0x0c: unit.control = value; break;
    case 0x10: unit.pitch = value >> 16; break;
    case 0x14: unit.filter = value; break;
    case 0x1c: unit.width = value >> 16; unit.height = value & 0xffff; break;
    case 0x24: unit.border_color = value; return;
    case 0x28: case 0x2c: case 0x30: case 0x34:
        std::memcpy(&unit.bump_matrix[((method & 63) - 0x28) / 4], &value, sizeof(value));
        return;
    case 0x38: std::memcpy(&unit.bump_scale, &value, sizeof(value)); return;
    case 0x3c: std::memcpy(&unit.bump_offset, &value, sizeof(value)); return;
    default:
    {
        std::ostringstream message;
        message << "Xbox texture method 0x" << std::hex << method << " value 0x" << value;
        cpu.stop(cpu.eip, message.str().c_str());
    }
    }
    if (resolve_target) resolve_texture_target(unit);
}

void XboxGraphics::resolve_texture_target(TextureUnit& unit)
{
    unit.texture = nullptr;
    if (!(unit.control & (1u << 30)) || !unit.pitch || !unit.width || !unit.height) return;
    const auto format = (unit.format >> 8) & 255;
    if (format != 0x11 && format != 0x12 && format != 0x1e && format != 0x3f) return;
    const auto extent = (unit.width - 1) | ((unit.height - 1) << 12) | ((unit.pitch / 64 - 1) << 24);
    if (format == 0x3f && surfaces[3] &&
        surface_addresses[3] == unit.offset && surface_extents[3] == extent)
        unit.texture = surfaces[3];
    const auto found = offscreen_surfaces.find({unit.offset, format == 0x1e ? 0x12u : format, extent});
    if (found != offscreen_surfaces.end()) unit.texture = found->second;
    if (format == 0x12 || format == 0x1e)
        for (unsigned i = 0; i < 3; ++i)
            if (surface_addresses[i] == unit.offset && surface_extents[i] == extent) unit.texture = surfaces[i];
}

namespace
{
unsigned attribute_bytes(uint32_t format)
{
    const unsigned count = (format >> 4) & 15, type = format & 15;
    if (!count) return 0;
    if ((type == 0 && count == 4) || (type == 6 && count == 1)) return 4;
    if (count <= 4)
    {
        if (type == 4) return count;
        if (type == 1 || type == 5) return 2 * count;
        if (type == 2) return 4 * count;
    }
    return 0;
}

template <int Bits>
constexpr auto signed_normal_components()
{
    constexpr int sign = 1 << (Bits - 1);
    std::array<float, 2 * sign> values{};
    for (int bits = 0; bits < 2 * sign; ++bits)
    {
        const int component = bits < sign ? bits : bits - 2 * sign;
        values[bits] = (std::max)(-1.f, float(component) / float(sign - 1));
    }
    return values;
}

void read_attribute(std::array<float, 4>& attribute, uint32_t format, const void* data, unsigned size)
{
    const auto type = format & 15;
    if (type == 6)
    {
        static constexpr auto xy = signed_normal_components<11>();
        static constexpr auto z = signed_normal_components<10>();
        uint32_t packed;
        std::memcpy(&packed, data, sizeof(packed));
        attribute = {xy[packed & 2047], xy[(packed >> 11) & 2047], z[packed >> 22], 1};
        return;
    }
    attribute = {0, 0, 0, 1};
    if (type == 2)
    {
        // The position and UV streams are almost always float3 and float2.
        // Constant lengths compile to unaligned loads without a memcpy call.
        switch (size)
        {
        case 16: std::memcpy(attribute.data(), data, 16); break;
        case 12: std::memcpy(attribute.data(), data, 12); break;
        case 8: std::memcpy(attribute.data(), data, 8); break;
        case 4: std::memcpy(attribute.data(), data, 4); break;
        }
    }
    else if (type == 1 || type == 5)
    {
        std::array<int16_t, 4> values{};
        std::memcpy(values.data(), data, size);
        for (unsigned i = 0; i < size / 2; ++i)
            attribute[i] = type == 1 ? (std::max)(-1.f, values[i] / 32767.f) : float(values[i]);
    }
    else
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (unsigned i = 0; i < size; ++i) attribute[i] = bytes[i] / 255.f;
        if (!type) std::swap(attribute[0], attribute[2]);
    }
}
}

// Vertex streams can share physical pages or revisit one after a different
// mesh has been drawn. Cache the mapping only; vertex bytes are read live.
const uint8_t* XboxGraphics::vertex_page(Cpu& cpu, uint32_t page_base)
{
    auto& page = vertex_pages[(page_base >> 12) % vertex_pages.size()];
    if (page.physical != page_base)
        page = {page_base, cpu.host(guest_memory->dma_address(cpu, page_base, 4096))};
    return page.data;
}

void XboxGraphics::fetch_array_vertex_into(Cpu& cpu, uint32_t index, Vertex& out)
{
    if (!primitive || !inline_data.empty() || !(vertex_formats[0] & 0xf0))
        cpu.stop(cpu.eip, "Xbox array draw outside Begin or missing position stream");
    for (auto active = active_vertex_slots; active; active &= active - 1)
    {
        unsigned long slot;
        _BitScanForward(&slot, active);
        const auto format = vertex_formats[slot], size = vertex_sizes[slot];
        if (!size) cpu.stop(cpu.eip, "Xbox vertex attribute format");
        const uint64_t physical = uint64_t(vertex_offsets[slot]) + uint64_t(format >> 8) * index;
        if (physical + size > (64u << 20)) cpu.stop(cpu.eip, "Xbox vertex stream outside retail RAM");
        const uint32_t base = uint32_t(physical) & ~4095u;
        const unsigned offset = uint32_t(physical) & 4095u;
        const auto* page = vertex_page(cpu, base);
        if (offset + size <= 4096)
            read_attribute(out[slot], format, page + offset, size);
        else
        {
            std::array<uint8_t, 16> joined;
            const auto first = 4096 - offset;
            std::memcpy(joined.data(), page + offset, first);
            std::memcpy(joined.data() + first, cpu.host(guest_memory->dma_address(cpu, base + 4096, size - first)), size - first);
            read_attribute(out[slot], format, joined.data(), size);
        }
    }
}

template<bool reference>
void XboxGraphics::fetch_array_vertex(Cpu& cpu, uint32_t index)
{
    if (!primitive || !inline_data.empty() || !(vertex_formats[0] & 0xf0))
        cpu.stop(cpu.eip, "Xbox array draw outside Begin or missing position stream");
    for (auto active = active_vertex_slots; active; active &= active - 1)
    {
        unsigned long slot;
        _BitScanForward(&slot, active);
        const auto format = vertex_formats[slot], size = vertex_sizes[slot];
        if (!size) cpu.stop(cpu.eip, "Xbox vertex attribute format");
        const uint64_t physical = uint64_t(vertex_offsets[slot]) + uint64_t(format >> 8) * index;
        if (physical + size > (64u << 20)) cpu.stop(cpu.eip, "Xbox vertex stream outside retail RAM");
        const uint32_t base = uint32_t(physical) & ~4095u;
        const unsigned offset = uint32_t(physical) & 4095u;
        // The GPU comparison uses the guest allocation map as its reference.
        const auto* page = reference ? cpu.host(guest_memory->dma_address(cpu, base, 4096)) : vertex_page(cpu, base);
        if (offset + size <= 4096)
            read_attribute(vertex_attributes[slot], format, page + offset, size);
        else
        {
            std::array<uint8_t, 16> joined;
            const auto first = 4096 - offset;
            std::memcpy(joined.data(), page + offset, first);
            std::memcpy(joined.data() + first, cpu.host(guest_memory->dma_address(cpu, base + 4096, size - first)), size - first);
            read_attribute(vertex_attributes[slot], format, joined.data(), size);
        }
    }
    vertices.push_back(vertex_attributes);
}

template<class Record>
void XboxGraphics::latch_packed_vertex(const Record& vertex)
{
    read_attribute(vertex_attributes[0], 0x32, vertex.position.data(), 12);
    if constexpr (std::is_same_v<Record, NormalVertex>)
        read_attribute(vertex_attributes[2], 0x16, &vertex.normal, 4);
    else
    {
        read_attribute(vertex_attributes[3], 0x40, &vertex.color, 4);
        read_attribute(vertex_attributes[4], 0x40, &vertex.secondary, 4);
    }
    read_attribute(vertex_attributes[9], 0x22, vertex.uv.data(), 8);
    for (unsigned slot = 10; slot <= 12; ++slot)
        if (active_vertex_slots & (1u << slot)) vertex_attributes[slot] = vertex_attributes[9];
}

void XboxGraphics::expand_packed_prefix()
{
    // These records were copied at submission time. Expand them before
    // processing a packet that can change their attribute latches.
    vertices.reserve(strip_indices.empty() ? normal_vertices.size() + color_vertices.size() : strip_indices.size());
    const auto expand = [&](auto& records) {
        if (records.empty()) return;
        const auto append = [&](const auto& vertex) {
            latch_packed_vertex(vertex);
            vertices.push_back(vertex_attributes);
        };
        if (strip_indices.empty())
            for (const auto& vertex : records) append(vertex);
        else
            for (auto index : strip_indices) append(records[index]);
        records.clear();
    };
    expand(color_vertices);
    expand(normal_vertices);
    strip_indices.clear();
    reference_vertices.clear();
    fragmented_strip = false;
}

// Retail indexed course strips commonly alias all three UV arrays to one
// float2. Independently addressed UVs use the generic path.
template<class Indices>
bool XboxGraphics::gather_packed_strip(Cpu& cpu, unsigned count, bool partial, Indices indices,
                                      uint32_t first_index, const uint8_t* index_data, PackedSpan* immediate)
{
    if (primitive != 6 || transform_mode != 4 || context_write || depth_clip[1] <= 0 ||
        !vertices.empty() || !inline_data.empty()) return false;
    const bool normal = vertex_formats[2] == 0x1816;
    const unsigned required_slots = normal ? (1u << 0) | (1u << 2) | (1u << 9) :
                                      (1u << 0) | (1u << 3) | (1u << 4) | (1u << 9);
    const unsigned stride = normal ? sizeof(NormalVertex) : sizeof(ColorVertex);
    if ((lighting && !normal) || (active_vertex_slots & required_slots) != required_slots ||
        (active_vertex_slots & ~(required_slots | (7u << 10))) ||
        vertex_formats[0] != ((stride << 8) | 0x32)) return false;
    const auto base = vertex_offsets[0];
    if (base >= (64u << 20)) return false;
    if (normal)
    {
        if (vertex_offsets[2] != base + offsetof(NormalVertex, normal)) return false;
    }
    else if ((shader_stages > 1 && shader_stages != 0x21) ||
             vertex_formats[3] != 0x1c40 || vertex_formats[4] != 0x1c40 ||
             vertex_offsets[3] != base + 12 || vertex_offsets[4] != base + 16) return false;
    for (unsigned slot = 9; slot <= 12; ++slot)
        if ((active_vertex_slots & (1u << slot)) &&
            (vertex_formats[slot] != ((stride << 8) | 0x22) || vertex_offsets[slot] != base + stride - 8))
            return false;
    if (!normal && shader_stages == 0x21)
    {
        const bool base_only = combiners[0].rgb_inputs == 0x08200000 && combiners[1].rgb_inputs == 0x040c0000;
        const bool decal = combiners[1].rgb_inputs == 0x0919390c && (active_vertex_slots & (1u << 10));
        if (!base_only && !decal) return false;
    }
    const size_t first = normal ? normal_vertices.size() : color_vertices.size();
    const size_t previous_count = strip_indices.empty() ? first : strip_indices.size();
    if (!partial && count + previous_count < 3) return false;
    // Keep the native strip-cut sentinel out of rebased indices. Oversized
    // continuations resume through the existing expanded packet path.
    if (!strip_indices.empty() && (first + count > UINT16_MAX || previous_count + count > UINT16_MAX))
        return false;
    // Receiver meshes require CPU clipping against the original road triangles.
    if (!lighting && use_road_paint && indexed_material && indexed_material_thread == cpu.fs_base &&
        !indexed_car && cpu.eip >= 0x2078f0 && cpu.eip <= 0x207b44 &&
        cpu.rd32(indexed_material + 0x8c) && sgt::host::road_paint_texture(cpu.rd32(indexed_material + 0x90)))
        return false;
    fragmented_strip |= partial;
    static_assert(sizeof(NormalVertex) == 24);
    static_assert(sizeof(ColorVertex) == 28);
    const bool compare_vertices = normal
        ? lighting && ((!verified_normal_strip && (check_geometry || (check_pbr && !awaiting_garage_probe))) ||
                       (check_geometry && fragmented_strip && !verified_fragmented_normals))
        : check_geometry && (!verified_color_strip || (fragmented_strip && !verified_fragmented_color));

    const auto gather = [&](auto& records) {
        using Record = typename std::decay_t<decltype(records)>::value_type;
        Record* dest = nullptr;
        const auto allocate = [&](unsigned n) {
            records.resize(first + n);
            return records.data() + first;
        };
        const auto take_span = [&](const uint8_t* source, unsigned n) {
            // A complete SDK draw consumes this mapping before guest execution
            // resumes. Segmented packets must own their bytes across callbacks.
            if (immediate && !fragmented_strip && !previous_count)
            {
                immediate->count = n;
                bool snapshot = snapshot_vertex_dma;
                if (profile_end_ms && compare_vertex_dma)
                {
                    // Alternate draws of the same vertex range. Even/odd frames
                    // have different reflection workloads in the six-car race.
                    const auto range = uint32_t(reinterpret_cast<uintptr_t>(source) >> 2) ^ n;
                    auto& next = profile_snapshot_next[(uint64_t(range * 2654435761u) * profile_snapshot_next.size()) >> 32];
                    snapshot = next;
                    next = !next;
                }
                if (!snapshot)
                {
                    immediate->data = source;
                    immediate->normal = normal;
                    if (profile_end_ms) profile_direct_vertex_bytes += n * sizeof(Record);
                    return;
                }
            }
            std::memcpy(allocate(n), source, n * sizeof(Record));
        };
        auto span = packed_vertex_span;
        // Consecutive indices can use the packed source as one range.
        if (index_data && count >= 4)
        {
            uint16_t first_word, last_word;
            std::memcpy(&first_word, index_data, 2);
            std::memcpy(&last_word, index_data + 2 * (count - 1), 2);
            if (uint32_t(first_word) + count - 1 == last_word)
                first_index = consecutive_strip_interior(index_data, count, first_word) ? first_word : UINT32_MAX;
        }
        const auto reference = [&](uint32_t index) {
            fetch_array_vertex<true>(cpu, index);
            reference_vertices.push_back(vertices.back());
            vertices.pop_back();
        };
        bool copied = false, compacted = false;
        if (first_index != UINT32_MAX)
        {
            const uint64_t address = base + uint64_t(first_index) * sizeof(Record);
            const size_t bytes = size_t(count) * sizeof(Record);
            if (address + bytes <= (64u << 20))
            {
                if (address < span.base || address >= uint64_t(span.base) + span.size)
                {
                    span.base = uint32_t(address) & ~4095u;
                    span.data = cpu.host(guest_memory->dma_address(cpu, span.base, 4096, &span.size));
                }
                const auto offset = uint32_t(address) - span.base;
                if (bytes <= span.size - offset)
                {
                    take_span(span.data + offset, count);
                    copied = true;
                    if (compare_vertices) indices(reference);
                    if (profile_end_ms) profile_contiguous_vertices += count;
                }
            }
        }
        // The SDK supplies 16-bit indices. Check their whole vertex range once
        // so an arbitrary strip inside one DMA mapping needs no page checks per vertex.
        if (!copied && index_data && count >= 8)
        {
            const auto [lowest, highest] = strip_index_range(index_data, count);
            const uint32_t begin = base + lowest * uint32_t(sizeof(Record));
            const uint32_t end = base + (highest + 1u) * uint32_t(sizeof(Record));
            if (end <= (64u << 20))
            {
                if (begin < span.base || begin >= span.base + span.size)
                {
                    span.base = begin & ~4095u;
                    span.data = cpu.host(guest_memory->dma_address(cpu, span.base, 4096, &span.size));
                }
                if (end <= span.base + span.size)
                {
                    const auto* source = span.data + (begin - span.base);
                    const unsigned range = highest - lowest + 1;
                    // A dense span can contain a few unused vertices. Let the GPU
                    // select them from one contiguous snapshot in original index order.
                    const bool extra_records = range * sizeof(Record) + count * sizeof(uint16_t) >= count * sizeof(Record);
                    if (first + range <= UINT16_MAX && previous_count + count <= UINT16_MAX && range <= count + count / 4)
                    {
                        take_span(source, range);
                        const bool linear_prefix = strip_indices.empty();
                        strip_indices.resize(previous_count + count);
                        if (linear_prefix)
                            for (size_t i = 0; i < first; ++i) strip_indices[i] = uint16_t(i);
                        auto* out = strip_indices.data() + previous_count;
                        const auto delta = uint16_t(first - lowest);
                        if (!delta)
                            std::memcpy(out, index_data, count * sizeof(uint16_t));
                        else
                        {
                            const auto shift = _mm_set1_epi16(static_cast<short>(delta));
                            unsigned i = 0;
                            for (; i + 8 <= count; i += 8)
                            {
                                const auto values = _mm_loadu_si128(reinterpret_cast<const __m128i*>(index_data + 2 * i));
                                _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_add_epi16(values, shift));
                            }
                            for (; i < count; ++i)
                            {
                                uint16_t index;
                                std::memcpy(&index, index_data + 2 * i, sizeof(index));
                                out[i] = uint16_t(index + delta);
                            }
                        }
                        if (profile_end_ms && extra_records)
                            profile_dense_strip_vertices += count;
                        compacted = true;
                    }
                    else
                    {
                        dest = allocate(count);
                        indices([&](uint32_t index) {
                            std::memcpy(dest++, source + (index - lowest) * sizeof(Record), sizeof(Record));
                        });
                    }
                    if (compare_vertices || (check_geometry && !strip_indices.empty() &&
                        (!verified_gpu_indices[normal] || (compacted && extra_records && !verified_dense_indices[normal]))))
                        indices(reference);
                    if (profile_end_ms) profile_mapped_vertices += count;
                    copied = true;
                }
            }
        }
        const auto copy_index = [&](uint32_t index) {
            const uint64_t address = base + uint64_t(index) * sizeof(Record);
            if (address + sizeof(Record) > (64u << 20)) cpu.stop(cpu.eip, "Xbox vertex stream outside retail RAM");
            uint32_t offset = uint32_t(address) - span.base;
            if (uint64_t(offset) + sizeof(Record) > span.size)
            {
                // A contiguous allocation may cover many physical pages. Locked
                // pages can instead refer to unrelated guest virtual addresses.
                span.base = uint32_t(address) & ~4095u;
                span.data = cpu.host(guest_memory->dma_address(cpu, span.base, 4096, &span.size));
                offset = uint32_t(address) - span.base;
            }
            const unsigned available = span.size - offset;
            if (available >= sizeof(Record)) std::memcpy(dest, span.data + offset, sizeof(Record));
            else
            {
                std::memcpy(dest, span.data + offset, available);
                const auto tail = guest_memory->dma_address(cpu, span.base + span.size, sizeof(Record) - available);
                std::memcpy(reinterpret_cast<uint8_t*>(dest) + available, cpu.host(tail), sizeof(Record) - available);
            }
            ++dest;
            if (compare_vertices) reference(index);
        };
        if (!copied)
        {
            dest = allocate(count);
            indices(copy_index);
        }
        if (!strip_indices.empty() && !compacted)
        {
            strip_indices.resize(previous_count + count);
            for (unsigned i = 0; i < count; ++i) strip_indices[previous_count + i] = uint16_t(first + i);
        }
        packed_vertex_span = span;
        // Only the last element changes the latches seen by the next packet.
        // Its packed record already contains every active guest attribute.
        if (immediate && immediate->data)
        {
            const size_t last = strip_indices.empty() ? immediate->count - 1 : strip_indices.back();
            Record record;
            std::memcpy(&record, immediate->data + last * sizeof(Record), sizeof(record));
            latch_packed_vertex(record);
        }
        else latch_packed_vertex(strip_indices.empty() ? records.back() : records[strip_indices.back()]);
        if (compare_vertices && std::memcmp(&vertex_attributes, &reference_vertices.back(), sizeof(Vertex)))
            cpu.stop(cpu.eip, "Xbox packed strip final attribute latch mismatch");
    };
    if (normal) gather(normal_vertices);
    else gather(color_vertices);
    return true;
}

bool XboxGraphics::read_packed_strip(Cpu& cpu, unsigned words, uint32_t end)
{
    if (!words) return false;
    // The SDK can split a strip into multiple index packets for alignment.
    // The SDK also publishes a partial strip before requesting more ring space.
    uint32_t next = get + 4 * words;
    unsigned count = 2 * words;
    while (end - next >= 4)
    {
        const auto header = cpu.rd32(next);
        if ((header & ~(0x7ffu << 18)) != 0x40001800) break;
        const unsigned more = (header >> 18) & 0x7ff;
        if (more > (end - next - 4) / 4) return false;
        count += 2 * more;
        next += 4 + 4 * more;
    }
    const bool partial = next == end;
    if (!partial && end - next < 8) return false;
    const bool odd = !partial && cpu.rd32(next) == 0x41808;
    const unsigned tail = odd ? 8 : 0;
    if (!partial && (end - next < tail + 8 || cpu.rd32(next + tail) != 0x417fc || cpu.rd32(next + tail + 4)))
        return false;
    count += unsigned(odd);
    if (!gather_packed_strip(cpu, count, partial, [&](auto copy_index) {
        uint32_t cursor = get;
        unsigned packet_words = words;
        for (;;)
        {
            for (unsigned i = 0; i < packet_words; ++i)
            {
                const auto pair = cpu.rd32(cursor);
                cursor += 4;
                copy_index(pair & 0xffff);
                copy_index(pair >> 16);
            }
            if (cursor == next) break;
            packet_words = (cpu.rd32(cursor) >> 18) & 0x7ff;
            cursor += 4;
        }
        if (odd) copy_index(cpu.rd32(next + 4));
    })) return false;
    if (profile_end_ms) profile_indexed_layouts[vertex_formats] += count - unsigned(odd) - 2 * words;
    get = next + tail;
    return true;
}

uint32_t XboxGraphics::prepare_indexed_draw(Cpu& cpu, std::ostream& log)
{
    if (cpu.eip == 0x2078f0)
    {
        cpu.push32(cpu.r[5]);
        cpu.r[5] = cpu.r[4];
        x86_compare_flags<4>(cpu, cpu.r[4], 8);
        cpu.r[4] -= 8;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[6]);
        const auto device_address = cpu.r[6] = cpu.rd32(0x214f88);
        cpu.r[0] = cpu.rd32(device_address + 0x1c);
        cpu.push32(cpu.r[7]);
        cpu.push32(cpu.r[0]);
        cpu.r[1] = device_address;
        cpu.wr32(cpu.r[5] - 8, device_address);
        cpu.push32(0x20790d);
        consume_commands(cpu, log);

        const auto dirty = cpu.rd32(0x214ae8);
        if (device_address != 0x214f90 || (dirty & 0x3fffff8f) ||
            (!(dirty & 0x40000000) && ((dirty & 0x40) || cpu.rd32(device_address + 0x20) != cpu.r[0])))
            return 0x210010;

        // SetStateVB returns without emitting commands. Preserve its stack writes
        // and the dirty bits observed by the next SDK draw.
        const auto sp = cpu.r[4];
        cpu.wr32(sp - 16, cpu.r[3]);
        cpu.wr32(sp - 20, device_address);
        cpu.wr32(sp - 4, device_address);
        if (!(dirty & 0x40000000)) cpu.wr32(sp - 24, cpu.r[7]);
        cpu.r[0] = dirty & ~0x50u;
        cpu.wr32(0x214ae8, cpu.r[0]);
        cpu.r[4] += 8;
        if (profile_end_ms) ++profile_clean_draws;
    }

    cpu.r[3] = cpu.rd32(cpu.r[6] + 8) | 0x800;
    x86_compare_flags<4>(cpu, cpu.r[3], 0);
    cpu.push32(0x209);
    cpu.wr32(cpu.r[6] + 8, cpu.r[3]);
    return reserve_indexed_span(cpu, 0x209, 0x207923, log);
}

uint32_t XboxGraphics::reserve_indexed_span(Cpu& cpu, uint32_t words, uint32_t caller, std::ostream& log)
{
    cpu.push32(caller);
    const auto device_address = cpu.rd32(0x214f88);
    const auto ring = cpu.rd32(device_address);
    const auto limit = cpu.rd32(device_address + 4) + 0x200;
    const auto requested = ring + words * 4;
    if (device_address != 0x214f90 || requested >= limit || ring != get)
    {
        consume_commands(cpu, log);
        return 0x20ba00;
    }

    // BeginStateBig's reservation fits. Its return address and saved ESI
    // remain in stack memory even after RET 4.
    cpu.wr32(cpu.r[4] - 4, cpu.r[6]);
    cpu.r[0] = ring;
    cpu.r[1] = limit;
    cpu.r[2] = requested;
    x86_compare_flags<4>(cpu, requested, limit);
    cpu.r[4] += 8;
    if (profile_end_ms) ++profile_direct_reservations;
    return caller;
}

void XboxGraphics::record_packed_cost(const PackedSpan& span, uint64_t cycles)
{
    if (compare_vertex_dma && span.count)
    {
        auto& cost = profile_packed_cost[span.data != nullptr];
        ++cost.draws;
        cost.records += span.count;
        cost.cycles += cycles;
    }
}

void XboxGraphics::ensure_static_buffers()
{
    if (static_packed_vb && static_expanded_vb && static_ib) return;
    const auto make = [&](SDL_GPUBuffer*& buf, void*& mapped, SDL_GPUBufferUsageFlags usage, uint32_t bytes)
    {
        if (buf) return;
        if (create_mapped_draw && map_mapped_draw)
        {
            buf = create_mapped_draw(device, usage, bytes);
            if (buf) mapped = map_mapped_draw(device, buf, false);
        }
        if (!buf)
        {
            SDL_GPUBufferCreateInfo info{usage, bytes};
            buf = SDL_CreateGPUBuffer(device, &info);
            if (!buf) throw std::runtime_error(SDL_GetError());
        }
    };
    make(static_packed_vb, static_packed_mapped, SDL_GPU_BUFFERUSAGE_VERTEX, static_packed_capacity * sizeof(StaticVertex));
    make(static_expanded_vb, static_expanded_mapped, SDL_GPU_BUFFERUSAGE_VERTEX, static_expanded_capacity);
    make(static_ib, static_ib_mapped, SDL_GPU_BUFFERUSAGE_INDEX, static_ib_capacity * sizeof(uint16_t));
}

void XboxGraphics::reset_static_cache()
{
    invalidate_interpolation();
    submit_draws(!static_packed_mapped);
    static_packed_cursor = static_expanded_cursor = static_ib_cursor = 0;
    ++static_cache_generation;
    if (map_mapped_draw)
    {
        if (static_packed_mapped) static_packed_mapped = map_mapped_draw(device, static_packed_vb, true);
        if (static_expanded_mapped) static_expanded_mapped = map_mapped_draw(device, static_expanded_vb, true);
        if (static_ib_mapped) static_ib_mapped = map_mapped_draw(device, static_ib, true);
    }
}

void XboxGraphics::upload_static_buffer(SDL_GPUBuffer* dst, uint32_t dst_offset, const void* src, uint32_t bytes)
{
    void* mapped_dst = dst == static_packed_vb ? static_packed_mapped :
                       dst == static_expanded_vb ? static_expanded_mapped :
                       dst == static_ib ? static_ib_mapped : nullptr;
    if (mapped_dst)
    {
        std::memcpy(static_cast<uint8_t*>(mapped_dst) + dst_offset, src, bytes);
        mapped_draw_writes = true;
        return;
    }
    const uint32_t aligned = (bytes + 15u) & ~15u;
    if (!static_upload || aligned > static_upload_capacity)
    {
        if (static_upload)
        {
            submit_draws();
            SDL_ReleaseGPUTransferBuffer(device, static_upload);
        }
        static_upload_capacity = (std::max)(aligned, 4u * 1024u * 1024u);
        SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, static_upload_capacity};
        static_upload = SDL_CreateGPUTransferBuffer(device, &info);
        if (!static_upload) throw std::runtime_error(SDL_GetError());
        static_upload_cursor = 0;
    }
    if (static_upload_cursor + aligned > static_upload_capacity)
        submit_draws();
    const bool cycle = static_upload_cursor == 0;
    auto* mapped = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, static_upload, cycle));
    if (!mapped) throw std::runtime_error(SDL_GetError());
    std::memcpy(mapped + static_upload_cursor, src, bytes);
    SDL_UnmapGPUTransferBuffer(device, static_upload);
    begin_mesh_copy();
    const SDL_GPUTransferBufferLocation from{static_upload, static_upload_cursor};
    const SDL_GPUBufferRegion to{dst, dst_offset, bytes};
    SDL_UploadToGPUBuffer(mesh_copy_pass, &from, &to, false);
    static_upload_cursor += aligned;
}

bool XboxGraphics::try_static_packed_draw(Cpu& cpu, uint32_t source, unsigned count, PackedSpan& out)
{
    if (!watch_texture_writes || check_geometry || primitive != 6 || transform_mode != 4 ||
        context_write || depth_clip[1] <= 0 || !vertices.empty() || !inline_data.empty() ||
        count < 3 || count > 65535 || fragmented_strip || !strip_indices.empty() ||
        !normal_vertices.empty() || !color_vertices.empty())
        return false;
    const bool normal = vertex_formats[2] == 0x1816;
    if (normal && lighting && check_pbr && !awaiting_garage_probe && !verified_normal_strip)
        return false;
    const unsigned required_slots = normal ? (1u << 0) | (1u << 2) | (1u << 9) :
                                      (1u << 0) | (1u << 3) | (1u << 4) | (1u << 9);
    const unsigned stride = normal ? sizeof(NormalVertex) : sizeof(ColorVertex);
    if ((lighting && !normal) || (active_vertex_slots & required_slots) != required_slots ||
        (active_vertex_slots & ~(required_slots | (7u << 10))) ||
        vertex_formats[0] != ((stride << 8) | 0x32))
        return false;
    const auto base = vertex_offsets[0];
    if (base >= (64u << 20)) return false;
    if (normal)
    {
        if (vertex_offsets[2] != base + offsetof(NormalVertex, normal)) return false;
    }
    else if ((shader_stages > 1 && shader_stages != 0x21) ||
             vertex_formats[3] != 0x1c40 || vertex_formats[4] != 0x1c40 ||
             vertex_offsets[3] != base + 12 || vertex_offsets[4] != base + 16)
        return false;
    for (unsigned slot = 9; slot <= 12; ++slot)
        if ((active_vertex_slots & (1u << slot)) &&
            (vertex_formats[slot] != ((stride << 8) | 0x22) || vertex_offsets[slot] != base + stride - 8))
            return false;
    if (!normal && shader_stages == 0x21)
    {
        const bool base_only = combiners[0].rgb_inputs == 0x08200000 && combiners[1].rgb_inputs == 0x040c0000;
        const bool decal = combiners[1].rgb_inputs == 0x0919390c && (active_vertex_slots & (1u << 10));
        if (!base_only && !decal) return false;
    }
    if (!lighting && use_road_paint && indexed_material && indexed_material_thread == cpu.fs_base &&
        !indexed_car && cpu.eip >= 0x2078f0 && cpu.eip <= 0x207b44 &&
        cpu.rd32(indexed_material + 0x8c) && sgt::host::road_paint_texture(cpu.rd32(indexed_material + 0x90)))
        return false;

    if (static_draws.empty()) static_draws.resize(16384);
    const uint32_t hash = (((source * 31u + count) * 31u + base) ^ (uint32_t(normal) << 31)) * 2654435761u;
    const uint32_t set_base = (hash >> 20) * 4u;
    const auto revision = guest_memory->dma_mapping_revision();
    const auto* index_bytes = cpu.host(source);
    StaticDrawEntry* victim = nullptr;
    for (uint32_t way = 0; way < 4u; ++way)
    {
        auto& candidate = static_draws[set_base + way];
        if (candidate.source == source && candidate.count == count && candidate.vb_base == base &&
            candidate.generation == static_cache_generation && candidate.normal == normal &&
            candidate.dma_revision == revision)
        {
            if (range_pages_clean(candidate.vb_first_page, candidate.vb_last_page, candidate.vb_validated_write) &&
                (candidate.ib_protected ? range_pages_clean(candidate.ib_first_page, candidate.ib_last_page, candidate.ib_validated_write)
                                        : (!candidate.ib_shadow.empty() && !std::memcmp(index_bytes, candidate.ib_shadow.data(), count * 2))))
            {
                latch_static_entry(candidate);
                out.data = candidate.guest_vb_data;
                out.count = count;
                out.normal = normal;
                out.static_vb = true;
                out.static_ib = candidate.indexed;
                out.static_vb_first = candidate.vb_first_vertex;
                out.static_ib_first = candidate.ib_first_index;
                out.static_vb_lowest = candidate.vb_lowest;
                out.static_ib_guest = candidate.guest_ib_data;
                out.pos_first = candidate.pos_first;
                out.pos_mid = candidate.pos_mid;
                out.pos_last = candidate.pos_last;
                out.pos_min = candidate.pos_min;
                out.pos_max = candidate.pos_max;
                out.pos_varies = candidate.pos_varies;
                out.has_bounds = candidate.has_bounds;
                out.rt_positions = &candidate.rt_positions;
                out.rt_indices = &candidate.rt_indices;
                return true;
            }
            victim = &candidate;
            break;
        }
        if (!victim && candidate.generation != static_cache_generation)
            victim = &candidate;
    }
    auto& entry = victim ? *victim : static_draws[set_base + ((static_draw_victim++) & 3u)];

    // Cache miss: inspect index span, arm write-barrier on static guest pages, and upload once to VRAM.
    const auto [lowest, highest] = strip_index_range(index_bytes, count);
    const uint64_t vb_begin = uint64_t(base) + uint64_t(lowest) * stride;
    const uint64_t vb_end = uint64_t(base) + uint64_t(highest + 1u) * stride;
    if (vb_end > (64u << 20)) return false;
    const uint32_t vb_bytes = uint32_t(vb_end - vb_begin);
    uint32_t dma_remaining = 0;
    uint32_t vb_guest_addr = 0;
    if (!guest_memory->try_dma_address(uint32_t(vb_begin), stride, vb_guest_addr, &dma_remaining) || vb_bytes > dma_remaining)
        return false;
    uint32_t vb_fp = 0, vb_lp = 0;
    if (!arm_write_barrier(cpu, vb_guest_addr, vb_bytes, vb_fp, vb_lp)) return false;

    uint32_t ib_fp = 0, ib_lp = 0;
    const bool ib_in_phys = source >= phys_base && uint64_t(source) + count * 2 <= uint64_t(phys_base) + (uint64_t(phys_pages) << 12);
    const bool ib_protected = ib_in_phys && arm_write_barrier(cpu, source, count * 2, ib_fp, ib_lp);
    if (ib_in_phys && !ib_protected) return false; // Hot dynamic index buffer in physical RAM.

    const unsigned range = highest - lowest + 1;
    const bool use_indexed = range <= 65535 && range <= count * 2 + 64;
    const uint32_t upload_verts = use_indexed ? range : count;
    const uint32_t ib_words = use_indexed ? ((count + 1u) & ~1u) : 0u;

    ensure_static_buffers();
    if (static_packed_cursor + upload_verts > static_packed_capacity || static_ib_cursor + ib_words > static_ib_capacity)
        reset_static_cache();
    const auto* vb_src = cpu.host(vb_guest_addr);
    const uint32_t vb_first = static_packed_cursor;
    const auto pack_static = [&](const uint8_t* src_bytes, StaticVertex& dst) {
        if (normal)
        {
            NormalVertex nv;
            std::memcpy(&nv, src_bytes, sizeof(nv));
            dst = {nv.position, nv.normal, 0u, 0u, nv.uv};
        }
        else
        {
            ColorVertex cv;
            std::memcpy(&cv, src_bytes, sizeof(cv));
            dst = {cv.position, 0u, cv.color, cv.secondary, cv.uv};
        }
    };
    std::array<float, 3> pos_first{}, pos_mid{}, pos_last{};
    std::array<float, 3> pos_min{FLT_MAX, FLT_MAX, FLT_MAX}, pos_max{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool pos_varies = false;
    if (use_indexed)
    {
        static_packed_scratch.resize(upload_verts);
        auto& converted = static_packed_scratch;
        for (uint32_t i = 0; i < upload_verts; ++i)
            pack_static(vb_src + size_t(i) * stride, converted[i]);
        upload_static_buffer(static_packed_vb, vb_first * sizeof(StaticVertex), converted.data(), upload_verts * sizeof(StaticVertex));
        static_ib_scratch.assign(ib_words, 0);
        auto& rebased = static_ib_scratch;
        const auto* src_idx = reinterpret_cast<const uint16_t*>(index_bytes);
        for (unsigned i = 0; i < count; ++i)
        {
            const uint16_t r = uint16_t(src_idx[i] - lowest);
            rebased[i] = r;
            const auto& p = converted[r].position;
            if (i == 0) pos_first = p;
            if (i == count / 2) pos_mid = p;
            if (i == count - 1) pos_last = p;
            if (i != 0 && p != pos_first) pos_varies = true;
            for (int k = 0; k < 3; ++k)
            {
                if (p[k] < pos_min[k]) pos_min[k] = p[k];
                if (p[k] > pos_max[k]) pos_max[k] = p[k];
            }
        }
        upload_static_buffer(static_ib, static_ib_cursor * 2, rebased.data(), ib_words * 2);
        entry.rt_positions.resize(upload_verts);
        for (uint32_t i = 0; i < upload_verts; ++i)
            entry.rt_positions[i] = converted[i].position;
        entry.rt_indices.clear();
        if (count >= 3)
        {
            entry.rt_indices.reserve((count - 2u) * 3u);
            for (unsigned t = 0; t + 2u < count; ++t)
            {
                uint32_t i0 = rebased[t], i1 = rebased[t + 1u], i2 = rebased[t + 2u];
                if (t & 1u) std::swap(i0, i1);
                if (i0 == i1 || i1 == i2 || i0 == i2) continue;
                entry.rt_indices.push_back(i0);
                entry.rt_indices.push_back(i1);
                entry.rt_indices.push_back(i2);
            }
        }
    }
    else
    {
        static_packed_scratch.resize(count);
        auto& converted = static_packed_scratch;
        const auto* src_idx = reinterpret_cast<const uint16_t*>(index_bytes);
        for (unsigned i = 0; i < count; ++i)
        {
            pack_static(vb_src + size_t(src_idx[i] - lowest) * stride, converted[i]);
            const auto& p = converted[i].position;
            if (i == 0) pos_first = p;
            if (i == count / 2) pos_mid = p;
            if (i == count - 1) pos_last = p;
            if (i != 0 && p != pos_first) pos_varies = true;
            for (int k = 0; k < 3; ++k)
            {
                if (p[k] < pos_min[k]) pos_min[k] = p[k];
                if (p[k] > pos_max[k]) pos_max[k] = p[k];
            }
        }
        upload_static_buffer(static_packed_vb, vb_first * sizeof(StaticVertex), converted.data(), count * sizeof(StaticVertex));
        entry.rt_positions.resize(count);
        for (unsigned i = 0; i < count; ++i)
            entry.rt_positions[i] = converted[i].position;
        entry.rt_indices.clear();
        if (count >= 3)
        {
            entry.rt_indices.reserve((count - 2u) * 3u);
            for (unsigned t = 0; t + 2u < count; ++t)
            {
                uint32_t i0 = t, i1 = t + 1u, i2 = t + 2u;
                if (t & 1u) std::swap(i0, i1);
                entry.rt_indices.push_back(i0);
                entry.rt_indices.push_back(i1);
                entry.rt_indices.push_back(i2);
            }
        }
    }
    const uint32_t ib_first = static_ib_cursor;
    static_packed_cursor += upload_verts;
    static_ib_cursor += ib_words;

    uint16_t last_idx = 0;
    std::memcpy(&last_idx, index_bytes + (count - 1) * 2, sizeof(last_idx));
    entry.generation = static_cache_generation;
    entry.source = source;
    entry.count = count;
    entry.vb_base = base;
    entry.dma_revision = revision;
    entry.vb_first_page = vb_fp;
    entry.vb_last_page = vb_lp;
    entry.vb_validated_write = texture_write_epoch;
    entry.ib_first_page = ib_fp;
    entry.ib_last_page = ib_lp;
    entry.ib_validated_write = texture_write_epoch;
    entry.normal = normal;
    entry.ib_protected = ib_protected;
    entry.indexed = use_indexed;
    entry.vb_first_vertex = vb_first;
    entry.ib_first_index = ib_first;
    entry.vb_lowest = lowest;
    entry.guest_vb_data = vb_src;
    entry.guest_ib_data = reinterpret_cast<const uint16_t*>(index_bytes);
    entry.pos_first = pos_first;
    entry.pos_mid = pos_mid;
    entry.pos_last = pos_last;
    entry.pos_min = pos_min;
    entry.pos_max = pos_max;
    entry.pos_varies = pos_varies;
    entry.has_bounds = count > 0;
    if (!ib_protected)
    {
        entry.ib_shadow.resize(count);
        std::memcpy(entry.ib_shadow.data(), index_bytes, count * 2);
    }
    else entry.ib_shadow.clear();

    const uint8_t* last_bytes = vb_src + size_t(last_idx - lowest) * stride;
    if (normal)
    {
        NormalVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[2];
        entry.last_attr2 = {};
        entry.last_uv = vertex_attributes[9];
    }
    else
    {
        ColorVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[3];
        entry.last_attr2 = vertex_attributes[4];
        entry.last_uv = vertex_attributes[9];
    }
    out.data = entry.guest_vb_data;
    out.count = count;
    out.normal = normal;
    out.static_vb = true;
    out.static_ib = use_indexed;
    out.static_vb_first = vb_first;
    out.static_ib_first = ib_first;
    out.static_vb_lowest = lowest;
    out.static_ib_guest = entry.guest_ib_data;
    out.pos_first = pos_first;
    out.pos_mid = pos_mid;
    out.pos_last = pos_last;
    out.pos_min = pos_min;
    out.pos_max = pos_max;
    out.pos_varies = pos_varies;
    out.has_bounds = count > 0;
    out.rt_positions = &entry.rt_positions;
    out.rt_indices = &entry.rt_indices;
    return true;
}

bool XboxGraphics::try_static_array_draw(Cpu& cpu, uint32_t start, unsigned count, PackedSpan& out)
{
    if (!watch_texture_writes || check_geometry || primitive != 6 || transform_mode != 4 ||
        context_write || depth_clip[1] <= 0 || !vertices.empty() || !inline_data.empty() ||
        count < 3 || count > 65535 || fragmented_strip || !strip_indices.empty() ||
        !normal_vertices.empty() || !color_vertices.empty())
        return false;
    const bool normal = vertex_formats[2] == 0x1816;
    if (normal && lighting && check_pbr && !awaiting_garage_probe && !verified_normal_strip)
        return false;
    const unsigned required_slots = normal ? (1u << 0) | (1u << 2) | (1u << 9) :
                                      (1u << 0) | (1u << 3) | (1u << 4) | (1u << 9);
    const unsigned stride = normal ? sizeof(NormalVertex) : sizeof(ColorVertex);
    if ((lighting && !normal) || (active_vertex_slots & required_slots) != required_slots ||
        (active_vertex_slots & ~(required_slots | (7u << 10))) ||
        vertex_formats[0] != ((stride << 8) | 0x32))
        return false;
    const auto base = vertex_offsets[0];
    if (base >= (64u << 20)) return false;
    if (normal)
    {
        if (vertex_offsets[2] != base + offsetof(NormalVertex, normal)) return false;
    }
    else if ((shader_stages > 1 && shader_stages != 0x21) ||
             vertex_formats[3] != 0x1c40 || vertex_formats[4] != 0x1c40 ||
             vertex_offsets[3] != base + 12 || vertex_offsets[4] != base + 16)
        return false;
    for (unsigned slot = 9; slot <= 12; ++slot)
        if ((active_vertex_slots & (1u << slot)) &&
            (vertex_formats[slot] != ((stride << 8) | 0x22) || vertex_offsets[slot] != base + stride - 8))
            return false;
    if (!normal && shader_stages == 0x21)
    {
        const bool base_only = combiners[0].rgb_inputs == 0x08200000 && combiners[1].rgb_inputs == 0x040c0000;
        const bool decal = combiners[1].rgb_inputs == 0x0919390c && (active_vertex_slots & (1u << 10));
        if (!base_only && !decal) return false;
    }

    const uint64_t vb_begin = uint64_t(base) + uint64_t(start) * stride;
    const uint64_t vb_end = vb_begin + uint64_t(count) * stride;
    if (vb_end > (64u << 20)) return false;
    const uint32_t key_src = uint32_t(vb_begin) | 0x80000000u; // Distinct from guest index pointers (< 0x80000000 or odd/aligned)
    if (static_draws.empty()) static_draws.resize(16384);
    const uint32_t hash = (((key_src * 31u + count) * 31u + base) ^ (uint32_t(normal) << 31) ^ 0x55555555u) * 2654435761u;
    const uint32_t set_base = (hash >> 20) * 4u;
    const auto revision = guest_memory->dma_mapping_revision();
    StaticDrawEntry* victim = nullptr;
    for (uint32_t way = 0; way < 4u; ++way)
    {
        auto& candidate = static_draws[set_base + way];
        if (candidate.generation == static_cache_generation && candidate.source == key_src &&
            candidate.count == count && candidate.vb_base == base && candidate.normal == normal &&
            !candidate.indexed && candidate.guest_ib_data == nullptr && candidate.dma_revision == revision)
        {
            if (range_pages_clean(candidate.vb_first_page, candidate.vb_last_page, candidate.vb_validated_write))
            {
                latch_static_entry(candidate);
                out.data = candidate.guest_vb_data;
                out.count = count;
                out.normal = normal;
                out.static_vb = true;
                out.static_ib = false;
                out.static_vb_first = candidate.vb_first_vertex;
                out.static_ib_first = 0;
                out.static_vb_lowest = 0;
                out.static_ib_guest = nullptr;
                out.pos_first = candidate.pos_first;
                out.pos_mid = candidate.pos_mid;
                out.pos_last = candidate.pos_last;
                out.pos_min = candidate.pos_min;
                out.pos_max = candidate.pos_max;
                out.pos_varies = candidate.pos_varies;
                out.has_bounds = candidate.has_bounds;
                out.rt_positions = &candidate.rt_positions;
                out.rt_indices = &candidate.rt_indices;
                return true;
            }
            victim = &candidate;
            break;
        }
        if (!victim && candidate.generation != static_cache_generation)
            victim = &candidate;
    }
    auto& entry = victim ? *victim : static_draws[set_base + ((static_draw_victim++) & 3u)];

    const uint32_t vb_bytes = uint32_t(vb_end - vb_begin);
    uint32_t dma_remaining = 0;
    uint32_t vb_guest_addr = 0;
    if (!guest_memory->try_dma_address(uint32_t(vb_begin), stride, vb_guest_addr, &dma_remaining) || vb_bytes > dma_remaining)
        return false;
    uint32_t vb_fp = 0, vb_lp = 0;
    if (!arm_write_barrier(cpu, vb_guest_addr, vb_bytes, vb_fp, vb_lp)) return false;

    ensure_static_buffers();
    if (static_packed_cursor + count > static_packed_capacity)
        reset_static_cache();
    const auto* vb_src = cpu.host(vb_guest_addr);
    const uint32_t vb_first = static_packed_cursor;
    static_packed_scratch.resize(count);
    auto& converted = static_packed_scratch;
    std::array<float, 3> pos_first{}, pos_mid{}, pos_last{};
    std::array<float, 3> pos_min{FLT_MAX, FLT_MAX, FLT_MAX}, pos_max{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool pos_varies = false;
    for (unsigned i = 0; i < count; ++i)
    {
        const uint8_t* src_bytes = vb_src + size_t(i) * stride;
        if (normal)
        {
            NormalVertex nv;
            std::memcpy(&nv, src_bytes, sizeof(nv));
            converted[i] = {nv.position, nv.normal, 0u, 0u, nv.uv};
        }
        else
        {
            ColorVertex cv;
            std::memcpy(&cv, src_bytes, sizeof(cv));
            converted[i] = {cv.position, 0u, cv.color, cv.secondary, cv.uv};
        }
        const auto& p = converted[i].position;
        if (i == 0) pos_first = p;
        if (i == count / 2) pos_mid = p;
        if (i == count - 1) pos_last = p;
        if (i != 0 && p != pos_first) pos_varies = true;
        for (int k = 0; k < 3; ++k)
        {
            if (p[k] < pos_min[k]) pos_min[k] = p[k];
            if (p[k] > pos_max[k]) pos_max[k] = p[k];
        }
    }
    upload_static_buffer(static_packed_vb, vb_first * sizeof(StaticVertex), converted.data(), count * sizeof(StaticVertex));
    static_packed_cursor += count;
    entry.rt_positions.resize(count);
    for (unsigned i = 0; i < count; ++i)
        entry.rt_positions[i] = converted[i].position;
    entry.rt_indices.clear();
    if (count >= 3)
    {
        entry.rt_indices.reserve((count - 2u) * 3u);
        for (unsigned t = 0; t + 2u < count; ++t)
        {
            uint32_t i0 = t, i1 = t + 1u, i2 = t + 2u;
            if (t & 1u) std::swap(i0, i1);
            entry.rt_indices.push_back(i0);
            entry.rt_indices.push_back(i1);
            entry.rt_indices.push_back(i2);
        }
    }

    entry.generation = static_cache_generation;
    entry.source = key_src;
    entry.count = count;
    entry.vb_base = base;
    entry.dma_revision = revision;
    entry.vb_first_page = vb_fp;
    entry.vb_last_page = vb_lp;
    entry.vb_validated_write = texture_write_epoch;
    entry.ib_first_page = entry.ib_last_page = 0;
    entry.ib_validated_write = 0;
    entry.normal = normal;
    entry.ib_protected = true;
    entry.indexed = false;
    entry.vb_first_vertex = vb_first;
    entry.ib_first_index = 0;
    entry.vb_lowest = 0;
    entry.guest_vb_data = vb_src;
    entry.guest_ib_data = nullptr;
    entry.pos_first = pos_first;
    entry.pos_mid = pos_mid;
    entry.pos_last = pos_last;
    entry.pos_min = pos_min;
    entry.pos_max = pos_max;
    entry.pos_varies = pos_varies;
    entry.has_bounds = count > 0;
    entry.ib_shadow.clear();
    const uint8_t* last_bytes = vb_src + size_t(count - 1) * stride;
    if (normal)
    {
        NormalVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[2];
        entry.last_attr2 = {};
        entry.last_uv = vertex_attributes[9];
    }
    else
    {
        ColorVertex last;
        std::memcpy(&last, last_bytes, sizeof(last));
        latch_packed_vertex(last);
        entry.last_pos = vertex_attributes[0];
        entry.last_attr1 = vertex_attributes[3];
        entry.last_attr2 = vertex_attributes[4];
        entry.last_uv = vertex_attributes[9];
    }
    out.data = vb_src;
    out.count = count;
    out.normal = normal;
    out.static_vb = true;
    out.static_ib = false;
    out.static_vb_first = vb_first;
    out.static_ib_first = 0;
    out.static_vb_lowest = 0;
    out.static_ib_guest = nullptr;
    out.pos_first = pos_first;
    out.pos_mid = pos_mid;
    out.pos_last = pos_last;
    out.pos_min = pos_min;
    out.pos_max = pos_max;
    out.pos_varies = pos_varies;
    out.has_bounds = count > 0;
    out.rt_positions = &entry.rt_positions;
    out.rt_indices = &entry.rt_indices;
    return true;
}

uint32_t XboxGraphics::draw_indexed_vertices(Cpu& cpu, std::ostream& log)
{
    if (cpu.eip == 0x2078f0 || cpu.eip == 0x20790d)
    {
        cpu.eip = prepare_indexed_draw(cpu, log);
        if (cpu.eip != 0x207923) return cpu.eip;
    }
    // BeginStateBig returns a reserved ring span, first after SetStateVB and
    // again after each published bulk segment of the same DrawIndexedVertices.
    const bool first = cpu.eip == 0x207923;
    const auto frame = cpu.r[5], ring = cpu.r[0];
    const auto topology = first ? cpu.rd32(frame + 8) : primitive;
    if (first) cpu.r[1] = topology;
    else cpu.r[3] = ring;
    const auto fallback = first ? 0x207926u : 0x207ab0u;
    const auto count = cpu.rd32(frame + 12), source = cpu.rd32(frame + 16);
    const uint64_t source_end = uint64_t(source) + uint64_t(count) * 2;
    if (!topology || topology > 10 || (first && primitive) || cpu.df || !guest_memory ||
        source_end > UINT32_MAX || (source < X86_MMIO_PAGE + 4096u && source_end > X86_MMIO_PAGE) ||
        ring != get || !push_bytes ||
        ring < push_base || cpu.rd32(frame - 8) != 0x214f90 || ring != cpu.rd32(0x214f90))
        return fallback;

    // Single-shot fast path: consume the entire DrawIndexedVertices call at
    // once without splitting into 1022-index bulk chunks or copying indices
    // into the write-only Xbox push buffer.
    if (!check_geometry && first && count <= 65535 && uint64_t(ring) + 16 <= uint64_t(push_base) + push_bytes &&
        !(source < ring + 16 && ring < source_end))
    {
        uint64_t start_cycles = 0;
        if (profile_end_ms) query_thread_cycles(&start_cycles);
        refresh_vertex_pages();
        primitive = topology;
        PackedSpan direct;
        if (count && !try_static_packed_draw(cpu, source, count, direct))
        {
            const auto visit_indices = [&](auto emit) {
                const auto* data = cpu.host(source);
                for (unsigned i = 0; i < count; ++i)
                {
                    uint16_t index;
                    std::memcpy(&index, data + i * 2, sizeof(index));
                    emit(index);
                }
            };
            if (!gather_packed_strip(cpu, count, false, visit_indices, UINT32_MAX, cpu.host(source), &direct))
            {
                if (primitive == 6 && count >= 3 && watch_texture_writes && vertices.empty() &&
                    normal_vertices.empty() && color_vertices.empty() && inline_data.empty() &&
                    strip_indices.empty() && !fragmented_strip)
                {
                    direct.indexed_source = source;
                    direct.count = count;
                }
                else
                {
                    if (!normal_vertices.empty() || !color_vertices.empty()) expand_packed_prefix();
                    vertices.reserve(vertices.size() + count);
                    visit_indices([&](uint32_t index) { fetch_array_vertex(cpu, index); });
                }
            }
        }
        if (profile_end_ms)
        {
            ++profile_sdk_draws;
            if (count >= 62) ++profile_sdk_long;
            if (!vertices.empty() || direct.indexed_source) ++profile_sdk_expanded;
        }
        finish_primitive(cpu, log, (direct.data || direct.static_vb || direct.indexed_source) ? &direct : nullptr);
        if (profile_end_ms)
        {
            profile_indexed_layouts[vertex_formats] += count & ~1u;
            uint64_t end_cycles;
            if (!start_cycles || !query_thread_cycles(&end_cycles))
                throw std::runtime_error("Unable to time native indexed draw");
            record_packed_cost(direct, end_cycles - start_cycles);
            profile_command_cycles += end_cycles - start_cycles;
        }
        cpu.wr32(ring, 0x417fc);
        cpu.wr32(ring + 4, topology);
        cpu.wr32(frame + 12, count / 2);
        return end_indexed_draw(cpu, ring + 8, log);
    }

    const unsigned alignment = first ? ((0u - (ring + 8)) >> 2) & 7 : 0;
    const bool bulk = first ? count >= 62 + alignment * 2 : count >= 1022;
    const unsigned prefix_words = bulk && alignment ? alignment - 1 : 0;
    const unsigned remainder = (count - 2 * prefix_words) % 1022;
    unsigned words = count / 2;
    if (bulk) words = first && remainder >= 62 ? ((remainder / 2 + 1) & ~15u) - 1 : 511;
    const unsigned consumed = bulk ? 2 * (prefix_words + words) : count;
    const unsigned span = (first ? 8 : 0) + (bulk ? alignment * 4 : 0) + 4 + words * 4 +
                          (bulk ? 0 : 8 + (count & 1) * 8);
    if (uint64_t(ring) + span > uint64_t(push_base) + push_bytes ||
        (source < ring + span && ring < source_end)) return fallback;

    uint64_t start_cycles = 0;
    if (profile_end_ms) query_thread_cycles(&start_cycles);
    refresh_vertex_pages();
    primitive = topology;
    const auto visit_indices = [&](auto emit) {
        // The complete source range was checked for wrap and MMIO above.
        const auto* data = cpu.host(source);
        for (unsigned i = 0; i < consumed; ++i)
        {
            uint16_t index;
            std::memcpy(&index, data + i * 2, sizeof(index));
            emit(index);
        }
    };
    PackedSpan direct;
    if (consumed && !gather_packed_strip(cpu, consumed, bulk, visit_indices, UINT32_MAX, cpu.host(source), &direct))
    {
        if (!normal_vertices.empty() || !color_vertices.empty()) expand_packed_prefix();
        vertices.reserve(vertices.size() + consumed);
        visit_indices([&](uint32_t index) { fetch_array_vertex(cpu, index); });
    }
    if (!bulk)
    {
        if (profile_end_ms)
        {
            ++profile_sdk_draws;
            if (!first) ++profile_sdk_long;
            if (!vertices.empty()) ++profile_sdk_expanded;
        }
        finish_primitive(cpu, log, direct.data ? &direct : nullptr);
    }
    if (profile_end_ms)
    {
        profile_indexed_layouts[vertex_formats] += consumed & ~1u;
        uint64_t end_cycles;
        if (!start_cycles || !query_thread_cycles(&end_cycles))
            throw std::runtime_error("Unable to time native indexed draw");
        record_packed_cost(direct, end_cycles - start_cycles);
        profile_command_cycles += end_cycles - start_cycles;
    }

    // Keep the command memory visible to the SDK. Geometry for this span was
    // already read from the caller, so the SDL renderer never decodes its copy.
    uint32_t cursor = ring;
    if (first)
    {
        cpu.wr32(cursor, 0x417fc);
        cpu.wr32(cursor + 4, topology);
        cursor += 8;
    }
    const auto copy_pairs = [&](uint32_t address, unsigned pairs) {
        cpu.wr32(cursor, 0x40001800u + (pairs << 18));
        if (pairs) std::memcpy(cpu.host(cursor + 4), cpu.host(address), pairs * 4);
        cursor += 4 + pairs * 4;
    };
    if (bulk && alignment) copy_pairs(source, prefix_words);
    cpu.wr32(frame + 8, cursor);
    const auto header = cursor;
    copy_pairs(source + prefix_words * 4, words);
    if (bulk)
    {
        // The last MMX iteration leaves the final 64 source bytes in MM0..7.
        const auto next_source = source + 2 * consumed;
        for (unsigned i = 0; i < 8; ++i) cpu.mm[i] = cpu.rd64(next_source - 64 + 8 * i);
        cpu.wr32(frame - 4, words);
        cpu.wr32(frame + 12, count - consumed);
        cpu.wr32(frame + 16, next_source);
        cpu.r[0] = cursor;
        cpu.r[1] = 0x214f90;
        cpu.r[2] = count - consumed;
        cpu.r[3] = header;
        cpu.r[6] = cpu.r[7] = next_source;
        get = cursor;
        cpu.wr32(0x214f90, get);
        cpu.push32(0x204);
        return reserve_indexed_span(cpu, 0x204, 0x207aae, log);
    }
    if (!first) cpu.wr32(frame - 4, 511);
    if (count & 1)
    {
        cpu.wr32(cursor, 0x41808);
        cpu.wr32(cursor + 4, cpu.rd16(source + words * 4));
        cursor += 8;
    }
    cpu.wr32(frame + 12, words);
    return end_indexed_draw(cpu, cursor, log);
}

uint32_t XboxGraphics::end_indexed_draw(Cpu& cpu, uint32_t cursor, std::ostream& log)
{
    cpu.r[1] = cpu.rd32(cpu.r[5] - 8);
    cpu.wr32(cursor, 0x417fc);
    cpu.wr32(cursor + 4, 0);
    cpu.r[0] = cpu.rd32(cpu.r[1] + 8);
    get = cursor + 8;
    cpu.r[7] = cpu.pop32();
    cpu.r[2] = cpu.r[0] & ~0x1800u;
    x86_compare_flags<4>(cpu, (cpu.r[0] >> 8) & 0x10u, 0u);
    cpu.r[6] = cpu.pop32();
    cpu.wr32(cpu.r[1], get);
    cpu.wr32(cpu.r[1] + 8, cpu.r[2]);
    cpu.r[3] = cpu.pop32();
    if (!cpu.zf)
    {
        // SetFence(1) returns to the SDK's normal frame teardown.
        cpu.push32(1);
        cpu.push32(0x207b41);
        const auto next = begin_fence(cpu, log);
        if (next != 0x207b41) return next;
    }
    cpu.r[4] = cpu.r[5];
    cpu.r[5] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t XboxGraphics::draw_vertices(Cpu& cpu, std::ostream& log)
{
    // 0x207876 follows the SDK's array-state setup and ring reservation.
    const auto stack = cpu.r[4], ring = cpu.r[0];
    const auto topology = cpu.r[1] = cpu.rd32(stack + 16);
    const auto start = cpu.rd32(stack + 20), count = cpu.r[7], chunks = cpu.r[6];
    if (!count || !topology || topology > 10 || primitive || !guest_memory ||
        chunks != (count - 1) / 256 + 1 || chunks > 0x7ff || uint64_t(start) + count > 0x1000000 ||
        cpu.r[3] != 0x214f90 || ring != get || !push_bytes || ring < push_base ||
        uint64_t(ring) + 20 + 4 * chunks > uint64_t(push_base) + push_bytes)
        return 0x20787a;

    const auto start_cycles = profile_end_ms ? thread_cycles() : 0;
    refresh_vertex_pages();
    primitive = topology;
    const auto indices = [&](auto emit) {
        for (unsigned i = 0; i < count; ++i) emit(start + i);
    };
    PackedSpan direct;
    if (!try_static_array_draw(cpu, start, count, direct) &&
        !gather_packed_strip(cpu, count, false, indices, start, nullptr, &direct))
    {
        if (watch_texture_writes && !check_geometry && (primitive == 6 || primitive == 7 || primitive == 8) &&
            count >= 3 && count <= polygon_vertices && (primitive == 6 || count >= 4) &&
            vertices.empty() && inline_data.empty() && !fragmented_strip && (active_vertex_slots & 1u))
        {
            direct.deferred_array = true;
            direct.array_start = start;
            direct.count = count;
        }
        else
        {
            vertices.reserve(count);
            indices([&](uint32_t i) { fetch_array_vertex(cpu, i); });
        }
    }
    finish_primitive(cpu, log, (direct.data || direct.static_vb || direct.deferred_array) ? &direct : nullptr);
    if (profile_end_ms)
    {
        ++profile_sdk_arrays;
        const auto cycles = thread_cycles() - start_cycles;
        record_packed_cost(direct, cycles);
        profile_command_cycles += cycles;
    }

    cpu.wr32(ring, 0x417fc);
    cpu.wr32(ring + 4, topology);
    cpu.wr32(ring + 8, 0x40001810 + (chunks << 18));
    uint32_t cursor = ring + 12;
    for (unsigned i = 0; i < count; i += 256, cursor += 4)
        cpu.wr32(cursor, (start + i) | (((std::min)(count - i, 256u) - 1) << 24));
    cpu.wr32(cursor, 0x417fc);
    cpu.wr32(cursor + 4, 0);
    get = cursor + 8;
    cpu.wr32(0x214f90, get);
    cpu.r[0] = cursor - 16;
    cpu.r[1] = start + (chunks - 1) * 256;
    if (chunks > 1) cpu.r[2] = 0;
    return 0x2078d9;
}

uint32_t XboxGraphics::draw_user_vertices(Cpu& cpu, std::ostream& log)
{
    // 0x207794: the SDK has selected the source fields and reserved this
    // batch. Read its user-memory array directly into SDL's vertex input.
    const auto ring = cpu.r[0], frame = cpu.r[5], words = cpu.r[6];
    cpu.r[2] = words;
    const auto count = cpu.rd32(frame - 8), groups = cpu.rd32(frame - 4);
    const auto fields = cpu.rd32(frame - 16), source = cpu.rd32(frame + 8);
    const bool last = cpu.rd32(frame + 12) == 0;
    if (profile_end_ms && !reported_user_layout)
    {
        reported_user_layout = true;
        log << "Race user-memory layout: primitive " << primitive << ", count " << count << ", words " << words
            << ", groups " << groups << ", device 0x" << std::hex << cpu.r[7] << ", table 0x" << fields
            << ", source 0x" << source << ", ring 0x" << ring << ", consumer 0x" << get << std::dec;
        if (fields == 0x214f90 + 0xbd4 && groups <= 16)
            for (unsigned j = 0; j < groups; ++j)
                log << " (" << cpu.rd32(fields + j * 8) << ", " << int32_t(cpu.rd32(fields + j * 8 + 4)) << ")";
        log << ".\n";
    }
    if (!primitive || !count || !words || words > 0x7ff || !groups || groups > 16 ||
        fields != 0x214f90 + 0xbd4 || cpu.r[7] != 0x214f90 || cpu.df || ring != get ||
        !push_bytes || ring < push_base || uint64_t(ring) + 4 + words * 4 + (last ? 8 : 0) > uint64_t(push_base) + push_bytes)
        return 0x207796;

    unsigned components = 0;
    int64_t stride = 0, lowest = 0, highest = 0;
    struct FieldSpec { uint32_t length; int64_t step; };
    FieldSpec specs[16];
    for (unsigned j = 0; j < groups; ++j)
    {
        const auto length = cpu.rd32(fields + j * 8), skip = cpu.rd32(fields + j * 8 + 4);
        if (length > words) return 0x207796;
        components += length;
        lowest = (std::min)(lowest, stride);
        highest = (std::max)(highest, stride + length * 4);
        const int64_t step = int64_t(length) * 4 + int32_t(skip);
        specs[j] = {length, step};
        stride += step;
    }
    if (!components || uint64_t(components) * count != words) return 0x207796;
    const auto last_vertex = stride * (count - 1);
    lowest += source + (std::min)(int64_t(0), last_vertex);
    highest += source + (std::max)(int64_t(0), last_vertex);
    if (lowest < 0 || highest > UINT32_MAX || (lowest < X86_MMIO_PAGE + 4096u && highest > X86_MMIO_PAGE) ||
        (lowest < ring + 12 + words * 4 && highest > ring)) return 0x207796;
    const uint32_t source_end = uint32_t(source + stride * count);

    const auto start_cycles = profile_end_ms ? thread_cycles() : 0;
    const auto first = inline_data.size();
    inline_data.resize(first + words);
    auto* output = inline_data.data() + first;
    const bool contiguous = groups == 1 && stride == components * 4;
    if (contiguous) std::memcpy(output, cpu.host(source), words * 4);
    else
    {
        const uint8_t* src_low = cpu.host(uint32_t(lowest));
        int64_t offset = int64_t(source) - lowest;
        for (unsigned i = 0; i < count; ++i)
            for (unsigned j = 0; j < groups; ++j)
            {
                const auto length = specs[j].length;
                std::memcpy(output, src_low + offset, length * 4);
                output += length;
                offset += specs[j].step;
            }
    }
    if (check_geometry)
    {
        cpu.wr32(ring, 0x40001818 + (words << 18));
        std::memcpy(cpu.host(ring + 4), inline_data.data() + first, words * 4);
    }
    const auto tail = ring + 4 + words * 4;
    if (contiguous && words >= 128)
    {
        const auto lead = ((0u - (ring + 4)) >> 2) & 7;
        const auto vector_end = source + (lead + ((words - lead) & ~15u)) * 4;
        for (unsigned i = 0; i < 8; ++i) cpu.mm[i] = cpu.rd64(vector_end - 64 + i * 8);
        cpu.r[1] = words * 4;
        cpu.r[2] = words - lead;
        cpu.wr32(frame + 16, ring + 4);
    }
    else
    {
        cpu.r[1] = cpu.r[2] = 0;
        cpu.r[6] = source_end;
        cpu.wr32(frame + 16, tail);
    }
    cpu.wr32(frame + 8, source_end);
    cpu.r[0] = tail;
    if (last)
    {
        finish_primitive(cpu, log);
        if (profile_end_ms) ++profile_sdk_user;
        cpu.wr32(tail, 0x417fc);
        cpu.wr32(tail + 4, 0);
    }
    get = tail + (last ? 8 : 0);
    cpu.wr32(0x214f90, get);
    if (profile_end_ms) profile_command_cycles += thread_cycles() - start_cycles;
    return 0x207805;
}

uint32_t XboxGraphics::end_primitive(Cpu& cpu, std::ostream& log)
{
    // D3DDevice_End has reserved space and all preceding vertex writes are visible.
    const auto ring = cpu.r[0];
    cpu.wr32(ring, 0x417fc);
    if (!primitive || cpu.r[6] != 0x214f90 || ring != get || !push_bytes ||
        ring < push_base || uint64_t(ring) + 8 > uint64_t(push_base) + push_bytes)
        return 0x207c49;
    const auto start_cycles = profile_end_ms ? thread_cycles() : 0;
    finish_primitive(cpu, log);
    if (profile_end_ms)
    {
        ++profile_sdk_immediate;
        profile_command_cycles += thread_cycles() - start_cycles;
    }
    cpu.wr32(ring + 4, 0);
    get = ring + 8;
    cpu.wr32(0x214f90, get);
    return 0x207c50;
}

void XboxGraphics::finish_primitive(Cpu& cpu, std::ostream& log, const PackedSpan* direct)
{
    ++completed_draw_count;
    unpack_inline_vertices(cpu);
    if (profile_end_ms)
    {
        ++profile_draws;
        const auto normals = !normal_vertices.empty() && !strip_indices.empty() ? strip_indices.size() : normal_vertices.size();
        const auto colors = !color_vertices.empty() && !strip_indices.empty() ? strip_indices.size() : color_vertices.size();
        if (direct)
        {
            const auto n = strip_indices.empty() ? direct->count : strip_indices.size();
            profile_vertices += n;
            if (!direct->indexed_source && !direct->deferred_array) (direct->normal ? profile_normal_vertices : profile_color_vertices) += n;
        }
        profile_vertices += vertices.size() + colors + normals;
        profile_normal_vertices += normals;
        profile_color_vertices += colors;
    }
    if (primitive == 6 || primitive == 7 || primitive == 8) draw_textured_vertices(cpu, log, direct);
    else draw_quad_strip(cpu, log);
    primitive = 0;
    strip_indices.clear();
    color_vertices.clear();
    normal_vertices.clear();
    fragmented_strip = false;
    reference_vertices.clear();
    vertices.clear();
}

void XboxGraphics::unpack_inline_vertices(Cpu& cpu)
{
    if (inline_data.empty()) return;
    if (!vertices.empty() || !(vertex_formats[0] & 0xf0)) cpu.stop(cpu.eip, "Xbox inline vertex layout");
    struct SlotDesc { uint32_t slot, format, size, words; uint8_t kind; };
    SlotDesc slots[16];
    unsigned slot_count = 0, vertex_words = 0;
    for (auto active = active_vertex_slots; active; active &= active - 1)
    {
        unsigned long slot;
        _BitScanForward(&slot, active);
        const auto format = vertex_formats[slot], size = vertex_sizes[slot];
        if (!size) cpu.stop(cpu.eip, "Xbox vertex attribute format");
        if (size % 4) cpu.stop(cpu.eip, "Xbox subword inline vertex packing");
        const auto type = format & 15;
        uint8_t kind = 0;
        if (type == 2 && size == 16) kind = 4;
        else if (type == 2 && size == 12) kind = 3;
        else if (type == 2 && size == 8) kind = 2;
        else if (type == 0 && size == 4) kind = 5;
        slots[slot_count++] = {slot, format, size, size / 4, kind};
        vertex_words += size / 4;
    }
    const size_t total = inline_data.size();
    if (!vertex_words || (total % vertex_words) != 0) cpu.stop(cpu.eip, "Xbox truncated inline vertex");
    const size_t vcount = total / vertex_words;
    vertices.resize(vcount);
    const uint32_t* src = inline_data.data();
    constexpr float inv255 = 1.f / 255.f;
    Vertex cur = vertex_attributes;
    for (size_t vi = 0; vi < vcount; ++vi)
    {
        for (unsigned si = 0; si < slot_count; ++si)
        {
            const auto& d = slots[si];
            auto& attr = cur[d.slot];
            switch (d.kind)
            {
            case 4:
                std::memcpy(attr.data(), src, 16);
                break;
            case 3:
                std::memcpy(attr.data(), src, 12);
                attr[3] = 1.f;
                break;
            case 2:
                std::memcpy(attr.data(), src, 8);
                attr[2] = 0.f;
                attr[3] = 1.f;
                break;
            case 5:
            {
                const uint32_t w = *src;
                attr = {float((w >> 16) & 255u) * inv255, float((w >> 8) & 255u) * inv255,
                        float(w & 255u) * inv255, float(w >> 24) * inv255};
                break;
            }
            default:
                read_attribute(attr, d.format, src, d.size);
                break;
            }
            src += d.words;
        }
        vertices[vi] = cur;
    }
    vertex_attributes = cur;
    inline_data.clear();
}

static void profile_submission(SDL_GPUDevice* device, Uint64* result)
{
    using Profile = void (SDLCALL *)(SDL_GPUDevice*, Uint64*);
    const auto profile = reinterpret_cast<Profile>(SDL_GetPointerProperty(SDL_GetGPUDeviceProperties(device),
        "sgt.d3d12.profile_submission", nullptr));
    if (profile) profile(device, result);
}

void XboxGraphics::begin_race_profile()
{
    if (!query_thread_cycles(&profile_start_cycles))
        throw std::runtime_error("Cannot measure Xbox game thread cycles");
    profile_command_cycles = profile_comparisons = profile_equal_bytes = profile_compare_ns = 0;
    profile_async_reports = profile_busy_reports = profile_visibility_depth = profile_visibility_shared_submissions = 0;
    profile_rendered_cubes = profile_dense_strip_vertices = profile_contiguous_vertices = profile_mapped_vertices = profile_indexed_polygons = profile_gpu_strips = profile_index_reuses = 0;
    profile_light_rebuilds = profile_light_reuses = profile_light_bank_scans = profile_light_color_calls = 0;
    profile_light_control_entries = profile_color_material_requests = profile_front_material_packets = 0;
    profile_specular_packets = {};
    profile_texture_uploads = profile_texture_buffer_creates = 0;
    profile_direct_ranges = profile_direct_bytes = 0;
    profile_draws = profile_vertices = profile_color_vertices = profile_normal_vertices = profile_uploads = profile_vertex_bytes = 0;
    profile_texgen_packets = profile_material_stages = profile_material_copies = profile_factor_packets = 0;
    profile_mesh_selections = profile_cull_packets = profile_material_draws = profile_fixed_declarations = 0;
    profile_mesh_pass_requests = {};
    profile_transform_products = profile_transform_packets = profile_inverse_transforms = profile_matrix_uploads = profile_transform_upload_rows = 0;
    profile_sampler_packets = profile_texture_stages = profile_texture_matrices = 0;
    profile_sdk_streams = profile_sdk_states = 0;
    profile_state_callers.clear();
    profile_sdk_arrays = profile_sdk_user = profile_sdk_immediate = 0;
    profile_sdk_long = profile_sdk_expanded = profile_sdk_draws = profile_vertex_uniform_reuses = profile_vertex_binding_reuses = profile_pipeline_reuses = 0;
    profile_sampler_reuses = profile_indirect_groups = profile_indirect_draws = 0;
    profile_interleaved_vertices = profile_direct_vertex_bytes = 0;
    profile_packed_cost = {};
    profile_snapshot_next = {};
    profile_sampler_binding_reuses = profile_lighting_uniform_reuses = profile_shared_lighting_bytes = profile_queue_signals = profile_uniform_group_breaks = 0;
    profile_group_state_changes.fill(0);
    profile_sampler_group_changes.fill(0);
    profile_pipeline_break_bits.fill(0);
    profile_pass_end_reasons.fill(0);
    profile_feedback_copies = profile_feedback_reuses = 0;
    profile_nontable_shaders.clear();
    profile_multitexture_groups = profile_multitexture_draws = 0;
    profile_group_pass_ends = 0;
    profile_material_blends = profile_material_blend_writes = 0;
    profile_sdk_fences = 0;
    profile_sdk_texture_binds = 0;
    profile_clean_draws = profile_direct_reservations = 0;
    profile_root_reuses_start = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.root_signature_reuses", 0);
    profile_shared_signals_start = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.shared_list_signals", 0);
    profile_skipped_fence_polls_start = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.skipped_fence_polls", 0);
    profile_submission_sizes = {};
    profile_split_uploads = 0;
    profile_lit_material_hits = profile_lit_material_misses = 0;
    profile_material_decodes = profile_material_reuses = profile_material_rebinds = 0;
    profile_texture_lookup_hits = profile_watched_images = profile_watched_bytes = 0;
    profile_surface_resources = profile_surface_depth = profile_surface_publications = 0;
    profile_multisample_targets = profile_target_viewports = 0;
    profile_surface_bindings = profile_surface_readbacks = profile_surface_readback_ns = 0;
    profile_surface_open_passes = profile_surface_same_targets = 0;
    profile_submission(device, nullptr);
    profile_fences = {};
    profile_hardware_reports = 0;
    profile_fence_kicks = 0;
    profile_idle_methods = profile_semaphores = profile_host_idle = profile_kicks = 0;
    profile_idle_ns = profile_semaphore_ns = profile_fence_reads = profile_fence_wait_ns = 0;
    profile_indexed_layouts.clear();
    profile_nv2a_methods.clear();
    profile_static_expanded_hits = profile_static_expanded_misses = 0;
    profile_expanded_states.clear();
    profile_draw_producers.clear();
    profile_fence_callers.clear();
    profile_kick_callers.clear();
    profile_combined_indexed_kicks = 0;
    profile_end_ms = SDL_GetTicks() + 10000;
}

void XboxGraphics::release_gpu_semaphore(Cpu& cpu, uint32_t value)
{
    const Uint64 start = profile_end_ms ? SDL_GetTicksNS() : 0;
    if ((semaphore_offset & 3) || semaphore_offset > 0x1c)
        cpu.stop(cpu.eip, "Xbox GPU semaphore offset");
    // Defer the GPU signal until the current command list is submitted (at
    // present, readback, buffer wrap, or when guest code blocks on this tag).
    pending_semaphores.push_back({cpu.rd32(0x214f90 + 0x30) + semaphore_offset, value});
    if (start)
    {
        ++profile_semaphores;
        profile_semaphore_ns += SDL_GetTicksNS() - start;
    }
}

uint32_t XboxGraphics::begin_fence(Cpu& cpu, std::ostream& log)
{
    cpu.push32(cpu.r[6]);
    cpu.r[6] = cpu.rd32(0x214f88);
    cpu.r[0] = cpu.rd32(cpu.r[6]);
    const auto limit = cpu.rd32(cpu.r[6] + 4);
    x86_compare_flags<4>(cpu, cpu.r[0], limit);
    cpu.push32(cpu.r[7]);
    if (cpu.r[0] >= limit)
    {
        cpu.push32(0x20b694);
        return 0x20b9f0;
    }
    cpu.eip = 0x20b694;
    return write_fence(cpu, log);
}

uint32_t XboxGraphics::write_fence(Cpu& cpu, std::ostream& log)
{
    // D3D_SetFence has reserved space. Preserve the guest packet and both
    // history tables used when the SDK wraps its command ring.
    const auto device_address = cpu.r[6], ring = cpu.r[0], sp = cpu.r[4];
    const auto tag = cpu.rd32(device_address + 0x2c);
    cpu.r[7] = tag;
    if (device_address != 0x214f90 || !push_bytes || fragmented_strip || ring != get ||
        ring != cpu.rd32(device_address) || ring < push_base || (ring & 3) ||
        uint64_t(ring) + 32 > uint64_t(push_base) + push_bytes)
        return 0x20b697;

    pattern_color = (((ring << 3) | (tag & 31)) << 2) | (cpu.rd32(device_address + 0x40) & 3);
    const auto options = cpu.rd8(sp + 12);
    const uint32_t words[]{0x4a310, pattern_color, 0x41d70, tag, 0x41d90, 0, 0x41d90, 0};
    std::memcpy(cpu.host(ring), words, sizeof(words));
    get = ring + sizeof(words);
    cpu.wr32(device_address, get);
    const auto draws = pending_draw_count;
    const uint64_t start_cycles = profile_end_ms ? thread_cycles() : 0;
    release_gpu_semaphore(cpu, tag);
    if (start_cycles)
    {
        ++profile_sdk_fences;
        const auto cycles = thread_cycles() - start_cycles;
        profile_command_cycles += cycles;
        auto& cost = profile_fence_callers[cpu.rd32(sp + 8)];
        ++cost.releases;
        cost.draws += draws;
        cost.cycles += cycles;
    }
    clear_color = 0;
    consume_commands(cpu, log);

    auto slot = (tag >> 1) & 63;
    cpu.wr32(device_address + 0x64 + slot * 8, tag);
    cpu.wr32(device_address + 0x68 + slot * 8, ring);
    if (options & 1)
    {
        cpu.wr32(sp - 4, cpu.r[5]);
        slot = (cpu.rd32(device_address + 0x34) + 1) & cpu.rd32(device_address + 0x38);
        cpu.wr32(device_address + 0x34, slot);
        cpu.wr32(cpu.rd32(device_address + 0x48) + slot * 8, tag);
        cpu.wr32(cpu.rd32(device_address + 0x48) + slot * 8 + 4, ring);
    }
    cpu.r[1] = slot;
    cpu.r[2] = options;
    x86_compare_flags<4>(cpu, (options & 1) ? slot : 0u, 0);
    // Keep the translated tail for unusual rings and debug kick-offs.
    if (translated_fence_tail || get != ring + sizeof(words) || get != cpu.rd32(device_address) ||
        (!(options & 2) && ((cpu.rd32(device_address + 8) & 0x2004) || cpu.rd32(0x214ae0))))
        return 0x20b715;

    cpu.r[1] = cpu.rd32(device_address + 0x2c) + 2;
    cpu.wr32(device_address + 0x3c, 0);
    cpu.wr32(device_address + 0x2c, cpu.r[1]);
    x86_compare_flags<1>(cpu, options & 2, 0);
    if (!(options & 2))
    {
        // SetFence immediately calls KickOff. Its release already submitted
        // the complete stream, so only polling and publishing PUT/GET remain.
        cpu.push32(0x20b731);
        consume_commands(cpu, log);
        publish_dma_cursor(cpu, device_address);
        cpu.r[4] += 4;
        if (profile_end_ms)
        {
            ++profile_kicks;
            ++profile_fence_kicks;
        }
    }
    cpu.r[0] = cpu.r[7];
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

void XboxGraphics::retire_semaphores(Cpu& cpu, std::ostream& log, bool wait)
{
    if (wait && (!pending_semaphores.empty() || !pending_visibility_reports.empty()))
        submit_draws(true, SubmitPurpose::semaphore);
    if (profile_end_ms && !semaphore_releases.empty()) ++profile_fences.polls;
    while (!semaphore_releases.empty())
    {
        const auto& batch = semaphore_releases.front();
        if (wait)
        {
            if (!SDL_WaitForGPUFences(device, true, &batch.fence->fence, 1))
                throw std::runtime_error(SDL_GetError());
        }
        else if (!SDL_QueryGPUFence(device, batch.fence->fence))
        {
            if (profile_end_ms) ++profile_fences.not_ready;
            break;
        }
        if (profile_end_ms) profile_fences.retired += batch.writes.size();
        // A later completed semaphore must also expose the preceding report.
        if (!visibility_reports.empty()) retire_visibility(cpu, log, false);
        for (const auto& release : batch.writes)
            cpu.wr32(release.address, release.value);
        semaphore_releases.pop_front();
    }
    if (!visibility_reports.empty()) retire_visibility(cpu, log, wait);
}

uint32_t XboxGraphics::read_completion(Cpu& cpu, std::ostream& log)
{
    // Both loads are MOV ECX,[reg] in D3D_BlockOnTime. By the final poll
    // EAX contains the age of the requested tag and ESI the current tag.
    if (profile_end_ms) ++profile_fences.reads;
    const bool polling = cpu.eip == 0x20b877;
    const auto address = cpu.r[polling ? 2 : 0];
    const auto current = polling ? cpu.r[6] : cpu.rd32(cpu.r[6] + 0x2c);
    const auto distance = polling ? cpu.r[0] : current - cpu.rd32(cpu.r[4] + 8);
    if (current - cpu.rd32(address) > distance)
    {
        for (const auto& pending : pending_semaphores)
        {
            if (pending.address == address && current - pending.value <= distance)
            {
                submit_draws(true, SubmitPurpose::semaphore);
                break;
            }
        }
        for (const auto& batch : semaphore_releases)
        {
            bool matched = false;
            for (const auto& release : batch.writes)
            {
                if (release.address == address && current - release.value <= distance)
                {
                    matched = true;
                    break;
                }
            }
            if (!matched) continue;
            const Uint64 start = profile_end_ms ? SDL_GetTicksNS() : 0;
            if (!SDL_WaitForGPUFences(device, true, &batch.fence->fence, 1))
                throw std::runtime_error(SDL_GetError());
            if (start)
            {
                ++profile_fence_reads;
                profile_fence_wait_ns += SDL_GetTicksNS() - start;
            }
            break;
        }
        retire_semaphores(cpu, log, false);
    }
    cpu.r[1] = cpu.rd32(address);
    return cpu.eip + 2;
}

void XboxGraphics::refresh_vertex_pages()
{
    // Cache only successful page translations. A new allocation uses free
    // space, while removing a mapping can invalidate a cached host pointer.
    if (vertex_page_revision != guest_memory->dma_mapping_revision())
    {
        vertex_pages.fill({});
        packed_vertex_span = {};
        vertex_page_revision = guest_memory->dma_mapping_revision();
    }
}

void XboxGraphics::set_vertex_format(unsigned slot, uint32_t value)
{
    vertex_formats[slot] = value;
    vertex_sizes[slot] = attribute_bytes(value);
    if (value & 0xf0) active_vertex_slots |= 1u << slot;
    else active_vertex_slots &= ~(1u << slot);
}

uint32_t XboxGraphics::set_vertex_streams(Cpu& cpu)
{
    // CDevice_SetStateVB has flushed dirty state and reserved its ring span.
    const auto sp = cpu.r[4], ring = cpu.r[0], device_address = cpu.rd32(sp + 0x18);
    const bool formats = (cpu.r[3] & 0x10) != 0;
    if (!push_bytes || ring != get || ring < push_base || (ring & 3) || fragmented_strip ||
        uint64_t(ring) + 196 > uint64_t(push_base) + push_bytes || device_address != 0x214f90)
    {
        cpu.zf = !formats; // TEST BL,0x10 before the original MOV ECX,EAX and JZ.
        cpu.cf = cpu.of = cpu.sf = false;
        cpu.pf = parity(cpu.r[3] & 0x10);
        return 0x210082;
    }

    const auto declaration = cpu.rd32(sp + 0x10), order = cpu.r[5], base_vertex = cpu.r[7];
    uint32_t cursor = ring;
    if (formats)
    {
        cpu.wr32(cursor, 0x401760);
        cursor += 4;
        for (unsigned slot = 0; slot < 16; ++slot)
        {
            const auto element = declaration + 16u * cpu.rd8(order + slot);
            const auto stream = 0x217448u + 12u * cpu.rd32(element + 0x14);
            const auto format = (cpu.rd32(stream) << 8) + cpu.rd32(element + 0x1c);
            cpu.wr32(cursor, format);
            cursor += 4;
            set_vertex_format(slot, format);
        }
    }
    // EDI selects the path. The indexed path reads the base from the caller stack.
    for (unsigned slot = 0; slot < 16; ++slot)
    {
        const auto element = declaration + 16u * cpu.rd8(order + slot);
        // EDX is caller-visible after the last iteration, including unused slots.
        cpu.r[2] = base_vertex ? declaration : element;
        if (cpu.rd32(element + 0x1c) == 2) continue;
        const auto stream = 0x217448u + 12u * cpu.rd32(element + 0x14);
        if (base_vertex) cpu.r[2] = stream;
        const auto buffer = cpu.rd32(stream + 8);
        if (!buffer) continue;
        const auto offset = cpu.rd32(buffer + 4) + cpu.rd32(element + 0x18) + cpu.rd32(stream + 4) +
                            (base_vertex ? cpu.rd32(stream) * cpu.rd32(sp + 0x20) : 0);
        cpu.wr32(cursor, 0x41720 + 4 * slot);
        cpu.wr32(cursor + 4, offset);
        cursor += 8;
        vertex_offsets[slot] = offset;
    }
    if (base_vertex) cpu.wr32(sp + 0x14, 16);
    get = cursor;
    cpu.wr32(device_address, cursor);
    cpu.r[0] = device_address;
    cpu.r[1] = cursor;
    cpu.r[5] = cpu.pop32();
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    x86_compare_flags<4>(cpu, 0x41760, 0x41760);
    if (profile_end_ms) ++profile_sdk_streams;
    return base_vertex ? 0x21019b : 0x210122; // Original ADD ESP and RET.
}

void XboxGraphics::set_combiner_word(uint32_t& current, uint32_t value)
{
    if (current != value)
    {
        material_dirty = true;
        current = value;
    }
}

bool XboxGraphics::apply_render_state(Cpu& cpu, uint32_t method, uint32_t value)
{
    switch (method)
    {
    case 0x300: alpha_test = value != 0; break;
    case 0x304: blend.enable_blend = value != 0; break;
    case 0x308:
        cull_enabled = value != 0;
        rasterizer.cull_mode = cull_enabled ? cull_face : SDL_GPU_CULLMODE_NONE;
        break;
    case 0x39c:
        if (value != 0x404 && value != 0x405) cpu.stop(cpu.eip, "Xbox GPU cull face mode");
        cull_face = value == 0x404 ? SDL_GPU_CULLMODE_FRONT : SDL_GPU_CULLMODE_BACK;
        rasterizer.cull_mode = cull_enabled ? cull_face : SDL_GPU_CULLMODE_NONE;
        break;
    case 0x3a0:
        if (value != 0x900 && value != 0x901) cpu.stop(cpu.eip, "Xbox GPU front face winding");
        rasterizer.front_face = value == 0x900 ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
        break;
    case 0x33c: alpha_compare = comparison(value); break;
    case 0x340: alpha_reference = uint8_t(value); break;
    case 0x344: blend.src_color_blendfactor = blend.src_alpha_blendfactor = blend_factor(value); break;
    case 0x348: blend.dst_color_blendfactor = blend.dst_alpha_blendfactor = blend_factor(value); break;
    case 0x34c: blend_constant_alpha = (value >> 24) / 255.f; break;
    case 0x350: // NV097_SET_BLEND_EQUATION
        switch (value)
        {
        case 0x8006: blend.color_blend_op = SDL_GPU_BLENDOP_ADD; break;
        case 0x8007: blend.color_blend_op = SDL_GPU_BLENDOP_MIN; break;
        case 0x8008: blend.color_blend_op = SDL_GPU_BLENDOP_MAX; break;
        case 0x800a: blend.color_blend_op = SDL_GPU_BLENDOP_SUBTRACT; break;
        case 0x800b: blend.color_blend_op = SDL_GPU_BLENDOP_REVERSE_SUBTRACT; break;
        default: cpu.stop(cpu.eip, "Xbox blend equation");
        }
        blend.alpha_blend_op = blend.color_blend_op;
        break;
    case 0x354: depth_stencil.compare_op = comparison(value); break;
    case 0x358:
        blend.enable_color_write_mask = true;
        blend.color_write_mask = ((value >> 16) & 1) | ((value >> 7) & 2) |
                                 ((value & 1) << 2) | ((value >> 21) & 8);
        break;
    case 0x30c: depth_stencil.enable_depth_test = value != 0; break;
    case 0x32c: depth_stencil.enable_stencil_test = value != 0; break;
    case 0x330: case 0x334: break;
    case 0x338: rasterizer.enable_depth_bias = value != 0; break;
    case 0x384: std::memcpy(&rasterizer.depth_bias_slope_factor, &value, sizeof(float)); break;
    case 0x388: std::memcpy(&rasterizer.depth_bias_constant_factor, &value, sizeof(float)); break;
    case 0x35c: depth_stencil.enable_depth_write = value != 0; break;
    case 0x310: dither_enabled = value != 0; break;
    case 0x318: point_attenuation = value != 0; break;
    case 0x31c: point_smoothing = value != 0; break;
    case 0x320: case 0x324: // D3DDevice_SetRenderState_EdgeAntiAlias
        if (value) cpu.stop(cpu.eip, "Xbox line or polygon smoothing");
        break;
    case 0x43c: point_size = (value & 0x1ff) / 8.0f; break;
    case 0x37c:
        if (value != 0x1d01) cpu.stop(cpu.eip, "Xbox flat shading");
        break;
    case 0x3a4: normalize_normals = value != 0; break;
    case 0x1d78: zmin_max_control = value; break;
    default: return false;
    }
    return true;
}

uint32_t XboxGraphics::write_texture_matrices(Cpu& cpu)
{
    // The SDK has checked the vertex shader and initialized its four-stage loop.
    const auto frame = cpu.r[4], device_address = cpu.r[1];
    for (; cpu.r[5] < 0x40430; cpu.r[5] += 4, cpu.r[6] += 64)
    {
        const auto stage = (cpu.r[5] - 0x40420) / 4;
        const auto state = cpu.rd32(frame + 16);
        cpu.r[0] = state;
        if (stage >= 4 || device_address != 0x214f90 || cpu.r[3] || state != 0x214b60 + stage * 128 ||
            cpu.r[6] != device_address + 0xd0c + stage * 64 || !push_bytes || fragmented_strip ||
            get != cpu.rd32(device_address) || get < push_base || (get & 3) ||
            get >= cpu.rd32(device_address + 4))
            return 0x20f2e4;
        const auto transform = cpu.rd32(state - 28);
        const unsigned bytes = transform ? 76 : 8;
        if (uint64_t(get) + bytes > uint64_t(push_base) + push_bytes) return 0x20f2e4;
        auto& unit = texture_units[stage];
        if (transform)
        {
            const auto coordinates = cpu.rd32(state);
            const auto declaration = cpu.rd32(device_address + 0x794);
            unsigned inputs = coordinates >> 16 ? 3 : (cpu.rd32(declaration + 16) >> ((coordinates % 4) * 8)) & 255;
            if (!inputs) inputs = 2;
            const unsigned outputs = transform & 255;
            const bool projected = (transform & 256) != 0;
            // Two-component inputs expand with a zero Z and feed translation
            // through W. Three-component inputs use all four matrix columns.
            if ((inputs != 2 && inputs != 3) || outputs < 2 || outputs > 4 ||
                (outputs == 2 && projected) || (inputs == 2 && outputs == 4 && !projected))
                return 0x20f2e4;

            const auto source = cpu.r[6] - 44;
            const auto* columns = reinterpret_cast<const float*>(cpu.host(source));
            auto x = _mm_loadu_ps(columns);
            auto y = _mm_loadu_ps(columns + 4);
            auto z = inputs == 3 ? _mm_loadu_ps(columns + 8) : _mm_setzero_ps();
            auto w = _mm_loadu_ps(columns + 4 * inputs);
            // FLD/FSTP can quiet signaling NaNs. Keep their original handling.
            const auto unordered = _mm_or_ps(_mm_cmpunord_ps(y, y),
                _mm_or_ps(_mm_cmpunord_ps(z, z), _mm_cmpunord_ps(w, w)));
            if (_mm_movemask_ps(unordered)) return 0x20f2e4;
            _MM_TRANSPOSE4_PS(x, y, z, w);
            if (outputs < 4)
            {
                w = projected ? z : _mm_set_ps(1.f, 0.f, 0.f, 0.f);
                if (outputs == 2 || projected) z = _mm_setzero_ps();
            }
            _mm_storeu_ps(unit.matrix.data(), x);
            _mm_storeu_ps(unit.matrix.data() + 4, y);
            _mm_storeu_ps(unit.matrix.data() + 8, z);
            _mm_storeu_ps(unit.matrix.data() + 12, w);
            cpu.wr32(frame + 24, coordinates & 0xffff0000);
            cpu.wr32(get + 8, cpu.rd32(frame + 20) + cpu.r[6]);
            std::memcpy(cpu.host(get + 12), unit.matrix.data(), sizeof(unit.matrix));
            // All rows pop the same x87 lanes. Only the last row survives.
            const auto last = source + (outputs - 1) * 4;
            cpu.r[2] = cpu.rd32(last);
            for (unsigned i = 0; i < inputs; ++i)
                cpu.fpr[(cpu.ftop + 7 - i) & 7] = cpu.rdf32(last + 16 * (inputs - i));
            if (profile_end_ms) ++profile_texture_matrices;
        }
        cpu.wr32(get, cpu.r[5]);
        cpu.wr32(get + 4, transform != 0);
        unit.matrix_enabled = transform != 0;
        get += bytes;
        cpu.wr32(device_address, get);
        cpu.r[0] = transform ? device_address : get;
        cpu.r[7] = state + 128;
        cpu.wr32(frame + 16, cpu.r[7]);
        x86_compare_flags<4>(cpu, cpu.r[5] + 4, 0x40430);
        if (profile_end_ms) ++profile_texture_stages;
    }
    return 0x20f606;
}

uint32_t XboxGraphics::write_texture_states(Cpu& cpu)
{
    const auto sp = cpu.r[4], device_address = cpu.rd32(sp + 4);
    uint32_t mask = cpu.rd32(sp + 8);
#ifdef _MSC_VER
    const unsigned stages = __popcnt(mask & 15);
#else
    const unsigned stages = static_cast<unsigned>(__builtin_popcount(mask & 15));
#endif
    const uint64_t end = uint64_t(get) + stages * 20;
    if (device_address != 0x214f90 || !push_bytes || get != cpu.rd32(device_address) ||
        get < push_base || (get & 3) || fragmented_strip || end > uint64_t(push_base) + push_bytes ||
        (stages && end - 20 >= cpu.rd32(device_address + 4)))
    {
        x86_compare_flags<4>(cpu, sp, 24);
        cpu.r[4] -= 24;
        return 0x20eec3; // The SDK can reserve or wrap the ring before any stage.
    }

    // Preserve the SDK stack frame for its original epilogue and the caller.
    cpu.r[4] -= 24;
    cpu.push32(cpu.r[3]);
    cpu.push32(cpu.r[5]);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const uint32_t frame = cpu.r[4];
    for (unsigned stage = 0; stage < 4; ++stage, mask >>= 1)
    {
        if (!(mask & 1)) continue;
        const uint32_t state = 0x214af4 + stage * 128;
        const uint32_t method = 0x1b14 + stage * 64;
        const uint32_t address = ((cpu.rd32(state + 4) << 8 | cpu.rd32(state)) << 8) |
            cpu.rd32(0x214e78 + 4 * cpu.rd16(state + 0x6c)) | cpu.rd32(state - 4);
        uint32_t control = cpu.rd32(state + 0x18) << 26 | cpu.rd32(state + 0x28) |
            cpu.rd32(state + 0x20) | 0x3ffc0;
        if (cpu.rd32(device_address + 0xf88 + stage * 4)) control |= 0x40000000;
        auto min_filter = cpu.rd32(state + 12), mag_filter = cpu.rd32(state + 8);
        uint32_t mode = 0x2000;
        if (min_filter > 3 || mag_filter > 3)
        {
            if (min_filter == 5 || mag_filter == 5) mode = 0x4000;
            mode |= 0x70000;
            min_filter = 2;
            mag_filter = 4;
        }
        else if (min_filter == 3 || mag_filter == 3)
        {
            const auto anisotropy = cpu.rd32(state + 0x1c);
            min_filter = mag_filter = anisotropy ? 2 : 1;
            if (anisotropy) control |= (anisotropy - 1) << 4;
        }
        cpu.wr32(device_address + 0x774 + stage * 4, control | 0x40000000);
        cpu.wr32(frame + 16, mode);
        cpu.wr32(frame + 32, cpu.rd32(state + 0x14));
        cpu.wr32(frame + 36, address);
        cpu.fpush(cpu.rdf32(frame + 32));
        cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(device_address + 0x968));
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2b27a0));
        cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(0x29ac44));
        const float bias = float(cpu.st(0));
        cpu.fpop();
        cpu.wrf32(frame - 4, bias);
        cpu.wr32(frame - 8, 0x20efe6);
        const auto bias_bits = uint32_t(std::clamp(_mm_cvttss_si32(_mm_set_ss(bias)), -4096, 4095)) & 8191;
        const auto format = cpu.rd32(state + 0x2c) < 25 ? cpu.rd32(state + 0x24) : 0xc0000000u;
        const auto filter = bias_bits | cpu.rd32(0x213044 + 4 * (cpu.rd32(state + 16) + 3 * min_filter)) |
            (mag_filter << 24) | format | mode;
        const std::array<uint32_t, 5> packet{0x80000 + method - 12, address, control, 0x40000 + method, filter};
        std::memcpy(cpu.host(get), packet.data(), sizeof(packet));
        get += sizeof(packet);
        cpu.wr32(device_address, get);
        // No draw can observe the intermediate registers within this packet.
        texture_units[stage].address_mode = address;
        texture_units[stage].control = control;
        set_texture_register(cpu, method, filter);
        cpu.r[3] = device_address;
        cpu.r[5] = filter;
    }
    cpu.r[0] = 0;
    cpu.r[1] = device_address + 0x784;
    cpu.r[2] = mask;
    cpu.r[6] = 0x214cf4;
    cpu.r[7] = 0x41c14;
    cpu.wr32(frame + 20, cpu.r[7]);
    cpu.wr32(frame + 24, cpu.r[1]);
    cpu.wr32(frame + 28, 0);
    cpu.wr32(sp + 8, mask);
    x86_compare_flags<4>(cpu, 1, 1);
    if (profile_end_ms) profile_sampler_packets += stages;
    return 0x20f09b;
}

uint32_t XboxGraphics::set_material_blend(Cpu& cpu, std::ostream& log)
{
    const bool source = cpu.eip == 0x1720a0;
    const unsigned shift = source ? 7 : 11;
    const auto flags = cpu.rd8(0x628d19) ? cpu.rd32(0x628cfc) : cpu.rd32(cpu.r[4] + 4);
    const auto selector = (flags >> shift) & 15;
    const uint32_t cache = source ? 0x631be0 : 0x631be4;
    const auto previous = cpu.rd32(cache);
    cpu.r[0] = selector << shift;
    if (profile_end_ms) ++profile_material_blends;
    if (selector) cpu.push32(cpu.r[6]);

    if (selector > 5)
        x86_compare_flags<4>(cpu, cpu.r[0], 5u << shift);
    else
    {
        constexpr uint32_t factors[2][6] = {{0, 1, 0x302, 0x303, 0x300, 0x301},
                                             {0, 1, 0x302, 0x303, 0x306, 0x307}};
        const auto factor = factors[source][selector];
        if (selector) cpu.r[6] = factor;
        else cpu.r[0] = previous;
        x86_compare_flags<4>(cpu, previous, factor);
        if (previous != factor)
        {
            cpu.wr32(cache, factor);
            cpu.r[1] = source ? 0x40344 : 0x40348;
            cpu.r[2] = factor;
            const auto after_state = source ? (selector ? 0x172147u : 0x1720dbu)
                                            : (selector ? 0x172207u : 0x17219bu);
            cpu.push32(after_state);
            cpu.eip = 0x204200;
            if (profile_end_ms) ++profile_material_blend_writes;
            const auto next = set_simple_render_state(cpu, log);
            if (next != after_state) return next; // SDK ring pressure resumes at MakeSpace.
            cpu.wr32(source ? 0x214de8 : 0x214dec, factor);
        }
    }
    if (selector) cpu.r[6] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & 0xffffff00u) | 1;
    return cpu.pop32();
}

bool XboxGraphics::can_fast_simple_states(const Cpu& cpu, unsigned count) const
{
    const auto ring = cpu.rd32(0x214f90);
    const uint32_t bytes = count * 8u;
    return ring == get && push_bytes && ring >= push_base &&
           uint64_t(ring) + bytes <= uint64_t(push_base) + push_bytes &&
           ring + bytes < cpu.rd32(0x214f94) && !(ring & 3) && !fragmented_strip && !check_geometry;
}

bool XboxGraphics::try_simple_render_state(Cpu& cpu, uint32_t packet, uint32_t value)
{
    const auto ring = cpu.rd32(0x214f90);
    if (ring != get || !push_bytes || fragmented_strip || check_geometry ||
        (packet & ~0x1ffcu) != 0x40000)
        return false;
    return apply_render_state(cpu, packet & 0x1ffc, value);
}

bool XboxGraphics::try_color_write_mask(Cpu& cpu, uint32_t value)
{
    const auto ring = cpu.rd32(0x214f90);
    if (ring != get || !push_bytes || fragmented_strip || check_geometry)
        return false;
    blend.enable_color_write_mask = true;
    blend.color_write_mask = ((value >> 16) & 1) | ((value >> 7) & 2) |
                             ((value & 1) << 2) | ((value >> 21) & 8);
    return true;
}

uint32_t XboxGraphics::set_simple_render_state(Cpu& cpu, std::ostream& log)
{
    // D3DDevice_SetRenderState_Simple reserves one header and value.
    const auto ring = cpu.rd32(0x214f90), next = ring + 8;
    const auto limit = cpu.rd32(0x214f94);
    cpu.r[0] = next;
    x86_compare_flags<4>(cpu, next, limit);
    if (next >= limit) return 0x20421c; // SDK MakeSpace preserves ECX/EDX and retries.

    const auto packet = cpu.r[1], value = cpu.r[2];
    cpu.wr32(0x214f90, next);
    const auto caller = cpu.pop32();
    if (ring == get && push_bytes && ring >= push_base && uint64_t(ring) + 8 <= uint64_t(push_base) + push_bytes &&
        !(ring & 3) && !fragmented_strip && (packet & ~0x1ffcu) == 0x40000 &&
        apply_render_state(cpu, packet & 0x1ffc, value))
    {
        if (check_geometry)
        {
            cpu.wr32(ring, packet);
            cpu.wr32(ring + 4, value);
        }
        get = next;
        if (profile_end_ms)
        {
            ++profile_sdk_states;
            ++profile_state_callers[caller];
        }
        return caller;
    }
    cpu.wr32(ring, packet);
    cpu.wr32(ring + 4, value);
    consume_commands(cpu, log);
    return caller;
}

void XboxGraphics::process_commands(Cpu& cpu, std::ostream& log, uint32_t put)
{
    refresh_vertex_pages();
    uint64_t start_cycles = 0;
    if (profile_end_ms) query_thread_cycles(&start_cycles);
    if (put < push_base || put > push_base + push_bytes || (put & 3))
        throw std::runtime_error("Invalid Xbox GPU command cursor");
    while (get != put)
    {
        if (get >= push_base + push_bytes) cpu.stop(cpu.eip, "Xbox GPU command ring overrun");
        const auto packet = cpu.rd32(get);
        if (get > put && packet == ((push_base & 0x0fffffff) | 1))
        {
            get = push_base;
            continue;
        }
        const auto end = get > put ? push_base + push_bytes : put;
        const auto count = (packet >> 18) & 0x7ff;
        get += 4;
        const auto channel = (packet >> 13) & 7;
        // DrawIndexedVertices may emit an empty index packet at a segment
        // boundary. The header advances GET, with no method writes to issue.
        if ((packet & 0xa0030003) || count > (end - get) / 4)
        {
            log << "Xbox push header 0x" << std::hex << packet << " at 0x" << get - 4
                << ", producer 0x" << put << ", ring 0x" << push_base << std::dec << '\n' << std::flush;
            cpu.stop(cpu.eip, "Xbox GPU command header or length");
        }
        auto method = packet & 0x1ffc;
        if (profile_end_ms) ++profile_nv2a_methods[method];
        // Indexed strips emit one non-incrementing packet containing pairs of vertex indices.
        if (!channel && method == 0x1800 && (packet & 0x40000000))
        {
            if (!count) continue;
            if (profile_end_ms) profile_indexed_layouts[vertex_formats] += 2 * count;
            if (read_packed_strip(cpu, count, end)) continue;
            if (fragmented_strip) expand_packed_prefix();
            vertices.reserve(vertices.size() + 2 * count);
            // Other primitives and shaders still need expanded vertices. These
            // retail interleaved arrays share one DMA record per index and can
            // feed several texture coordinates from the same two floats.
            const bool normal = vertex_formats[0] == 0x1832;
            const unsigned stride = normal ? 24 : 28;
            const unsigned fields = (1u << 0) | (1u << 9) |
                (normal ? 1u << 2 : (1u << 3) | (1u << 4));
            const uint32_t base = vertex_offsets[0];
            bool interleaved = primitive && inline_data.empty() && base < (64u << 20) &&
                (active_vertex_slots & ~(7u << 10)) == fields &&
                (normal ? vertex_formats[2] == 0x1816 && vertex_offsets[2] == base + 12 :
                 vertex_formats[0] == 0x1c32 && vertex_formats[3] == 0x1c40 &&
                 vertex_formats[4] == 0x1c40 && vertex_offsets[3] == base + 12 && vertex_offsets[4] == base + 16);
            for (unsigned slot = 9; interleaved && slot <= 12; ++slot)
                if (active_vertex_slots & (1u << slot))
                    interleaved = vertex_formats[slot] == ((stride << 8) | 0x22) &&
                                  vertex_offsets[slot] == base + stride - 8;
            unsigned expanded = 0;
            const auto fetch = [&](uint32_t index) {
                const uint32_t address = base + index * stride;
                const unsigned offset = address & 4095;
                if (!interleaved || offset + stride > 4096 || address + stride > (64u << 20))
                {
                    fetch_array_vertex(cpu, index);
                    return;
                }
                const auto page_base = address & ~4095u;
                const auto* record = vertex_page(cpu, page_base) + offset;
                read_attribute(vertex_attributes[0], 0x32, record, 12);
                if (normal) read_attribute(vertex_attributes[2], 0x16, record + 12, 4);
                else
                {
                    read_attribute(vertex_attributes[3], 0x40, record + 12, 4);
                    read_attribute(vertex_attributes[4], 0x40, record + 16, 4);
                }
                read_attribute(vertex_attributes[9], 0x22, record + stride - 8, 8);
                for (unsigned slot = 10; slot <= 12; ++slot)
                    if (active_vertex_slots & (1u << slot)) vertex_attributes[slot] = vertex_attributes[9];
                vertices.push_back(vertex_attributes);
                ++expanded;
            };
            const auto first_vertex = vertices.size();
            const auto packet_start = get;
            const auto initial_latches = vertex_attributes;
            for (uint32_t i = 0; i < count; ++i, get += 4)
            {
                const auto pair = cpu.rd32(get);
                fetch(pair & 0xffff);
                fetch(pair >> 16);
            }
            if (profile_end_ms && expanded)
            {
                profile_interleaved_vertices += expanded;
                profile_expanded_states[{primitive, transform_mode, shader_stages, unsigned(first_vertex != 0)}] += expanded;
            }
            if (check_geometry && expanded)
            {
                vertex_attributes = initial_latches;
                for (uint32_t i = 0; i < 2 * count; ++i)
                {
                    fetch_array_vertex<true>(cpu, cpu.rd16(packet_start + 2 * i));
                    if (std::memcmp(&vertices[first_vertex + i], &vertices.back(), sizeof(Vertex)))
                        cpu.stop(cpu.eip, "Xbox interleaved vertex differs from per-array fetch");
                    vertices.pop_back();
                }
            }
            continue;
        }
        if (fragmented_strip && !(packet == 0x417fc && !cpu.rd32(get)))
            expand_packed_prefix();
        // Fast paths for the highest-frequency NV2A packets during race rendering:
        // transform uploads (0xb00..0xbfc), load indices (0x1ea4/0x1e9c), viewport/depth clip,
        // sample mask, and fog enable account for >80% of all push-buffer packets.
        if (!channel)
        {
            if (packet == 0x41ea4)
            {
                constant_load = cpu.rd32(get);
                get += 4;
                continue;
            }
            if (packet == 0x41e9c)
            {
                program_load = cpu.rd32(get);
                get += 4;
                continue;
            }
            if (!(packet & 0x40000000) && method >= 0xb00 && method < 0xc00 &&
                !(method & 15) && count && !(count & 3) && count <= (0x80 - (method & 0x7f)) / 4)
            {
                const bool instruction = method < 0xb80;
                auto& index = instruction ? program_load : constant_load;
                const auto rows = count / 4;
                const auto capacity = instruction ? vertex_program.size() : vertex_constants.size();
                if (index <= capacity - rows)
                {
                    auto* destination = instruction ? vertex_program.data() : vertex_constants.data();
                    std::memcpy(destination + index, cpu.host(get), count * sizeof(uint32_t));
                    if (profile_end_ms) profile_transform_upload_rows += rows;
                    index += rows;
                    get += count * sizeof(uint32_t);
                    continue;
                }
            }
            if (packet == 0x100a20 || packet == 0x100af0)
            {
                auto& vector = packet == 0x100a20 ? viewport_offset : viewport_scale;
                auto& constant = vertex_constants[packet == 0x100a20 ? 59 : 58];
                std::memcpy(vector.data(), cpu.host(get), 16);
                std::memcpy(constant.data(), vector.data(), 16);
                get += 16;
                continue;
            }
            if (packet == 0x80394 && logged_viewport)
            {
                std::memcpy(depth_clip.data(), cpu.host(get), 8);
                get += 8;
                continue;
            }
            if (packet == 0x41d7c)
            {
                const auto value = cpu.rd32(get);
                if (value & 0xffff) cpu.stop(cpu.eip, "Xbox multisampling or sample alpha");
                sample_mask = value >> 16;
                get += 4;
                continue;
            }
            if (packet == 0x402a4)
            {
                fog_enabled = cpu.rd32(get) != 0;
                get += 4;
                continue;
            }
        }
        if (packet == 0x40100 && end - (get - 4) >= 192 && cpu.rd32(get + 4) == 0x4020c)
        {
            const auto ring = get - 4;
            const auto pitch = cpu.rd32(ring + 12), color = cpu.rd32(ring + 44), depth = cpu.rd32(ring + 76);
            const auto words = surface_binding(pitch, color, depth);
            if (!std::memcmp(cpu.host(ring), words.data(), sizeof(words)) &&
                !std::memcmp(cpu.host(ring + sizeof(words)), words.data(), sizeof(words)))
            {
                color_pitch = pitch & 0xffff;
                depth_pitch = pitch >> 16;
                const bool open_pass = profile_end_ms && mesh_pass && !mirror_active && !limit_hud && !swizzled_color_descriptor;
                const auto previous_color = color_target, previous_depth = depth_target;
                order_gpu_work();
                bind_surface(cpu, color, false, log);
                order_gpu_work();
                bind_surface(cpu, depth, true, log);
                order_gpu_work();
                // The second sequence binds the same attachments. There are
                // no draws or copies between it and the first sequence.
                get = ring + 2 * sizeof(words);
                if (profile_end_ms)
                {
                    ++profile_surface_bindings;
                    if (open_pass)
                    {
                        ++profile_surface_open_passes;
                        if (color_target == previous_color && depth_target == previous_depth) ++profile_surface_same_targets;
                    }
                    profile_idle_methods += 3;
                }
                continue;
            }
        }
        // The SDK publishes these color-material methods together. Bind the
        // complete front-face state before the next draw consumes its uniforms.
        if (packet == 0x40294 && end - get >= 68 &&
            cpu.rd32(get + 4) == 0x40314 && cpu.rd32(get + 12) == 0x403b8 &&
            cpu.rd32(get + 20) == 0x40298 && cpu.rd32(get + 28) == 0xc0a10 &&
            cpu.rd32(get + 44) == 0xc03a8 && cpu.rd32(get + 60) == 0x403b4)
        {
            light_control = cpu.rd32(get);
            lighting = cpu.rd32(get + 8) != 0;
            specular = cpu.rd32(get + 16) != 0;
            color_material = cpu.rd32(get + 24);
            std::memcpy(scene_ambient.data(), cpu.host(get + 32), 3 * sizeof(float));
            std::memcpy(material_emission_alpha.data(), cpu.host(get + 48), 3 * sizeof(float));
            material_emission_alpha[3] = cpu.rdf32(get + 64);
            get += 68;
            if (profile_end_ms) ++profile_front_material_packets;
            continue;
        }
        if (packet == 0x40314 && end - get >= 20 &&
            cpu.rd32(get + 4) == 0x403b8 && cpu.rd32(get + 12) == 0x40294)
        {
            lighting = cpu.rd32(get) != 0;
            specular = cpu.rd32(get + 8) != 0;
            light_control = cpu.rd32(get + 16);
            get += 20;
            continue;
        }
        // The SDK emits the six front specular coefficients together at 0x20f900.
        if (packet == 0x1809e0)
        {
            std::memcpy(specular_parameters.data(), cpu.host(get), sizeof(specular_parameters));
            get += sizeof(specular_parameters);
            continue;
        }
        // An incrementing light packet can cover adjacent fields within one NV097 light.
        if (!channel && !(packet & 0x40000000) && method >= 0x1000 && method < 0x1400)
        {
            const auto bank = (method - 0x1000) / 0x80;
            auto& light = light_parameters[bank];
            const auto field = (method & 0x7f) / 4;
            if (field < light.size() && count <= light.size() - field)
            {
                const auto* payload = cpu.host(get);
                const auto bytes = count * sizeof(float);
                if (!shader_lights_dirty && ((light_mask >> (2 * bank)) & 3))
                    shader_lights_dirty = std::memcmp(light.data() + field, payload, bytes) != 0;
                std::memcpy(light.data() + field, payload, bytes);
                get += count * sizeof(float);
                continue;
            }
        }
        // The viewport setter publishes its surface clip and inclusive window
        // bounds together. Apply the complete packet to native draw state.
        if (packet == 0x80200 && end - get >= 32 && cpu.rd32(get + 8) == 0x402b4 &&
            !cpu.rd32(get + 12) && cpu.rd32(get + 16) == 0x402c0 && cpu.rd32(get + 24) == 0x402e0)
        {
            const auto horizontal = cpu.rd32(get), vertical = cpu.rd32(get + 4);
            const auto window_x = cpu.rd32(get + 20), window_y = cpu.rd32(get + 28);
            surface_clip = {int(horizontal & 0xffff), int(vertical & 0xffff), int(horizontal >> 16), int(vertical >> 16)};
            window_clip.x = window_x & 0xffff;
            window_clip.y = window_y & 0xffff;
            window_clip.w = int(window_x >> 16) - window_clip.x + 1;
            window_clip.h = int(window_y >> 16) - window_clip.y + 1;
            viewport_start = get - 4;
            get += 32;
            continue;
        }
        // The SDK writes one transposed matrix as sixteen consecutive NV097 methods.
        if ((packet & ~0x1ffcu) == (16u << 18) && !(method & 63) &&
            method >= 0x440 && method < 0x7c0)
        {
            auto& matrix = method == 0x440 ? projection_matrix :
                           method < 0x580 ? model_view[(method - 0x480) / 64] :
                           method < 0x680 ? inverse_model_view[(method - 0x580) / 64] :
                           method == 0x680 ? composite_matrix : texture_units[(method - 0x6c0) / 64].matrix;
            std::memcpy(matrix.data(), cpu.host(get), sizeof(matrix));
            get += sizeof(matrix);
            if (profile_end_ms) ++profile_matrix_uploads;
            continue;
        }
        for (uint32_t i = 0; i < count; ++i, get += 4)
        {
            const auto value = cpu.rd32(get);
            const int low = value & 0xffff, high = value >> 16;
            if (channel)
            {
                // 0x20a270 binds NV044 to subchannel 5. SetFence writes the
                // packed DMA position and fence tag to pattern color zero.
                if (channel != 5 || method != 0x310) cpu.stop(cpu.eip, "Xbox GPU subchannel method");
                pattern_color = value;
            }
            else if (method >= 0x1b00 && method < 0x1c00)
                set_texture_register(cpu, method, value);
            else if (method >= 0x9c0 && method < 0x9cc)
                fog_parameters[(method - 0x9c0) / 4] = cpu.rdf32(get);
            else if (method >= 0x9d0 && method < 0x9e0)
                fog_plane[(method - 0x9d0) / 4] = cpu.rdf32(get);
            else if (method >= 0x9e0 && method < 0x9f8)
                specular_parameters[(method - 0x9e0) / 4] = cpu.rdf32(get);
            else if (method >= 0x3a8 && method <= 0x3b4)
                material_emission_alpha[(method - 0x3a8) / 4] = cpu.rdf32(get);
            else if (method >= 0xa10 && method < 0xa1c)
                scene_ambient[(method - 0xa10) / 4] = cpu.rdf32(get);
            else if (method >= 0xa30 && method < 0xa50)
                point_parameters[(method - 0xa30) / 4] = cpu.rdf32(get);
            else if (method >= 0xa50 && method < 0xa60)
                eye_position[(method - 0xa50) / 4] = cpu.rdf32(get);
            else if (method >= 0x1000 && method < 0x1400 && (method & 0x7f) <= 0x70)
            {
                // NV097 front-light banks run from ambient RGB through local attenuation XYZ.
                const auto bank = (method - 0x1000) / 0x80;
                auto& field = light_parameters[bank][(method & 0x7f) / 4];
                if (!shader_lights_dirty && ((light_mask >> (2 * bank)) & 3))
                    shader_lights_dirty = std::memcmp(&field, &value, sizeof(value)) != 0;
                std::memcpy(&field, &value, sizeof(value));
            }
            else if (method >= 0xb00 && method < 0xc00)
            {
                const bool instruction = method < 0xb80;
                auto& index = instruction ? program_load : constant_load;
                if (index >= (instruction ? vertex_program.size() : vertex_constants.size()))
                    cpu.stop(cpu.eip, "Xbox transform memory overflow");
                const unsigned component = (method >> 2) & 3;
                auto& row = instruction ? vertex_program[index] : vertex_constants[index];
                row[component] = value;
                if (component == 3) ++index;
            }
            else if (method >= 0x1720 && method < 0x1760)
                vertex_offsets[(method - 0x1720) / 4] = value;
            else if (method >= 0x1760 && method < 0x17a0)
            {
                const unsigned slot = (method - 0x1760) / 4;
                set_vertex_format(slot, value);
            }
            else if (method >= 0x1940 && method < 0x1980)
            {
                const auto slot = (method - 0x1940) / 4;
                for (unsigned component = 0; component < 4; ++component)
                    vertex_attributes[slot][component] = ((value >> (component * 8)) & 255) / 255.0f;
                if (!slot && primitive) vertices.push_back(vertex_attributes);
            }
            else if (method >= 0x1a00 && method < 0x1b00)
            {
                const auto slot = (method - 0x1a00) / 16, component = (method >> 2) & 3;
                vertex_attributes[slot][component] = cpu.rdf32(get);
                if (!slot && component == 3 && primitive) vertices.push_back(vertex_attributes);
            }
            else if (method >= 0x1880 && method < 0x1900)
            {
                const auto slot = (method - 0x1880) / 8, component = (method >> 2) & 1;
                auto& attr = vertex_attributes[slot];
                attr[component] = cpu.rdf32(get);
                attr[2] = 0;
                attr[3] = 1;
                if (!slot && component && primitive) vertices.push_back(vertex_attributes);
            }
            else if (method >= 0x3c0 && method < 0x400)
            {
                // NV097_SET_TEXGEN_{S,T,R,Q} for the four texture units.
                texture_units[(method - 0x3c0) / 16].texgen[(method & 15) / 4] = value;
            }
            else if (method >= 0x420 && method < 0x430)
                texture_units[(method - 0x420) / 4].matrix_enabled = value != 0;
            else if (method >= 0x440 && method < 0x480)
                projection_matrix[(method - 0x440) / 4] = cpu.rdf32(get);
            else if (method >= 0x480 && method < 0x580)
                model_view[(method - 0x480) / 0x40][((method - 0x480) & 0x3f) / 4] = cpu.rdf32(get);
            else if (method >= 0x580 && method < 0x680)
                inverse_model_view[(method - 0x580) / 0x40][((method - 0x580) & 0x3f) / 4] = cpu.rdf32(get);
            else if (method >= 0x680 && method < 0x6c0)
                composite_matrix[(method - 0x680) / 4] = cpu.rdf32(get);
            else if (method >= 0x6c0 && method < 0x7c0)
                texture_units[(method - 0x6c0) / 0x40].matrix[((method - 0x6c0) & 0x3f) / 4] = cpu.rdf32(get);
            else switch (method)
            {
            case 0x37c: // NV097_SET_SHADE_MODE. The SDL shaders interpolate vertex colors.
                if (value != 0x1d01) cpu.stop(cpu.eip, "Xbox flat shading");
                break;
            case 0x1518: case 0x151c: case 0x1520: case 0x1524:
                vertex_attributes[0][(method - 0x1518) / 4] = cpu.rdf32(get);
                if (method == 0x1524 && primitive) vertices.push_back(vertex_attributes);
                break;
            case 0x1590: case 0x1594:
                vertex_attributes[9][(method - 0x1590) / 4] = cpu.rdf32(get);
                vertex_attributes[9][2] = 0;
                vertex_attributes[9][3] = 1;
                break;
            case 0x1e20: case 0x1e24: final_factors[(method - 0x1e20) / 4] = value; break;
            case 0x1e60:
                if ((value & 0xff) > combiners.size()) cpu.stop(cpu.eip, "Xbox combiner stage count");
                set_combiner_word(combiner_control, value);
                break;
            case 0x17c8: // CLEAR_REPORT_VALUE (ZPASS_PIXEL_CNT)
                if (value != 1) cpu.stop(cpu.eip, "Xbox GPU report counter type");
                if (active_query) end_mesh_pass();
                for (auto* query : visibility_queries) SDL_ReleaseGPUTransferBuffer(device, query);
                visibility_queries.clear();
                visibility_bounds = {};
                ++visibility_epoch;
                visibility_draws = 0;
                break;
            case 0x17cc: // SET_ZPASS_PIXEL_COUNT_ENABLE
                if (value > 1) cpu.stop(cpu.eip, "Xbox GPU visibility enable");
                count_visibility = value != 0;
                break;
            case 0x17d0: // GET_REPORT
            {
                if ((value >> 24) != 1 || (value & 15)) cpu.stop(cpu.eip, "Xbox GPU report type or alignment");
                const auto address = guest_memory->dma_address(cpu, value & 0xffffff, 16);
                finish_visibility(cpu, log, address);
                break;
            }
            case 0x17f8:
                if (value) cpu.stop(cpu.eip, "Xbox shader clip-plane mode");
                break;
            case 0x9cc:
                if (value > 1) cpu.stop(cpu.eip, "Xbox texture coordinate viewer");
                infinite_texgen_viewer = value != 0;
                break;
            case 0x181c: case 0x1820: case 0x1824:
                eye_vector[(method - 0x181c) / 4] = cpu.rdf32(get);
                break;
            case 0x17fc:
            {
                if (value)
                {
                    if (primitive || !value || value > 10) cpu.stop(cpu.eip, "Xbox primitive topology or nested Begin");
                    primitive = value;
                    vertices.clear();
                    break;
                }
                if (profile_end_ms) ++profile_draw_producers[cpu.eip];
                finish_primitive(cpu, log);
                break;
            }
            case 0x288: final_abcd = value; break;
            case 0x29c: fog_mode = value; break;
            case 0x2a0: fog_coordinate = value; break;
            case 0x2a4: fog_enabled = value != 0; break;
            case 0x2a8: fog_color = value; break; // NV097_SET_FOG_COLOR, RGBA with red in bits 0..7.
            case 0x314: lighting = value != 0; break;
            case 0x3b8: specular = value != 0; break;
            case 0x3bc:
                shader_lights_dirty |= light_mask != value;
                light_mask = value;
                break;
            case 0x294: light_control = value; break;
            case 0x298: color_material = value; break;
            case 0x28c: final_efg = value; break;
            case 0x1e70: set_combiner_word(shader_stages, value); break;
            case 0x1e74: dot_mapping = value; break;
            case 0x1e78: shader_inputs = value; break;
            case 0x1d98: clear_rect.x = low; clear_rect.w = high - low + 1; break;
            case 0x1e94: transform_mode = value; break;
            case 0x1e98: context_write = value != 0; break;
            case 0x1e9c: program_load = value; break;
            case 0x1ea0:
                if (value >= vertex_program.size()) cpu.stop(cpu.eip, "Xbox transform program start");
                program_start = value;
                break;
            case 0x1ea4: constant_load = value; break;
            case 0x1d9c: clear_rect.y = low; clear_rect.h = high - low + 1; break;
            case 0x1d8c: clear_zstencil = value; break;
            case 0x1d90: clear_color = value; break;
            case 0x1d94: clear_surface(cpu, value, log); break;
            case 0x1800:
                fetch_array_vertex(cpu, value & 0xffff);
                fetch_array_vertex(cpu, value >> 16);
                break;
            case 0x1808: fetch_array_vertex(cpu, value); break;
            case 0x1810:
                for (uint32_t j = 0; j <= (value >> 24); ++j)
                    fetch_array_vertex(cpu, (value & 0xffffff) + j);
                break;
            case 0x1818:
                if (!primitive) cpu.stop(cpu.eip, "Xbox inline data outside Begin");
                inline_data.push_back(value);
                break;
            case 0x100: // Flip software method emitted by 0x2098e0 (bits 5..6: vblank interval, bit 8: OR_IMMEDIATE).
                if (value && (value & 31) == 1)
                {
                    const unsigned vblank_interval = (value >> 5) & 3u;
                    present(cpu, (value >> 5) & ~15u, log);
                    if (vblank_interval && !interp.photo_active) pending_flip_interval = vblank_interval;
                }
                else if (value) cpu.stop(cpu.eip, "Xbox GPU software trap");
                break;
            case 0x120: flip_read = value & 7; break;
            case 0x124: flip_write = value & 7; break;
            case 0x128: // SET_FLIP_MODULO after reset establishes the active surface ring.
                if (!value || value > display_textures.size() || flip_read >= value || flip_write >= value)
                    cpu.stop(cpu.eip, "Xbox GPU flip ring dimensions");
                flip_modulo = value;
                break;
            case 0x12c: // FLIP_INCREMENT_WRITE after the scanout request.
                if (value || !flip_pending) cpu.stop(cpu.eip, "Xbox GPU flip without scanout");
                flip_write = (flip_write + 1) % flip_modulo;
                flip_pending = false;
                break;
            case 0x130: // FLIP_STALL: present completes synchronously on the video thread.
                if (value || flip_pending || flip_read == flip_write) cpu.stop(cpu.eip, "Xbox GPU flip stall");
                break;
            case 0x110: order_gpu_work(); break;
            case 0x200:
                surface_clip.x = low;
                surface_clip.w = high;
                viewport_start = get - 4;
                break;
            case 0x204: surface_clip.y = low; surface_clip.h = high; break;
            case 0x208: // The SDK uses pitched and swizzled views of the same preview face.
                if (!color_target || !(color_format == SDL_GPU_TEXTUREFORMAT_B5G6R5_UNORM ?
                    ((!depth_target || ((value >> 4) & 15) == (depth_format == SDL_GPU_TEXTUREFORMAT_D16_UNORM ? 1u : 2u)) &&
                     ((value & ~0x30u) == (color_shape | 0x103) || (value & ~0x30u) == (color_shape | 0x203))) :
                    (value == 0x128 || value == 0x124)))
                    cpu.stop(cpu.eip, ("Xbox GPU render-target format " + std::to_string(value)).c_str());
                zero_target_alpha = value == 0x124;
                break;
            case 0x20c: color_pitch = low; depth_pitch = high; break;
            case 0x210: case 0x214: bind_surface(cpu, value, method == 0x214, log); break;
            case 0x290: // NV097_SET_CONTROL0
                if (value & ~0x110001u) cpu.stop(cpu.eip, "Xbox floating depth or pixel conversion mode");
                depth_stencil.write_mask = (value & 1) ? 0xff : 0;
                perspective_depth = (value & 0x10000) != 0;
                perspective_texture = (value & 0x100000) != 0;
                break;
            case 0x1d6c: semaphore_offset = value; break;
            case 0x1d70: release_gpu_semaphore(cpu, value); break;
            case 0x1d84: // 0x205530 selects the optional Xbox depth/stencil culling accelerators.
                if (value) cpu.stop(cpu.eip, "Xbox occlusion or stencil culling");
                break;
            case 0x30c: depth_stencil.enable_depth_test = value != 0; break;
            case 0x32c: depth_stencil.enable_stencil_test = value != 0; break;
            case 0x380: line_width = (value & 0x1ff) / 8.0f; break;
            case 0x384: rasterizer.depth_bias_slope_factor = cpu.rdf32(get); break;
            case 0x388: rasterizer.depth_bias_constant_factor = cpu.rdf32(get); break;
            case 0x338: rasterizer.enable_depth_bias = value != 0; break;
            case 0x330: case 0x334:
                // Point and line offset enables do not affect solid triangles.
                // Their primitive and polygon modes stop at dispatch.
                break;
            case 0x38c: case 0x390:
                if (value != 0x1b02) cpu.stop(cpu.eip, "Xbox non-solid polygon fill");
                break;
            case 0x1d7c:
                if (value & 0xffff) cpu.stop(cpu.eip, "Xbox multisampling or sample alpha");
                sample_mask = high;
                break;
            case 0x2b4:
                if (value) cpu.stop(cpu.eip, "Xbox exclusive clip regions");
                break;
            case 0x2c0: window_clip.x = low; window_clip.w = high - low + 1; break;
            case 0x2e0: window_clip.y = low; window_clip.h = high - low + 1; break;
            case 0xa20: case 0xa24: case 0xa28: case 0xa2c:
                vertex_constants[59][(method - 0xa20) / 4] = value;
                viewport_offset[(method - 0xa20) / 4] = cpu.rdf32(get);
                break;
            case 0xaf0: case 0xaf4: case 0xaf8: case 0xafc:
                vertex_constants[58][(method - 0xaf0) / 4] = value;
                viewport_scale[(method - 0xaf0) / 4] = cpu.rdf32(get);
                break;
            case 0x394: case 0x398:
                depth_clip[(method - 0x394) / 4] = cpu.rdf32(get);
                if (method == 0x398 && viewport_start && !logged_viewport)
                {
                    log << "Xbox GPU viewport clip " << surface_clip.w << "x" << surface_clip.h
                        << " at " << surface_clip.x << "," << surface_clip.y
                        << ", depth mode " << cpu.rd32(0x214f2c) << ".\n";
                    log << "Initial Xbox GPU commands SHA-256 "
                        << sha256({cpu.host(viewport_start), cpu.host(get + 4)}) << "\n" << std::flush;
                    logged_viewport = true;
                }
                break;
            default:
                if (method >= 0x260 && method < 0x280) { set_combiner_word(combiners[(method - 0x260) / 4].alpha_inputs, value); break; }
                if (method >= 0xa60 && method < 0xa80) { set_combiner_word(combiners[(method - 0xa60) / 4].factor0, value); break; }
                if (method >= 0xa80 && method < 0xaa0) { combiners[(method - 0xa80) / 4].factor1 = value; break; }
                if (method >= 0xaa0 && method < 0xac0) { set_combiner_word(combiners[(method - 0xaa0) / 4].alpha_outputs, value); break; }
                if (method >= 0xac0 && method < 0xae0) { set_combiner_word(combiners[(method - 0xac0) / 4].rgb_inputs, value); break; }
                if (method >= 0x1e40 && method < 0x1e60) { set_combiner_word(combiners[(method - 0x1e40) / 4].rgb_outputs, value); break; }
                if (apply_render_state(cpu, method, value)) break;
                std::ostringstream msg;
                msg << "Xbox GPU method 0x" << std::hex << method << " value 0x" << value;
                cpu.stop(cpu.eip, msg.str().c_str());
            }
            if (!(packet & 0x40000000)) method += 4;
        }
    }
    if (profile_end_ms && start_cycles)
    {
        uint64_t end_cycles;
        if (!query_thread_cycles(&end_cycles))
            throw std::runtime_error("Cannot measure Xbox graphics submission cycles");
        profile_command_cycles += end_cycles - start_cycles;
        if (SDL_GetTicks() >= profile_end_ms)
        {
            log << "Native GPU command processing used "
                << 100.0 * profile_command_cycles / (end_cycles - profile_start_cycles)
                << "% of game-thread CPU cycles over 10 seconds after GO.\n" << std::flush;
            log << "SDL submitted " << profile_sdk_fences << " SDK fences directly.\n";
            log << "SDL applied " << profile_sdk_texture_binds << " SDK texture bindings directly.\n";
            log << "Native indexed draws reused " << profile_clean_draws << " clean vertex states and reserved "
                << profile_direct_reservations << " ring spans directly.\n";
            const auto root_reuses = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.root_signature_reuses", -1);
            if (root_reuses >= 0)
                log << "D3D12 retained root bindings on " << root_reuses - profile_root_reuses_start << " pipeline changes.\n";
            log << "SDL reused " << profile_texture_lookup_hits << " guest texture descriptor lookups.\n";
            const auto shared_signals = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.shared_list_signals", -1);
            if (shared_signals >= 0)
                log << "D3D12 avoided " << shared_signals - profile_shared_signals_start << " individual unfenced list signals.\n";
            const auto skipped_polls = SDL_GetNumberProperty(SDL_GetGPUDeviceProperties(device), "sgt.d3d12.skipped_fence_polls", -1);
            if (skipped_polls >= 0)
                log << "D3D12 skipped " << skipped_polls - profile_skipped_fence_polls_start << " later queue fence polls.\n";
            Uint64 stages[14]{};
            profile_submission(device, stages);
            if (stages[3])
                log << "DirectX fenced queue elapsed ms: timestamps/transitions " << stages[0] / 1e6 << ", close " << stages[1] / 1e6
                    << ", handle " << stages[2] / 1e6 << ", execute " << stages[3] / 1e6 << ", signal " << stages[4] / 1e6
                    << ", publication/present " << stages[5] / 1e6 << ", retirement " << stages[6] / 1e6
                    << ", pending destroys " << stages[7] / 1e6 << ".\n";
            if (stages[9])
                log << "DirectX GPU list elapsed ms by submission: other " << stages[8] / 1e6
                    << ", semaphore " << stages[9] / 1e6 << ", surface readback " << stages[10] / 1e6
                    << ", visibility " << stages[11] / 1e6 << ", target readback " << stages[12] / 1e6
                    << ", frame end " << stages[13] / 1e6 << ".\n";
            log << "DirectX hardware occlusion supplied " << profile_hardware_reports << " visibility results.\n";
            log << "Fenced submission elapsed ms: render pass " << profile_fences.pass_ns / 1e6
                << ", uploads " << profile_fences.upload_ns / 1e6 << ", queue submission " << profile_fences.submit_ns / 1e6
                << ", standalone signals " << profile_fences.signal_ns / 1e6 << ".\n";
            log << "Guest completion loads " << profile_fences.reads << ", nonempty retirement polls " << profile_fences.polls
                << ", polls ending on an incomplete fence " << profile_fences.not_ready << ", tags retired " << profile_fences.retired
                << ", peak outstanding tags " << profile_fences.max_pending << ".\n";
            log << "Race GPU synchronization: " << profile_idle_methods << " idle methods (" << profile_idle_ns / 1e6
                << " ms), " << profile_fence_reads << " completion waits (" << profile_fence_wait_ns / 1e6
                << " ms), " << profile_semaphores << " semaphore releases (" << profile_semaphore_ns / 1e6
                << " ms), " << profile_host_idle << " host idle calls, " << profile_kicks << " kick-offs.\n";
            log << "Native render-target binding entered " << profile_surface_resources << " resource transitions; native depth setup " << profile_surface_depth
                << ", packet publications " << profile_surface_publications << ", multisample setups " << profile_multisample_targets
                << ", viewport setups " << profile_target_viewports << ".\n";
            log << "SDL applied " << profile_surface_bindings << " render-target switches, with " << profile_surface_readbacks << " swizzled surface readbacks (" << profile_surface_readback_ns / 1e6 << " ms elapsed).\n";
            log << "Surface binding closed " << profile_surface_open_passes << " ordinary render passes, including "
                << profile_surface_same_targets << " with unchanged attachments.\n";
            if (compare_vertex_dma)
                for (size_t i = 0; i < profile_packed_cost.size(); ++i)
                {
                    const auto& cost = profile_packed_cost[i];
                    log << (i ? "Direct" : "Snapshot") << " packed SDK path used " << cost.cycles
                        << " thread cycles for " << cost.draws << " draws and " << cost.records << " records.\n";
                }
            log << "Native texture write tracking reused " << profile_watched_images << " images covering " << profile_watched_bytes << " bytes.\n";
            log << "SDL consumed " << profile_direct_vertex_bytes << " packed vertex bytes directly from complete SDK draws.\n";
            log << "Race graphics submitted " << profile_vertices << " vertices in " << profile_draws
                << " draws (" << profile_color_vertices << " direct packed color vertices, " << profile_normal_vertices << " direct packed normal vertices, " << profile_interleaved_vertices << " interleaved expanded vertices) and " << profile_uploads << " mesh uploads (" << profile_vertex_bytes / 1048576.0 << " MiB). " << profile_rendered_cubes << " rendered cube bindings reused their face targets. Texture validation compared " << profile_comparisons << " resident images ("
                << profile_equal_bytes / 1048576.0 << " MiB identical) in " << profile_compare_ns / 1e6
                << " ms elapsed over the sampling window.\n" << std::flush;
            log << "SDL submitted " << profile_sdk_draws << " indexed draws directly from the Xbox SDK arguments ("
                << profile_sdk_expanded << " expanded, " << profile_sdk_long << " segmented).\n";
            log << "SDL submitted " << profile_sdk_arrays << " sequential and " << profile_sdk_user << " user-memory draws.\n";
            log << "SDL staged " << profile_texture_uploads << " guest texture uploads with " << profile_texture_buffer_creates << " transfer buffer creations.\n";
            log << "SDL copied " << profile_transform_upload_rows << " complete transform program and constant rows.\n";
            log << "SDL consumed " << profile_matrix_uploads << " complete GPU matrix packets.\n";
            log << "Native SDK checked dirty light banks " << profile_light_bank_scans << " times.\n";
            log << "Native light control handled " << profile_light_control_entries << " entries and requested "
                << profile_color_material_requests << " color-material selections.\n";
            log << "SDL bound " << profile_front_material_packets << " complete front-face material packets.\n";
            log << "Native specular parameters emitted " << profile_specular_packets[0] << " front and "
                << profile_specular_packets[1] << " back packets.\n";
            log << "Native light-bank updates called the color writer directly " << profile_light_color_calls << " times.\n";
            log << "Uniform changes alone ended " << profile_uniform_group_breaks << " native draw groups.\n";
            log << "Render pass ends flushed " << profile_group_pass_ends << " pending draw groups.\n";
            log << "Render pass end reasons (rt/depth, baseline, hud, feedback, submit, draw_cmd, vis, other):";
            for (auto c : profile_pass_end_reasons) log << ' ' << c;
            log << ".\n";
            log << "Pipeline break bits (mask, strip, shader, zero_a, blend, dtest, dwrite, cull, bias, packed, track, table):";
            for (auto c : profile_pipeline_break_bits) log << ' ' << c;
            log << ".\n";
            log << "Feedback snapshots: " << profile_feedback_copies << " copied, " << profile_feedback_reuses << " reused.\n";
            if (!profile_nontable_shaders.empty())
            {
                log << "Non-table draws by shader:";
                for (const auto& [name, cnt] : profile_nontable_shaders)
                    log << ' ' << name << '=' << cnt;
                log << ".\n";
            }
            log << "SDL submitted " << profile_multitexture_draws << " draws in " << profile_multitexture_groups
                << " groups containing multiple texture/sampler pairs.\n";
            for (unsigned mask = 0; mask < profile_sampler_group_changes.size(); ++mask)
                if (profile_sampler_group_changes[mask])
                    log << "Sampler-only group break (" << profile_sampler_group_changes[mask] << " groups):"
                        << (mask & 1 ? " texture" : "") << (mask & 2 ? " sampler" : "") << (mask & 4 ? " slot count" : "") << ".\n";
            constexpr const char* change_names[] = {"vertex buffer", "pipeline", "samplers", "blend constant",
                "viewport/scissor", "vertex uniforms", "fragment uniforms", "index binding"};
            for (unsigned mask = 1; mask < profile_group_state_changes.size(); ++mask)
            {
                if (!profile_group_state_changes[mask]) continue;
                log << "Draw group state change (" << profile_group_state_changes[mask] << " groups):";
                for (unsigned bit = 0; bit < std::size(change_names); ++bit)
                    if (mask & (1u << bit)) log << ' ' << change_names[bit];
                log << ".\n";
            }
            for (size_t fenced = 0; fenced < profile_submission_sizes.size(); ++fenced)
            {
                log << (fenced ? "Fenced" : "Unfenced") << " SDL submissions by draw count (0, 1-4, 5-16, 17-limit, limit):";
                for (auto n : profile_submission_sizes[fenced]) log << ' ' << n;
                log << '\n';
            }
            log << "Native lighting material reused " << profile_lit_material_hits << " draws and resolved "
                << profile_lit_material_misses << " draw materials.\n";
            log << "Native material state decoded " << profile_material_decodes << " times and was reused " << profile_material_reuses << " times without a binding change; " << profile_material_rebinds << " previous programs rebound.\n";
            log << "Separate upload and draw submissions: " << profile_split_uploads << '\n';
            log << "Native SetFence published " << profile_fence_kicks << " immediate kick-offs from the completed submission.\n";
            for (const auto& [address, cost] : profile_fence_callers)
                log << "SDK fence return 0x" << std::hex << address << std::dec << " issued " << cost.releases
                    << " releases covering " << cost.draws << " draws in " << cost.cycles << " game-thread cycles.\n";
            for (const auto& [address, cost] : profile_kick_callers)
                log << "SDK kickoff return 0x" << std::hex << address[0] << " via 0x" << address[1] << " from 0x" << address[2] << std::dec << " submitted " << cost.releases
                    << " batches covering " << cost.draws << " draws in " << cost.cycles << " game-thread cycles.\n";
            log << "Indexed ring refill shared the following submission " << profile_combined_indexed_kicks << " times.\n";
            log << "D3D12 issued " << profile_queue_signals << " queue signals without empty command lists.\n";
            log << "Shader stages shared " << profile_shared_lighting_bytes << " bytes of lighting uniforms.\n";
            log << "Shader light tables rebuilt " << profile_light_rebuilds << " times and reused " << profile_light_reuses << " times.\n";
            log << "Native graphics prepared " << profile_inverse_transforms << " inverse transforms.\n";
            log << "Native graphics computed " << profile_transform_products << " matrix products and wrote " << profile_transform_packets << " transform packets.\n";
            log << "SDL updated " << profile_texture_stages << " texture coordinate stages including " << profile_texture_matrices << " matrices.\n";
            log << "SDL consumed " << profile_sampler_packets << " SDK texture-stage packets.\n";
            log << "SDL bound " << profile_sdk_streams << " vertex declarations at the SDK boundary.\n";
            log << "SDL queued " << profile_async_reports << " asynchronous visibility reports; the SDK observed " << profile_busy_reports << " pending results (peak " << profile_visibility_depth << " queued, " << profile_visibility_shared_submissions << " shared draw submissions).\n";
            log << "Native material state copied " << profile_material_copies << " materials and applied " << profile_factor_packets << " texture factors.\n";
            log << "SDL reused " << profile_index_reuses << " resident index ranges.\n";
            log << "SDL assigned " << profile_dense_strip_vertices << " previously gathered strip vertices to GPU indexing.\n";
            log << "SDL drew " << profile_gpu_strips << " packed strips with native GPU indices.\n";
            log << "SDL drew " << profile_indexed_polygons << " quads and fans with native GPU indices.\n";
            log << "SDL mapped " << profile_direct_ranges << " draw ranges directly (" << profile_direct_bytes / 1048576.0 << " MiB).\n";
            log << "SDL gathered " << profile_mapped_vertices << " indexed vertices from checked DMA spans.\n";
            log << "SDL copied " << profile_contiguous_vertices << " consecutive packed vertices in bulk.\n";
            log << "SDL prepared " << profile_material_stages << " material texture stages.\n";
            log << "SDL applied " << profile_texgen_packets << " SDK texture-coordinate selections directly.\n";
            log << "Native mesh traversal advanced after " << profile_mesh_pass_requests[0] << " single-pass records and found "
                << profile_mesh_pass_requests[1] << " second-pass requests.\n";
            log << "Native mesh setup selected " << profile_mesh_selections << " vertex states and emitted "
                << profile_cull_packets << " culling packets, " << profile_fixed_declarations << " fixed vertex declarations and "
                << profile_material_draws << " material draw submissions.\n";
            log << "Native material blend selection handled " << profile_material_blends << " calls and emitted "
                << profile_material_blend_writes << " state changes.\n";
            log << "SDL applied " << profile_sdk_states << " simple render states at the SDK boundary.\n";
            for (const auto& [pc, total] : profile_state_callers)
                log << "Simple state return 0x" << std::hex << pc << std::dec << " issued " << total << " writes.\n";
            log << "SDL ended " << profile_sdk_immediate << " immediate draws at the SDK boundary.\n";
            log << "Mesh pipeline changes reused sampler bindings on " << profile_sampler_binding_reuses
                << " draws and fragment lighting uniforms on " << profile_lighting_uniform_reuses << " draws.\n";
            log << "Race pipeline changes retained vertex uniforms on " << profile_vertex_uniform_reuses << " draws.\n";
            log << "Race pipeline lookup reused a cached entry " << profile_pipeline_reuses << " times.\n";
            log << "Race texture units reused their sampler " << profile_sampler_reuses << " times.\n";
            log << "SDL submitted " << profile_indirect_draws << " mesh draws in " << profile_indirect_groups << " indirect groups.\n";
            log << "Race vertex binding reused for " << profile_vertex_binding_reuses << " mesh draws.\n" << std::flush;
            // Report the actual stream layouts used by packed-index submissions.
            // These determine which vertex formats can be bound directly by the GPU.
            std::vector<std::pair<uint64_t, std::array<uint32_t, 16>>> layouts;
            for (const auto& [formats, count] : profile_indexed_layouts)
                layouts.emplace_back(count, formats);
            std::sort(layouts.rbegin(), layouts.rend());
            for (size_t i = 0; i < (std::min)(size_t(8), layouts.size()); ++i)
            {
                const auto& [count, formats] = layouts[i];
                log << "Race indexed layout: " << count << " vertices";
                for (unsigned slot = 0; slot < formats.size(); ++slot)
                    if (formats[slot] & 0xf0)
                        log << ", attribute " << slot << "=0x" << std::hex << formats[slot] << std::dec;
                log << ".\n";
            }
            for (const auto& [state, total] : profile_expanded_states)
                log << "Race interleaved expansion: " << total << " vertices, primitive " << state[0]
                    << ", transform " << state[1] << ", shader stages 0x" << std::hex << state[2] << std::dec
                    << ", continuing draw " << state[3] << ".\n";
            for (const auto& [pc, total] : profile_draw_producers)
                log << "Race command-stream producer 0x" << std::hex << pc << std::dec
                    << " completed " << total << " draws.\n";
            log << "Race static expanded cache: " << profile_static_expanded_hits << " hits, "
                << profile_static_expanded_misses << " misses.\n";
            if (!profile_nv2a_methods.empty())
            {
                std::vector<std::pair<uint64_t, uint32_t>> methods;
                for (const auto& [m, total] : profile_nv2a_methods) methods.emplace_back(total, m);
                std::sort(methods.rbegin(), methods.rend());
                for (size_t i = 0; i < (std::min)(size_t(10), methods.size()); ++i)
                    log << "Race process_commands method 0x" << std::hex << methods[i].second << std::dec
                        << ": " << methods[i].first << " packets.\n";
            }
            log.flush();
            profile_end_ms = 0;
            frame_stats.begin_cpu_profile(log);
        }
    }
}

uint32_t XboxGraphics::configure_tile(Cpu& cpu, std::ostream& log)
{
    const auto sp = cpu.r[4], slot = cpu.rd32(sp + 4);
    const auto object = cpu.rd32(0x214f88);
    if (!surfaces[0] || cpu.r[1] != object + 0x1c28 || slot >= 8)
        return cpu.stop(cpu.eip, "Xbox GPU tile device or index");
    const bool bind = cpu.eip == 0x20e4b6;
    if (bind)
    {
        const auto address = cpu.rd32(sp + 8), size = cpu.rd32(sp + 12);
        const auto pitch = cpu.rd32(sp + 16), flags = cpu.rd32(sp + 20);
        const auto tile = object + 0x1ac0 + slot * 24;
        // The original SDK has published the descriptor used by GetTile.
        // SDL owns physical tile layout and depth compression. Preserve the
        // guest's linear CPU mapping for surface locks and texture uploads.
        if ((cpu.rd32(tile + 4) & 0x0fffffff) != address || cpu.rd32(tile + 8) != size ||
            cpu.rd32(tile + 12) != pitch || cpu.rd32(tile) != flags || !pitch || !size ||
            address >= 0x4000000 || size > 0x4000000 - address)
            return cpu.stop(cpu.eip, "Unsupported Xbox GPU tile range");
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION memory{};
        auto* start = cpu.host(address | 0x80000000u);
        if (!VirtualQuery(start, &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
            start + size > static_cast<uint8_t*>(memory.BaseAddress) + memory.RegionSize)
            return cpu.stop(cpu.eip, "Xbox GPU tile without surface backing");
#endif
        log << "Xbox GPU bound tile " << slot << ", " << size << " bytes, pitch " << pitch << ".\n";
    }
    // ClearTile's translated caller zeroes the guest descriptor on return.
    cpu.r[0] = 1;
    const auto caller = cpu.pop32();
    cpu.r[4] += bind ? 28 : 8;
    return caller;
}

uint32_t XboxGraphics::lock_vertex_buffer(Cpu& cpu)
{
    // D3DVertexBuffer_Lock2 returns the CPU alias of the resource data.
    // The game's stores populate this backing before the draw call.
    const auto sp = cpu.r[4], header = cpu.rd32(sp + 4), flags = cpu.rd32(sp + 8);
    if (!header || (cpu.rd32(header) & 0x70000) != 0 || (flags & ~0xf0u))
        return cpu.stop(cpu.eip, "Unsupported Xbox vertex buffer lock");
    const auto address = cpu.rd32(header + 4) | 0x80000000;
    if (phys_host_base && address >= phys_base && address < phys_base + (phys_pages << 12))
    {
        const uint32_t page = (address - phys_base) >> 12;
        if (page_prot[page] == 1) handle_write_fault(address);
        page_prot[page] = 2;
    }
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mapping{};
    if (!VirtualQuery(cpu.host(address), &mapping, sizeof(mapping)) ||
        mapping.State != MEM_COMMIT || mapping.Protect != PAGE_READWRITE)
        return cpu.stop(cpu.eip, "Xbox vertex buffer without writable backing");
#else
    if (address == 0 || (address >= 0x84000000u && address < 0xF0000000u))
        return cpu.stop(cpu.eip, "Xbox vertex buffer without writable backing");
#endif
    cpu.r[0] = address;
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    return caller;
}

uint32_t XboxGraphics::finish_surface_lock(Cpu& cpu)
{
    // The translated D3DSurface_LockRect has computed the format-dependent
    // pitch and subrect address. Map its write-combined CPU alias to the
    // same physical backing the allocator and vertex buffers use on Windows.
    const auto rect = cpu.rd32(cpu.r[4] + 8);
    const auto bits = cpu.rd32(rect + 4);
    if ((bits & 0xfc000000u) == 0xf0000000u)
        cpu.wr32(rect + 4, (bits & 0x03ffffffu) | 0x80000000u);
    const auto caller = cpu.pop32();
    cpu.r[4] += 16;
    return caller;
}
