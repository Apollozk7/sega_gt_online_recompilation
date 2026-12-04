// CORTAO visibility-bitmask screen-space diffuse light bounce (half-resolution).
// Uses the same 16-ray cosine-weighted hemisphere bitmask as CORTAO so closer
// surfaces naturally occlude farther bounce emitters and solid angles sum <= 1.
#include "srgb.hlsli"

Texture2D<float4> scene : register(t0, space2);
Texture2D<float4> geometry : register(t1, space2);
Texture2D<float4> pbrSpec : register(t2, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState pointSampler : register(s1, space2);
SamplerState specSampler : register(s2, space2);

cbuffer Settings : register(b0, space3)
{
    float4 projection;  // focal x/y, near (1), bounce radius in metres
    float4 options;     // invFullW, invFullH, pbrSpecValid (0/1), frameIndex
    float4 cameraJitter;// ndc offset xy, 0, 0
    float4 mirrorRect;  // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
};

static const uint SSGI_SAMPLE_COUNT = 12u;
static const uint SSGI_RAY_COUNT = 16u;
static const float SSGI_GOLDEN_ANGLE = 2.3999632297286533;
static const float SSGI_PI2 = 6.2831853071795865;

float3 rayDirection(uint rayIndex)
{
    float angle = float(rayIndex) * SSGI_GOLDEN_ANGLE;
    float radius = sqrt((float(rayIndex) + 0.5) / float(SSGI_RAY_COUNT));
    return float3(cos(angle) * radius, sin(angle) * radius, sqrt(max(0.0, 1.0 - radius * radius)));
}

void constructBasis(float3 n, out float3 t, out float3 bt)
{
    float signZ = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (signZ + n.z);
    float b = n.x * n.y * a;
    t = float3(-1.0 - signZ * n.x * n.x * a, -signZ * b, signZ * n.x);
    bt = float3(-b, -signZ - n.y * n.y * a, n.y);
}

float4 halfResNoise(uint2 hp, uint frame)
{
    // Advance spatial IGN across a 4096-frame R2 + golden-ratio quasi-random sequence
    // so temporal accumulation converges smoothly instead of repeating every 8 frames.
    float2 fp = float2(hp);
    float b0 = frac(52.9829189 * frac(dot(fp, float2(0.06711056, 0.00583715))));
    float b1 = frac(52.9829189 * frac(dot(fp.yx + float2(37.0, 17.0), float2(0.06711056, 0.00583715))));
    float b2 = frac(52.9829189 * frac(dot(fp + float2(71.0, 29.0), float2(0.0389123, 0.0812457))));
    float f = float(frame & 4095u);
    float n0 = frac(b0 + f * 0.7548776662466927);
    float n1 = frac(b1 + f * 0.5698402909980532);
    float n2 = frac(b2 + f * 0.6180339887498949);
    float flip = ((hp.x ^ hp.y ^ frame) & 1u) != 0u ? -1.0 : 1.0;
    return float4(n0, n1, n2, flip);
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    uint2 fullSize = uint2(round(1.0 / options.xy));
    uint2 hp = uint2(position.xy);
    uint2 block = hp * 2u;
    uint2 pixel = block;
    uint subIdx = 0u;
    float bestDepth = 1.0;
    [unroll] for (uint y = 0u; y < 2u; ++y) [unroll] for (uint x = 0u; x < 2u; ++x)
    {
        uint2 q = min(block + uint2(x, y), fullSize - 1u);
        float d = geometry.Load(int3(q, 0)).w;
        if (d < bestDepth) { bestDepth = d; pixel = q; subIdx = x | (y << 1u); }
    }
    if (bestDepth >= 0.999999) return 0;

    float2 centerUV = (float2(pixel) + 0.5) * options.xy;
    if (mirrorRect.z > mirrorRect.x && all(centerUV >= mirrorRect.xy) && all(centerUV <= mirrorRect.zw))
        return 0;

    float z = 1.0 / max(1.0 - bestDepth, 1e-7);
    if (z > 65.0) return 0;

    float3 n = geometry.Load(int3(pixel, 0)).xyz;
    if (dot(n, n) < 0.5) return 0;
    n = normalize(n);

    float2 invFocal = 1.0 / projection.xy;
    float3 viewPos = float3((centerUV * float2(2, -2) + float2(-1, 1) - cameraJitter.xy) * z * invFocal, z);
    float3 viewDir = normalize(-viewPos);
    if (dot(n, viewDir) < 0.0) n = -n;

    float4 noise = halfResNoise(hp, uint(options.w));
    float sampleAngle = noise.x * SSGI_PI2;
    float offsetDither = noise.y;
    float tangentAngle = noise.z * SSGI_PI2;

    // Screen-space radius cap keeps distant surfaces coherent and close surfaces within viewport.
    float maxApparentCoeff = 1.25 * invFocal.y;
    maxApparentCoeff *= rsqrt(maxApparentCoeff * maxApparentCoeff + 1.0);
    float clampedRadius = min(projection.w, z * maxApparentCoeff);
    float invCircleDist = rsqrt(max(z * z - clampedRadius * clampedRadius, 1e-4));
    float circleRadius = clampedRadius * z * invCircleDist;

    float normalBias = (invFocal.x / float(fullSize.x)) * sqrt(2.0) * lerp(2.0, 1.15, smoothstep(0.08, 0.45, saturate(dot(n, viewDir))));
    float3 biasedPos = viewPos + n * (normalBias * z);

    // Sampling disk perpendicular to viewDir, rotated by per-pixel IGN + checkerboard chirality.
    float3 diskRight, diskUp;
    constructBasis(viewDir, diskRight, diskUp);
    diskRight *= noise.w;
    float2 rotSC = float2(sin(sampleAngle), cos(sampleAngle)) * circleRadius;
    float3 basisX = diskRight * rotSC.y + diskUp * rotSC.x;
    float3 basisY = -diskRight * rotSC.x + diskUp * rotSC.y;

    // Receiver tangent basis for the 16-ray cosine-weighted hemisphere.
    float3 t0, bt0;
    constructBasis(n, t0, bt0);
    float ts = sin(tangentAngle), tc = cos(tangentAngle);
    float3 tangent = tc * t0 + ts * bt0;
    float3 bitangent = tc * bt0 - ts * t0;

    bool hasSpecBuf = options.z > 0.5;
    uint rayBits = 0u;
    float3 irradiance = 0;

    const float invCount = 1.0 / float(SSGI_SAMPLE_COUNT);
    [unroll] for (uint i = 0u; i < SSGI_SAMPLE_COUNT; ++i)
    {
        float a = float(i) * SSGI_GOLDEN_ANGLE;
        float2 spiral = float2(cos(a), sin(a));
        float u0 = float(i) * invCount;
        float u1 = float(i + 1u) * invCount;
        float innerR = u0 * sqrt(u0);
        float outerR = u1 * sqrt(u1);
        float sampleWeight = sqrt(max(outerR * outerR - innerR * innerR, 1e-6));
        float2 sampleOffset = spiral * lerp(innerR, outerR, offsetDither);

        float3 probe = biasedPos + basisX * sampleOffset.x + basisY * sampleOffset.y;
        if (probe.z <= 0.05) continue;

        float2 sampleUV = (probe.xy * projection.xy / probe.z + cameraJitter.xy) * float2(0.5, -0.5) + 0.5;
        if (any(sampleUV <= 0.002) || any(sampleUV >= 0.998)) continue;
        if (mirrorRect.z > mirrorRect.x && all(sampleUV >= mirrorRect.xy) && all(sampleUV <= mirrorRect.zw))
            continue;

        uint2 samplePixel = min(uint2(sampleUV * float2(fullSize)), fullSize - 1u);
        float4 hit = geometry.Load(int3(samplePixel, 0));
        if (hit.w >= 0.999999 || dot(hit.xyz, hit.xyz) < 0.5) continue;
        float qZ = 1.0 / max(1.0 - hit.w, 1e-7);
        if (qZ > 65.0) continue;

        float2 hitUV = (float2(samplePixel) + 0.5) * options.xy;
        float3 qPos = float3((hitUV * float2(2, -2) + float2(-1, 1) - cameraJitter.xy) * qZ * invFocal, qZ);
        float3 dPos = qPos - biasedPos;
        float distSq = dot(dPos, dPos);
        if (distSq >= clampedRadius * clampedRadius || distSq < 1e-4) continue;

        // Reject coplanar flat-wall / distant-facade depth quantization self-bounce.
        float planeDist = dot(n, dPos);
        if (planeDist < max(0.06, z * 0.008)) continue;

        float invDist = rsqrt(distSq);
        float dist = distSq * invDist;
        float3 dir = dPos * invDist;
        float NoD = dot(n, dir);
        if (NoD <= 0.06) continue;

        float3 qN = normalize(hit.xyz);
        float slopeComp = rsqrt(max(dot(qN, viewDir), 0.25));
        float rFrac = dist / max(clampedRadius, 1e-4);
        float radiusScale = 1.0 + rFrac * saturate(dot(dir, viewDir)) * saturate(NoD);
        float occluderRadius = min((clampedRadius * sampleWeight) * (slopeComp * invDist) * radiusScale, 0.85);

        float qDot = dot(qN, -dir);
        bool frontFacing = qDot > 0.08;

        float3 hemiDir = float3(dot(dir, tangent), dot(dir, bitangent), NoD);
        float occluderCos = max(0.0, 1.0 - occluderRadius * occluderRadius * 0.5);

        uint occluderRayBits = 0u;
        [unroll] for (uint j = 0u; j < SSGI_RAY_COUNT; ++j)
        {
            if (dot(rayDirection(j), hemiDir) > occluderCos)
                occluderRayBits |= (1u << j);
        }

        uint newBits = occluderRayBits & ~rayBits;
        rayBits |= occluderRayBits;

        if (newBits != 0u && frontFacing)
        {
            float solidAngle = float(countbits(newBits)) * (1.0 / float(SSGI_RAY_COUNT));
            float3 emitLin = decodeSRGBFastHdr(max(scene.SampleLevel(colorSampler, hitUV, 0).rgb, 0));
            if (hasSpecBuf)
            {
                float4 emitSpec = pbrSpec.SampleLevel(specSampler, hitUV, 0);
                if (emitSpec.a > 0.001)
                    emitLin = max(emitLin - max(emitSpec.rgb, 0) * 0.85, 0);
            }
            float peak = max(emitLin.r, max(emitLin.g, emitLin.b));
            if (peak > 1.8) emitLin *= 1.8 / peak;
            float edge = saturate(min(min(hitUV.x, hitUV.y), min(1.0 - hitUV.x, 1.0 - hitUV.y)) * 16.0);
            float distFade = 1.0 - smoothstep(clampedRadius * 0.45, clampedRadius, dist);
            // Smooth mutual non-coplanarity shaping kills flat-plane noise while keeping real bounce.
            float facing = smoothstep(0.06, 0.22, NoD) * smoothstep(0.08, 0.28, qDot);
            irradiance += emitLin * (solidAngle * facing * edge * distFade);
        }
    }

    float farFade = 1.0 - smoothstep(28.0, 58.0, z);
    // Encode chosen 2x2 subpixel index in alpha [1..4] so ssgi_resolve reads geometry once per tap.
    return float4(irradiance * farFade, 1.0 + float(subIdx));
}
