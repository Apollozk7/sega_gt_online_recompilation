#include "dof_common.hlsli"

Texture2D<float4> farPreTex : register(t0, space2);
SamplerState farPreSampler : register(s0, space2);
#ifndef DOF_FAR_ONLY
Texture2D<float4> nearPreTex : register(t1, space2);
Texture2D<float2> dilatedCocTex : register(t2, space2);
SamplerState nearPreSampler : register(s1, space2);
SamplerState dilatedSampler : register(s2, space2);
#endif

// Precomputed concentric circular aperture disc offsets (1 + 6 + 12 + 18 = 37 taps)
// with per-ring phase stagger so a single per-pixel 2x2 rotation eliminates all inner-loop trig.
static const float2 kRing1[6] = {
    float2( 0.8660254,  0.5000000), float2( 0.0000000,  1.0000000), float2(-0.8660254,  0.5000000),
    float2(-0.8660254, -0.5000000), float2( 0.0000000, -1.0000000), float2( 0.8660254, -0.5000000)
};

static const float2 kRing2[12] = {
    float2( 0.5000000,  0.8660254), float2( 0.0000000,  1.0000000), float2(-0.5000000,  0.8660254),
    float2(-0.8660254,  0.5000000), float2(-1.0000000,  0.0000000), float2(-0.8660254, -0.5000000),
    float2(-0.5000000, -0.8660254), float2( 0.0000000, -1.0000000), float2( 0.5000000, -0.8660254),
    float2( 0.8660254, -0.5000000), float2( 1.0000000,  0.0000000), float2( 0.8660254,  0.5000000)
};

static const float2 kRing3[18] = {
    float2( 1.0000000,  0.0000000), float2( 0.9396926,  0.3420201), float2( 0.7660444,  0.6427876),
    float2( 0.5000000,  0.8660254), float2( 0.1736482,  0.9848078), float2(-0.1736482,  0.9848078),
    float2(-0.5000000,  0.8660254), float2(-0.7660444,  0.6427876), float2(-0.9396926,  0.3420201),
    float2(-1.0000000,  0.0000000), float2(-0.9396926, -0.3420201), float2(-0.7660444, -0.6427876),
    float2(-0.5000000, -0.8660254), float2(-0.1736482, -0.9848078), float2( 0.1736482, -0.9848078),
    float2( 0.5000000, -0.8660254), float2( 0.7660444, -0.6427876), float2( 0.9396926, -0.3420201)
};

static const float kTwoPi = 6.28318530718;

float2 rotDir(float2 d, float cs, float sn)
{
    return float2(d.x * cs - d.y * sn, d.x * sn + d.y * cs);
}

void accumFarTap(float2 uv, float2 dir, float2 stepUV, float tapDist, float maxR, float bgLo, float bgInvSpan, float discEdge,
                 inout float3 accColor, inout float accWeight)
{
    float2 sampleUV = saturate(uv + dir * stepUV);
    float4 s = farPreTex.SampleLevel(farPreSampler, sampleUV, 0);
    float sR = s.a * maxR;
    float overlap = saturate((sR - tapDist + 0.85) * (1.0 / 1.5));
    float bgT = saturate((s.a - bgLo) * bgInvSpan);
    float bgGuard = bgT * bgT * (3.0 - 2.0 * bgT);
    float w = overlap * bgGuard * discEdge;
    float luma = dot(s.rgb, float3(0.2126, 0.7152, 0.0722));
    w *= (1.0 + 0.12 * saturate(luma - 0.9));
    accColor += s.rgb * w;
    accWeight += w;
}

float4 gatherFarBokeh(float2 uv, float4 centerFar, float2 invHalf, float maxR, float rotCs, float rotSn)
{
    if (centerFar.a <= 0.004)
    {
        return 0.0;
    }

    float gatherR = centerFar.a * maxR;
    float bgLo = centerFar.a * 0.35;
    float bgInvSpan = rcp(max(centerFar.a * 0.40, 1e-5));
    float3 accColor = centerFar.rgb;
    float accWeight = 1.0;

    // Adaptive ring count based on actual CoC pixel radius:
    // small/medium blur radii need only 1-2 rotated rings (smoothed by postfilter),
    // while large discs use all 3 rings (37 taps).
    if (gatherR <= 2.6)
    {
        float2 step1 = gatherR * invHalf;
        [unroll] for (int k = 0; k < 6; ++k)
        {
            accumFarTap(uv, rotDir(kRing1[k], rotCs, rotSn), step1, gatherR, maxR, bgLo, bgInvSpan, 0.92, accColor, accWeight);
        }
    }
    else if (gatherR <= 6.5)
    {
        float d1 = gatherR * 0.5;
        float2 step1 = d1 * invHalf;
        float2 step2 = gatherR * invHalf;
        [unroll] for (int k = 0; k < 6; ++k)
        {
            accumFarTap(uv, rotDir(kRing1[k], rotCs, rotSn), step1, d1, maxR, bgLo, bgInvSpan, 0.985, accColor, accWeight);
        }
        [unroll] for (int k2 = 0; k2 < 12; ++k2)
        {
            accumFarTap(uv, rotDir(kRing2[k2], rotCs, rotSn), step2, gatherR, maxR, bgLo, bgInvSpan, 0.90, accColor, accWeight);
        }
    }
    else
    {
        float d1 = gatherR * (1.0 / 3.0);
        float d2 = gatherR * (2.0 / 3.0);
        float2 step1 = d1 * invHalf;
        float2 step2 = d2 * invHalf;
        float2 step3 = gatherR * invHalf;
        [unroll] for (int k = 0; k < 6; ++k)
        {
            accumFarTap(uv, rotDir(kRing1[k], rotCs, rotSn), step1, d1, maxR, bgLo, bgInvSpan, 0.995, accColor, accWeight);
        }
        [unroll] for (int k2 = 0; k2 < 12; ++k2)
        {
            accumFarTap(uv, rotDir(kRing2[k2], rotCs, rotSn), step2, d2, maxR, bgLo, bgInvSpan, 0.96, accColor, accWeight);
        }
        [unroll] for (int k3 = 0; k3 < 18; ++k3)
        {
            accumFarTap(uv, rotDir(kRing3[k3], rotCs, rotSn), step3, gatherR, maxR, bgLo, bgInvSpan, 0.88, accColor, accWeight);
        }
    }

    return float4(accColor / max(accWeight, 1e-4), saturate(centerFar.a * 10.0));
}

