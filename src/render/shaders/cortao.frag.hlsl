// Spartan CORTAO integration. Keep the existing bilateral resolve and motion history.
#define CORTAO_HLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_PACKED_NORMAL_BITS 10
#define CORTAO_SAMPLE_COUNT 24
#define CORTAO_RAY_COUNT 16
#define CORTAO_CUSTOM_NOISE 1
#define CORTAO_OCCLUDER_RADIUS_SCALE(dir, view, n, r) (1 + 0.25 * (r) * saturate(dot(dir, view)) * saturate(dot(dir, n)))
#include "../../../third_party/cortao/CORTAOMainPass.h"

#ifdef XBOX_AO
Texture2D<float4> sceneDepth : register(t0, space2);
#define SURFACE_DEPTH(pixel) sceneDepth.Load(int3(pixel, 0)).w
#else
Texture2D<float> sceneDepth : register(t0, space2);
#define SURFACE_DEPTH(pixel) sceneDepth.Load(int3(pixel, 0))
#endif
Texture2D<float4> sceneNormals : register(t1, space2);
SamplerState depthSampler : register(s0, space2);
SamplerState normalSampler : register(s1, space2);

cbuffer Settings : register(b0, space3)
{
    float4 projection; // focal x/y, near, radius in metres
    float4 options;    // inverse full-resolution width/height, bent normals enabled, frame index
    float4 cameraJitter;
};

struct Input
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float2 packNormal(float3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-8);
    float2 signs = float2(n.x >= 0 ? 1 : -1, n.y >= 0 ? 1 : -1);
    return n.z >= 0 ? n.xy : (1 - abs(n.yx)) * signs;
}

struct Output
{
    float4 visibility : SV_Target0;
    float4 bent : SV_Target1;
};

Output aoOutput(float4 visibility, float3 bent)
{
    Output o;
    o.visibility = visibility;
    o.bent = float4(bent, 1);
    return o;
}


static float visibility = 1;
static float3 bentDirection = 0;

float3 cortao_loadNormal(int2 pixel)
{
    float3 n = sceneNormals.Load(int3(pixel, 0)).xyz;
    return normalize(float3(n.xy, -n.z));
}

