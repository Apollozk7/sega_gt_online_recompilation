// Internal helpers shared across the XboxGraphics implementation modules.
#pragma once

#include <SDL3/SDL.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

namespace sgt::render::detail
{

inline bool query_thread_cycles(uint64_t* out)
{
#ifdef _WIN32
    return QueryThreadCycleTime(GetCurrentThread(), out) != 0;
#else
    struct timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
        return false;
    *out = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    return true;
#endif
}

inline uint64_t thread_cycles()
{
    uint64_t cycles = 0;
    if (!query_thread_cycles(&cycles))
        throw std::runtime_error("Unable to measure graphics thread cycles");
    return cycles;
}

inline void profile_submission(SDL_GPUDevice* device, Uint64* result)
{
    using ProfileSubmission = void (*)(SDL_GPUDevice*, Uint64*);
    const auto fn = reinterpret_cast<ProfileSubmission>(SDL_GetPointerProperty(
        SDL_GetGPUDeviceProperties(device),
        "sgt.d3d12.profile_submission", nullptr));
    if (fn)
        fn(device, result);
}

// D3DDevice_SetRenderTarget repeats this sequence before publishing its cursor.
inline std::array<uint32_t, 24> surface_binding(uint32_t pitch, uint32_t color, uint32_t depth)
{
    return {0x40100, 0, 0x4020c, pitch, 0x40100, 0, 0x40110, 0,
            0x40100, 0, 0x40210, color, 0x40100, 0, 0x40110, 0,
            0x40100, 0, 0x40214, depth, 0x40100, 0, 0x40110, 0};
}

inline SDL_GPUCompareOp comparison(uint32_t value)
{
    if (value < 0x200 || value > 0x207)
        throw std::runtime_error("Unsupported Xbox GPU comparison " + std::to_string(value));
    return static_cast<SDL_GPUCompareOp>(SDL_GPU_COMPAREOP_NEVER + value - 0x200);
}

inline SDL_GPUBlendFactor blend_factor(uint32_t value)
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

inline unsigned attribute_bytes(uint32_t format)
{
    const unsigned count = (format >> 4) & 15, type = format & 15;
    if (!count)
        return 0;
    if ((type == 0 && count == 4) || (type == 6 && count == 1))
        return 4;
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

inline void read_attribute(std::array<float, 4>& attribute, uint32_t format, const void* data, unsigned size)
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
        for (unsigned i = 0; i < size; ++i)
            attribute[i] = bytes[i] / 255.f;
        if (!type)
            std::swap(attribute[0], attribute[2]);
    }
}

} // namespace sgt::render::detail