#ifdef DOF_FAR_ONLY
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 centerFar = farPreTex.Load(int3(int2(position.xy), 0));
    if (centerFar.a <= 0.004)
    {
        return 0.0;
    }

    float maxR = focusParams.z;
    float2 invHalf = 1.0 / max(dimensions.zw, 1.0);
    float baseAngle = (dofIgn(position.xy) - 0.5) * (kTwoPi / 18.0);
    float rotSn, rotCs;
    sincos(baseAngle, rotSn, rotCs);
    return gatherFarBokeh(uv, centerFar, invHalf, maxR, rotCs, rotSn);
}
#else
struct Output
{
    float4 farBokeh : SV_Target0;
    float4 nearBokeh : SV_Target1;
};

void accumNearTap(float2 uv, float2 dir, float2 stepUV, float tapDist, float maxR, float discEdge,
                  inout float3 accColor, inout float accWeight)
{
    float2 sampleUV = saturate(uv + dir * stepUV);
    float4 s = nearPreTex.SampleLevel(nearPreSampler, sampleUV, 0);
    float sR = s.a * maxR;
    float overlap = saturate((sR - tapDist + 0.95) * (1.0 / 1.5)) * smoothstep(0.002, 0.04, s.a);
    float w = overlap * discEdge;
    accColor += s.rgb * w;
    accWeight += w;
}

Output main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    Output o;
    o.farBokeh = 0.0;
    o.nearBokeh = 0.0;

    float2 dilated = dilatedCocTex.SampleLevel(dilatedSampler, uv, 0);
    if (dilated.x < 0.004 && dilated.y < 0.004)
    {
        return o;
    }

    float maxR = focusParams.z;
    float2 invHalf = 1.0 / max(dimensions.zw, 1.0);
    float baseAngle = (dofIgn(position.xy) - 0.5) * (kTwoPi / 18.0);
    float rotSn, rotCs;
    sincos(baseAngle, rotSn, rotCs);

    int2 centerPx = int2(position.xy);
    float4 centerFar = farPreTex.Load(int3(centerPx, 0));
    o.farBokeh = gatherFarBokeh(uv, centerFar, invHalf, maxR, rotCs, rotSn);

    if (dilated.x > 0.004)
    {
        float4 centerNear = nearPreTex.Load(int3(centerPx, 0));
        float nearGatherR = dilated.x * maxR;
        float3 accColor = 0.0;
        float accWeight = 0.0;
        float centerW = centerNear.a > 0.004 ? 1.0 : 0.0;
        accColor += centerNear.rgb * centerW;
        accWeight += centerW;

        float totalTaps = 37.0;
        if (nearGatherR <= 2.6)
        {
            totalTaps = 7.0;
            float2 step1 = nearGatherR * invHalf;
            [unroll] for (int k = 0; k < 6; ++k)
            {
                accumNearTap(uv, rotDir(kRing1[k], rotCs, rotSn), step1, nearGatherR, maxR, 0.92, accColor, accWeight);
            }
        }
        else if (nearGatherR <= 6.5)
        {
            totalTaps = 19.0;
            float d1 = nearGatherR * 0.5;
            float2 step1 = d1 * invHalf;
            float2 step2 = nearGatherR * invHalf;
            [unroll] for (int k = 0; k < 6; ++k)
            {
                accumNearTap(uv, rotDir(kRing1[k], rotCs, rotSn), step1, d1, maxR, 0.985, accColor, accWeight);
            }
            [unroll] for (int k2 = 0; k2 < 12; ++k2)
            {
                accumNearTap(uv, rotDir(kRing2[k2], rotCs, rotSn), step2, nearGatherR, maxR, 0.90, accColor, accWeight);
            }
        }
        else
        {
            float d1 = nearGatherR * (1.0 / 3.0);
            float d2 = nearGatherR * (2.0 / 3.0);
            float2 step1 = d1 * invHalf;
            float2 step2 = d2 * invHalf;
            float2 step3 = nearGatherR * invHalf;
            [unroll] for (int k = 0; k < 6; ++k)
            {
                accumNearTap(uv, rotDir(kRing1[k], rotCs, rotSn), step1, d1, maxR, 0.995, accColor, accWeight);
            }
            [unroll] for (int k2 = 0; k2 < 12; ++k2)
            {
                accumNearTap(uv, rotDir(kRing2[k2], rotCs, rotSn), step2, d2, maxR, 0.96, accColor, accWeight);
            }
            [unroll] for (int k3 = 0; k3 < 18; ++k3)
            {
                accumNearTap(uv, rotDir(kRing3[k3], rotCs, rotSn), step3, nearGatherR, maxR, 0.88, accColor, accWeight);
            }
        }

        float coverage = saturate((accWeight / totalTaps) * 1.25);
        float interior = smoothstep(0.015, 0.16, centerNear.a);
        float nearAlpha = max(coverage, interior);
        if (accWeight > 1e-4)
        {
            o.nearBokeh = float4(accColor / accWeight, nearAlpha);
        }
    }

    return o;
}
#endif