uint frameSeed()
{
    uint state = uint(options.w) * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

uint cortao_samplePackedData(float2 uv, float lod)
{
    if (any(uv < 0) || any(uv >= 1)) return 0;
    uint2 size = uint2(round(1 / options.xy));
    // Sample mip 0 directly at uv so depth matches sampleCoords 1:1 (snapping to
    // 2^mip block corners without a mipmap shifts depth on grazing walls/roads,
    // creating 8-pixel periodic self-occlusion stripes).
    uint2 pixel = min(uint2(uv * size), size - 1u);
#ifdef XBOX_AO
    float4 geom = sceneDepth.Load(int3(pixel, 0));
    float d = geom.w;
    if (d >= 1) return 0;
    float3 n = geom.xyz;
#else
    float d = SURFACE_DEPTH(pixel);
    if (d >= 1) return 0;
    float3 n = sceneNormals.Load(int3(pixel, 0)).xyz;
#endif
    if (dot(n, n) < .5) return 0;
    const uint normalMask = (1u << CORTAO_PACKED_NORMAL_BITS) - 1u;
    // Deterministic spatial-only normal quantization dither prevents random
    // frame-to-frame corruption of the low 10 bits of packed linear depth.
    uint hash = cortao_hash(cortao_seed(pixel));
    float2 noise = float2(cortao_unpack16(hash)) / 65536.0;
    uint packedNormal = cortao_encodeNormal(normalize(float3(n.xy, -n.z)), noise);
    return (asuint(projection.z / (1 - d)) & ~normalMask) | (packedNormal & normalMask);
}

float4 cortao_customNoise(int2 pixel)
{
    // Operate on half-resolution integer coordinates so 2x full-res stride does not
    // alias IGN into low-frequency vertical stripes, and advance across frames with
    // a 4096-frame R2 + golden-ratio low-discrepancy sequence so temporal accumulation
    // converges smoothly instead of strobing on an 8-frame cycle.
    uint2 hp = uint2(pixel) >> 1u;
    uint frame = uint(options.w);
    float2 fp = float2(hp);
    float b0 = frac(52.9829189 * frac(dot(fp, float2(0.06711056, 0.00583715))));
    float b1 = frac(52.9829189 * frac(dot(fp.yx + float2(37.0, 17.0), float2(0.06711056, 0.00583715))));
    float b2 = frac(52.9829189 * frac(dot(fp + float2(71.0, 29.0), float2(0.0389123, 0.0812457))));
    float f = float(frame & 4095u);
    float n0 = frac(b0 + f * 0.7548776662466927);
    float n1 = frac(b1 + f * 0.5698402909980532);
    float n2 = frac(b2 + f * 0.6180339887498949);
    float flip = ((hp.x ^ hp.y ^ frame) & 1u) != 0u ? 0.25 : 0.75;
    return float4(n0, n1, n2, flip);
}

void cortao_writeResult(int2 pixel, float ao, float3 bent, float3x3 basis, uint rayBits)
{
    visibility = saturate(ao);
    bentDirection = float3(bent.xy, -bent.z);
}

Output main(Input input)
{
    uint2 size = uint2(round(1 / options.xy));
    uint2 block = uint2(input.position.xy) * 2u, pixel = block;
    float depth = 1;
    [unroll] for (uint y = 0; y < 2; ++y) [unroll] for (uint x = 0; x < 2; ++x)
    {
        uint2 q = min(block + uint2(x, y), size - 1u);
        float d = SURFACE_DEPTH(q);
        if (d < depth) { depth = d; pixel = q; }
    }
    if (depth >= 1) return aoOutput(float4(1,0,0,0), 0);
    float z = projection.z / (1 - depth);
    float3 n = sceneNormals.Load(int3(pixel,0)).xyz;
    if (dot(n,n) < .5) return aoOutput(float4(1,z,0,0), 0);
    n = normalize(n);
#ifdef XBOX_AO
    // Skip skybox domes and far horizon geometry where depth precision degrades.
    if (z > 200.0) return aoOutput(float4(1, z, packNormal(n)), n);
#endif
    CORTAOMainPassParameters p = (CORTAOMainPassParameters)0;
    p.packedResolution = size.x | (size.y << 16u);
    p.randomSeed = frameSeed();
    float2 invFocal = 1 / projection.xy;
#ifdef XBOX_AO
    float2 centerUV = (float2(pixel) + 0.5) * options.xy;
    float3 centerPos = float3((centerUV * float2(2, -2) + float2(-1, 1) - cameraJitter.xy) * z * invFocal, z);
    float centerNoV = saturate(dot(n, normalize(-centerPos)));
    // Gentle grazing-angle bias for depth-reconstructed normals on walls/roads.
    float grazingScale = lerp(1.6, 1.0, smoothstep(0.08, 0.40, centerNoV));
    p.normalBias = (invFocal.x / size.x) * sqrt(2.0) * grazingScale;
#else
    p.normalBias = invFocal.x / size.x * sqrt(2.0);
#endif
    p.radius = projection.w;
    p.unprojectParams = float4(2 * invFocal.x, -2 * invFocal.y, (-1-cameraJitter.x)*invFocal.x, (1-cameraJitter.y)*invFocal.y);
    p.projectionParams = float4(.5*projection.x, -.5*projection.y, -.5-.5*cameraJitter.x, -.5+.5*cameraJitter.y);
    // Keep screen-space sampling radius bounded up close (e.g. Garage car inspection) so mip-0
    // samples stay dense instead of scattering across >100% of the viewport height.
    float maxRadius = 0.55 * invFocal.y;
    p.maxApparentCircleRadiusCoefficient = maxRadius * rsqrt(maxRadius * maxRadius + 1);
    p.mipBias = log2(.5 * projection.y * size.y) - 4;
    p.inverseMaxSlopeCompensation = .25;
    p.backfaceThreshold = .5;
    p.backfaceBoost = .5;
    cortao_mainPass(pixel, p);
    float3 safeBent = (options.z != 0 && all(isfinite(bentDirection)) && dot(bentDirection, bentDirection) > 0.25 && dot(bentDirection, n) > 0)
        ? normalize(bentDirection) : n;
#ifdef XBOX_AO
    float distFade = 1.0 - smoothstep(100.0, 180.0, z);
    visibility = lerp(1.0, visibility, distFade);
    safeBent = normalize(lerp(n, safeBent, distFade));
#endif
    return aoOutput(float4(visibility, z, packNormal(n)), safeBent);
}
