// Spartan Engine CORTAO prepass (linear depth + 10-bit spheremap normal packed into R32F mips).
#define CORTAO_HLSL                   1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_PACKED_NORMAL_BITS     10

#include "../../../third_party/cortao/CORTAOPrepass.h"

Texture2D<float4> aoGeometry    : register(t0, space0);
SamplerState      pointClamp    : register(s0, space0);

RWTexture2D<float> outPackedMip0 : register(u0, space1);
RWTexture2D<float> outPackedMip1 : register(u1, space1);

cbuffer CortaoPrepassParams : register(b0, space2)
{
    uint4 resolution_seed; // x = width, y = height, z = frame_seed, w = mip_count
};

cortao_float cortao_loadDepth(cortao_int2 pixelCoords)
{
    float4 g = aoGeometry.Load(int3(pixelCoords, 0));
    if (g.w >= 0.999999f || dot(g.xyz, g.xyz) < 0.5f)
    {
        return 1.0f;
    }
    float z = 1.0f / max(1.0f - g.w, 1e-7f);
    if (z > 250.0f)
    {
        return 1.0f;
    }
    return g.w;
}

cortao_float3 cortao_loadNormal(cortao_int2 pixelCoords)
{
    float3 n = aoGeometry.Load(int3(pixelCoords, 0)).xyz;
    float len2 = dot(n, n);
    n = len2 > 1e-8f ? (n * rsqrt(len2)) : float3(0.0f, 0.0f, -1.0f);
    return float3(n.x, n.y, -n.z);
}

void cortao_writePackedData(cortao_int2 pixelCoords, cortao_int mipLevel, cortao_uint data)
{
    if (mipLevel == 0)
    {
        outPackedMip0[pixelCoords] = asfloat(data);
    }
    else if (mipLevel == 1)
    {
        outPackedMip1[pixelCoords] = asfloat(data);
    }
}

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    // ao_geometry.w stores 1 - 1 / z (sky = 1.0), so linearDepth = 1 / (w * -1 + 1).
    CORTAOPrepassParameters params;
    params.packedResolution = (resolution_seed.x & 0xFFFFu) | ((resolution_seed.y & 0xFFFFu) << 16u);
    params.depthScale       = -1.0f;
    params.depthOffset      = 1.0f;
    params.randomSeed       = resolution_seed.z;
    params.mipCount         = resolution_seed.w;
    params._padding0        = 0u;
    params._padding1        = 0u;
    params._padding2        = 0u;

    cortao_prepass(thread_id.xy, params);
}
