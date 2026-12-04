// Spartan Engine CORTAO main pass (32 samples, 16 rays, occluder & bent-normal LUTs).
// Output: float4(world-space bent normal offset * visibility, visibility).
#define CORTAO_HLSL                     1
#define CORTAO_PERSPECTIVE_PROJECTION   1
#define CORTAO_PACKED_NORMAL_BITS       10
#define CORTAO_SAMPLE_COUNT             32
#define CORTAO_RAY_COUNT                16
#define CORTAO_OCCLUDER_LOOKUP_TABLE    1
#define CORTAO_BENT_NORMAL_LOOKUP_TABLE 1
#define CORTAO_CUSTOM_NOISE             1

#include "../../../third_party/cortao/CORTAOMainPass.h"

static const float g_ao_screen_radius_ratio    = 2.0f;
static const float g_ao_mip_bias               = -6.5f;
static const float g_ao_max_slope_compensation = 4.0f;
static const float g_ao_backface_threshold     = 0.50f;
static const float g_ao_backface_boost         = 0.0f;

Texture2D<float4> aoGeometry    : register(t0, space0);
Texture2D<float>  packedData    : register(t1, space0);
Texture2D<float2> bentNormalLut : register(t2, space0);
Texture3D<float>  occluderLut   : register(t3, space0);

SamplerState geomSampler     : register(s0, space0);
SamplerState packedSampler   : register(s1, space0);
SamplerState bentLutSampler  : register(s2, space0);
SamplerState occluderSampler : register(s3, space0);

RWTexture2D<float4> outRaw : register(u0, space1);

cbuffer CortaoMainParams : register(b0, space2)
{
    float4 projection;  // x = fx, y = fy, z = ox, w = oy
    float4 options;     // x = radius (m), y = frame_index, z = width, w = height
    float4 cam_right;   // view-to-world X axis
    float4 cam_up;      // view-to-world Y axis
    float4 cam_forward; // view-to-world Z axis
};

uint cortao_frame_seed()
{
    uint state = uint(options.y) * 747796405u + 2891336453u;
    uint word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float cortao_st_ign(float2 pixel, uint frame, float2 shift)
{
    float2 p = pixel + shift + 5.588238f * float(frame & 63u);
    return frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f))));
}

cortao_float4 cortao_customNoise(cortao_int2 pixelCoords)
{
    const float2 pixel = float2(pixelCoords);
    const uint   frame = uint(options.y);
    return float4(
        cortao_st_ign(pixel, frame, float2( 0.0f,  0.0f)),
        cortao_st_ign(pixel, frame, float2(17.0f, 31.0f)),
        cortao_st_ign(pixel, frame, float2(43.0f, 11.0f)),
        cortao_st_ign(pixel, frame, float2(29.0f, 53.0f)));
}

cortao_uint cortao_samplePackedData(cortao_float2 texCoords, cortao_float mipmap)
{
    if (any(texCoords < 0.0f) || any(texCoords >= 1.0f))
    {
        return 0u;
    }

    uint2 size     = uint2(options.zw);
    uint  max_mip  = min(1u, uint(firstbithigh(min(size.x, size.y))));
    uint  mip      = uint(clamp(floor(mipmap + 0.5f), 0.0f, float(max_mip)));
    uint2 mip_size = max(size >> mip, uint2(1u, 1u));
    uint2 pixel    = min(uint2(texCoords * float2(size)) >> mip, mip_size - 1u);
    return asuint(packedData.Load(int3(pixel, mip)).r);
}

cortao_half3 cortao_loadNormal(cortao_int2 pixelCoords)
{
    float3 n = aoGeometry.Load(int3(pixelCoords, 0)).xyz;
    float len2 = dot(n, n);
    n = len2 > 1e-8f ? (n * rsqrt(len2)) : float3(0.0f, 0.0f, -1.0f);
    return float3(n.x, n.y, -n.z);
}

cortao_uint cortao_sampleOccluderLookupTable(cortao_float3 texCoords)
{
    return uint(occluderLut.SampleLevel(occluderSampler, texCoords, 0.0f).r * 65535.0f + 0.5f);
}

cortao_half3 cortao_loadBentNormalLookupTable(cortao_uint rayBits)
{
    uint2  bytes  = uint2(bentNormalLut.Load(int3(rayBits & 0xFFu, rayBits >> 8u, 0)).rg * 255.0f + 0.5f);
    int2   values = int2(bytes) - int2(bytes >= 128u) * 256;
    float2 xy     = max(float2(values) / 127.0f, -1.0f);
    return float3(xy, sqrt(max(0.0f, 1.0f - dot(xy, xy))));
}

void cortao_writeResult(cortao_int2 pixelCoords, cortao_half occlusion, cortao_half3 bentNormal, cortao_half3x3 tangentSpaceTransform, cortao_uint rayBits)
{
    const float visibility = saturate(occlusion);
    float3 offset = 0.0f;
    if (rayBits != 0u && visibility > 0.0f)
    {
        float3 delta     = normalize(bentNormal) - tangentSpaceTransform[2];
        float3 deltaView = float3(delta.xy, -delta.z);
        offset = cam_right.xyz * deltaView.x + cam_up.xyz * deltaView.y + cam_forward.xyz * deltaView.z;
    }
    outRaw[pixelCoords] = float4(offset * visibility, visibility);
}

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID)
{
    const uint2 size = uint2(options.zw);
    const uint2 pos  = thread_id.xy;
    if (any(pos >= size))
    {
        return;
    }

    float4 g = aoGeometry.Load(int3(pos, 0));
    if (g.w >= 0.999999f || dot(g.xyz, g.xyz) < 0.5f || (1.0f / max(1.0f - g.w, 1e-7f)) > 250.0f)
    {
        outRaw[pos] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    float2 res          = options.zw;
    float  inverse_x    = 1.0f / projection.x;
    float  inverse_y    = 1.0f / projection.y;
    float  apparent_max = inverse_y * g_ao_screen_radius_ratio * 2.0f;

    CORTAOMainPassParameters params;
    params.packedResolution                   = (size.x & 0xFFFFu) | ((size.y & 0xFFFFu) << 16u);
    params.randomSeed                         = cortao_frame_seed();
    params.normalBias                         = inverse_x / res.x * sqrt(2.0f);
    params.radius                             = options.x;
    params.unprojectParams                    = float4(2.0f * inverse_x, -2.0f * inverse_y, (-1.0f - projection.z) * inverse_x, (1.0f - projection.w) * inverse_y);
    params.projectionParams                   = float4(0.5f * projection.x, -0.5f * projection.y, -0.5f - 0.5f * projection.z, -0.5f + 0.5f * projection.w);
    params.maxApparentCircleRadiusCoefficient = apparent_max / sqrt(apparent_max * apparent_max + 1.0f);
    params.mipBias                            = log2(projection.y * res.y * 0.5f) + g_ao_mip_bias;
    params.inverseMaxSlopeCompensation        = 1.0f / g_ao_max_slope_compensation;
    params.backfaceThreshold                  = g_ao_backface_threshold;
    params.backfaceBoost                      = g_ao_backface_boost;
    params._padding0                          = 0u;
    params._padding1                          = 0u;
    params._padding2                          = 0u;

    cortao_mainPass(pos, params);
}
