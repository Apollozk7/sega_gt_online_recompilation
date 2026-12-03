#pragma once

#include <cstdint>
#include <cstring>

namespace DirectX::PackedVector
{

using HALF = uint16_t;

inline float XMConvertHalfToFloat(HALF value)
{
    const uint32_t sign = (uint32_t(value) & 0x8000u) << 16;
    const uint32_t exp = (uint32_t(value) >> 10) & 0x1Fu;
    const uint32_t mant = uint32_t(value) & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0)
    {
        if (mant == 0)
        {
            bits = sign;
        }
        else
        {
            uint32_t m = mant;
            uint32_t e = 127 - 14;
            while ((m & 0x0400u) == 0)
            {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (e << 23) | (m << 13);
        }
    }
    else if (exp == 31)
    {
        bits = sign | 0x7F800000u | (mant << 13);
    }
    else
    {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

} // namespace DirectX::PackedVector
