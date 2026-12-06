#include "srgb.hlsli"

// ============================================================================
// Live GPU Sky IBL Sampler (`xbox_sky_ibl.comp.hlsl`)
// ============================================================================
// Single 64-thread workgroup updating slots [0..3] of the persistent 8xfloat4
// `stageIbl` buffer (see `xbox_stage_ibl.hlsli`):
//   [0] skyZenith  (linear RGB, a = skyLuma)
//   [1] skyHorizon (linear RGB, a = horizonLuma)
//   [2] skySunDir  (linear RGB, a = liveValid)
//   [3] skyGround  (linear RGB, a = sourceMode: 1=envCube, 0.5=screenSky, 0=stageFallback)
//
// Always prefers the 360-degree world-space Xbox environment cubemap so scene
// lighting, shadow tint, fog, and volumetric aerial perspective are strictly
// invariant to camera rotation. Two-pass upper-sky occluder rejection excludes
// road-level track walls and dark grandstand roofs from polluting the cubemap
// horizon band. Falls back to world-elevation-weighted far-sky screen sampling
// only when no live cubemap is active (e.g. solo bumper/hood views), holding
// the last valid stage IBL across brief occlusions rather than snapping.
// ============================================================================

TextureCube<float4> envCube : register(t0, space0);
Texture2D<float4> sceneColor : register(t1, space0);
Texture2D<float> sceneDepth : register(t2, space0);
SamplerState linearSampler : register(s0, space0);
SamplerState colorSampler : register(s1, space0);
SamplerState depthSampler : register(s2, space0);

RWByteAddressBuffer stageIbl : register(u0, space1);

cbuffer IblParams : register(b0, space2)
{
    float4 sunWorldAndFlags;   // xyz = sunWorldDir, w = hasEnvCube (0/1)
    float4 sunViewAndBlend;    // xyz = sunPosZViewDir, w = temporalBlendAlpha (0..1)
    float4 fallbackSky;        // rgb = authored fallback linear sky, a = sunStrength (0..1)
    float4 fallbackGround;     // rgb = authored fallback linear ground, a = sceneIsHdr (0/1)
    float4 mirrorRect;         // xy = min UV, zw = max UV of rear-view mirror to exclude
    float4 focalAndFlags;      // xy = focalScale, z = hasSceneSky (0=off, 1=fwdZ, 2=revZ), w = isNight (0/1)
    float4 clipZW;             // scene depth linearization clip_z_w
    float4 viewUpPosZ;         // xyz = world-up in positive-Z view space, w = unused
};

groupshared float4 gZenith[64];
groupshared float4 gHorizon[64];
groupshared float4 gSunSky[64];
groupshared float4 gGround[64];

float iblLuma(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float linearizeIblDepth(float d)
{
    if (d <= 0.0 || d >= 1.0) return 10000.0;
    float denom = d * clipZW.y - clipZW.x;
    if (abs(denom) <= 1e-7) return 10000.0;
    return abs((clipZW.z - d * clipZW.w) / denom);
}

float3 decodeEnvSample(float3 sdr)
{
    // Keep true linear SDR radiance without artificial quadratic gain that turns
    // unlit white trackside walls/bridges into multi-nit sky emitters.
    return decodeSRGB(saturate(sdr));
}

float envWallDamp(float3 sampleLin, float l, bool isNight)
{
    if (isNight) return 1.0;
    float maxC = max(sampleLin.r, max(sampleLin.g, sampleLin.b));
    float minC = min(sampleLin.r, min(sampleLin.g, sampleLin.b));
    float sat = (maxC - minC) / max(maxC, 1e-4);
    // Unlit white stadium canopies, concrete walls, and bridges render near-white achromatic
    // (sRGB ~0.92..0.98 => lin ~0.82..0.96, sat < 0.12) while real sky domes are dimmer or tinted.
    float whiteWall = smoothstep(0.50, 0.72, l) * (1.0 - smoothstep(0.06, 0.18, sat));
    return 1.0 - 0.92 * whiteWall;
}

void accumulateCubeSample(float3 d, float3 sampleLin, float l, float wallDamp, float3 sunW, float refSkyLuma, float skyCeilLuma, bool rejectOccluders,
                          inout float4 zen, inout float4 hor, inout float4 sunS, inout float4 gnd)
{
    float occGate = rejectOccluders ? smoothstep(refSkyLuma * 0.28, refSkyLuma * 0.68, l) : 1.0;
    float spikeDamp = (rejectOccluders ? (1.0 / (1.0 + max(l - refSkyLuma * 1.45, 0.0) * 6.0)) : 1.0) * wallDamp;
    float3 skyLin = (l > skyCeilLuma && l > 1e-4)
        ? sampleLin * ((skyCeilLuma + (l - skyCeilLuma) / (1.0 + (l - skyCeilLuma) * 6.0)) / l)
        : sampleLin;

    if (d.y >= 0.42)
    {
        float w = smoothstep(0.42, 0.85, d.y) * lerp(0.08, 1.0, occGate) * spikeDamp;
        zen += float4(skyLin * w, w);
    }
    if (d.y >= 0.14 && d.y <= 0.56)
    {
        float wBand = saturate(1.0 - abs(d.y - 0.32) / 0.22);
        float w = wBand * lerp(0.04, 1.0, occGate) * spikeDamp;
        hor += float4(skyLin * w, w);
    }
    if (d.y < -0.18)
    {
        float w = saturate((-d.y - 0.18) / 0.72);
        gnd += float4(sampleLin * w, w);
    }
    float sunDot = dot(d, sunW);
    if (sunDot > 0.30 && d.y >= 0.14)
    {
        float w = pow(saturate((sunDot - 0.30) / 0.70), 2.0) * lerp(0.05, 1.0, occGate) * spikeDamp;
        sunS += float4(skyLin * w, w);
    }
}

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_GroupThreadID)
{
    uint idx = tid.x;
    bool hasCube = sunWorldAndFlags.w > 0.5;
    bool hasScene = focalAndFlags.z > 0.5;
    bool isHdr = fallbackGround.a > 0.5;
    bool isNight = focalAndFlags.w > 0.5;
    float3 sunW = dot(sunWorldAndFlags.xyz, sunWorldAndFlags.xyz) > 0.25 ? normalize(sunWorldAndFlags.xyz) : float3(0, 1, 0);
    float3 sunV = dot(sunViewAndBlend.xyz, sunViewAndBlend.xyz) > 0.25 ? normalize(sunViewAndBlend.xyz) : float3(0, 1, 0);
    float3 upV = dot(viewUpPosZ.xyz, viewUpPosZ.xyz) > 0.25 ? normalize(viewUpPosZ.xyz) : float3(0, 1, 0);

    // Path 1: 128-direction 360-degree Fibonacci sphere sample on the live world-space
    // Xbox environment cubemap (2 samples per thread). Completely invariant to camera yaw.
    float3 d0 = 0, d1 = 0;
    float3 s0 = 0, s1 = 0;
    float l0 = 0, l1 = 0;
    float wd0 = 1.0, wd1 = 1.0;
    float highSum = 0, highCnt = 0, highMax = 0;
    float fbSkyLuma = iblLuma(max(fallbackSky.rgb, 0.002));
    float highSampleCap = isNight ? max(fbSkyLuma * 2.0, 0.12) : max(fbSkyLuma * 1.15, 0.32);
    if (hasCube)
    {
        const float goldenAngle = 2.39996322972865332;
        uint k0 = idx * 2u;
        float y0 = 1.0 - 2.0 * (float(k0) + 0.5) / 128.0;
        float r0 = sqrt(saturate(1.0 - y0 * y0));
        float p0 = float(k0) * goldenAngle;
        d0 = float3(cos(p0) * r0, y0, sin(p0) * r0);
        s0 = decodeEnvSample(envCube.SampleLevel(linearSampler, d0, 0).rgb);
        l0 = iblLuma(s0);
        wd0 = envWallDamp(s0, l0, isNight);

        uint k1 = k0 + 1u;
        float y1 = 1.0 - 2.0 * (float(k1) + 0.5) / 128.0;
        float r1 = sqrt(saturate(1.0 - y1 * y1));
        float p1 = float(k1) * goldenAngle;
        d1 = float3(cos(p1) * r1, y1, sin(p1) * r1);
        s1 = decodeEnvSample(envCube.SampleLevel(linearSampler, d1, 0).rgb);
        l1 = iblLuma(s1);
        wd1 = envWallDamp(s1, l1, isNight);

        if (d0.y >= 0.45)
        {
            highSum += min(l0, highSampleCap) * wd0;
            highCnt += wd0;
        }
        if (d1.y >= 0.45)
        {
            highSum += min(l1, highSampleCap) * wd1;
            highCnt += wd1;
        }
        if (d0.y >= 0.35 && wd0 > 0.5) highMax = max(highMax, min(l0, highSampleCap));
        if (d1.y >= 0.35 && wd1 > 0.5) highMax = max(highMax, min(l1, highSampleCap));
    }

    // Pass 1A: reduce reference upper-sky luminance so dark grandstand roofs / walls can be rejected
    // without letting bright white stadium canopies hijack the threshold and discard real blue sky.
    gZenith[idx] = float4(highSum, highCnt, highMax, 0.0);
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint s = 32; s > 0; s >>= 1)
    {
        if (idx < s)
        {
            gZenith[idx].xy += gZenith[idx + s].xy;
            gZenith[idx].z = max(gZenith[idx].z, gZenith[idx + s].z);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    float avgHighLuma = gZenith[0].y > 0.5 ? (gZenith[0].x / gZenith[0].y) : fbSkyLuma;
    float refSkyLuma = min(lerp(avgHighLuma, max(gZenith[0].z, avgHighLuma), 0.20), isNight ? max(fbSkyLuma * 1.8, 0.10) : max(fbSkyLuma * 1.05, 0.28));
    float skyCeilLuma = isNight ? max(fbSkyLuma * 2.2, 0.14) : max(fbSkyLuma * 1.15, 0.34);
    bool rejectOccluders = !isNight && refSkyLuma > 0.04;
    GroupMemoryBarrierWithGroupSync();

    // Pass 1B: integrate 360-degree sky/horizon/sun/ground bands from cached register samples.
    float4 zen = 0;
    float4 hor = 0;
    float4 sunS = 0;
    float4 gnd = 0;
    if (hasCube)
    {
        accumulateCubeSample(d0, s0, l0, wd0, sunW, refSkyLuma, skyCeilLuma, rejectOccluders, zen, hor, sunS, gnd);
        accumulateCubeSample(d1, s1, l1, wd1, sunW, refSkyLuma, skyCeilLuma, rejectOccluders, zen, hor, sunS, gnd);
    }

    gZenith[idx] = zen;
    gHorizon[idx] = hor;
    gSunSky[idx] = sunS;
    gGround[idx] = gnd;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint stride = 32; stride > 0; stride >>= 1)
    {
        if (idx < stride)
        {
            gZenith[idx] += gZenith[idx + stride];
            gHorizon[idx] += gHorizon[idx + stride];
            gSunSky[idx] += gSunSky[idx + stride];
            gGround[idx] += gGround[idx + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    float cubeSkyLuma = (gZenith[0].w > 0.01 ? iblLuma(gZenith[0].rgb / gZenith[0].w) : 0.0) +
                        (gHorizon[0].w > 0.01 ? iblLuma(gHorizon[0].rgb / gHorizon[0].w) : 0.0);
    bool cubeUsable = hasCube && gZenith[0].w > 0.1 && gHorizon[0].w > 0.1 && (cubeSkyLuma > 0.004 || isNight);

    float4 cubeZen = gZenith[0];
    float4 cubeHor = gHorizon[0];
    float4 cubeSun = gSunSky[0];
    float4 cubeGnd = gGround[0];
    GroupMemoryBarrierWithGroupSync();

    // Path 2: Screen-space far-sky fallback ONLY when no rendered cubemap is active
    // (e.g. solo bumper/hood views). Uses 64 upper-screen samples weighted by true world-space
    // elevation and never samples the player's car body for ground bounce.
    float4 sZen = 0;
    float4 sHor = 0;
    float4 sSun = 0;
    if (!cubeUsable && hasScene)
    {
        uint gx = idx & 7u;
        uint gy = idx >> 3u;
        float u = (float(gx) + 0.5) / 8.0;
        float v = lerp(0.02, 0.56, (float(gy) + 0.5) / 8.0);
        bool inMirror = mirrorRect.z > mirrorRect.x && u >= mirrorRect.x && u <= mirrorRect.z && v >= mirrorRect.y && v <= mirrorRect.w;
        if (!inMirror)
        {
            float depth = sceneDepth.SampleLevel(depthSampler, float2(u, v), 0);
            bool revZ = focalAndFlags.z > 1.5;
            bool isSky = (revZ ? (depth <= 0.0008 || depth >= 0.99999) : (depth >= 0.9992 || depth <= 0.00001)) ||
                         (linearizeIblDepth(depth) >= 900.0);
            if (isSky)
            {
                float3 raw = sceneColor.SampleLevel(colorSampler, float2(u, v), 0).rgb;
                float3 lin = isHdr ? decodeSRGBFastHdr(max(raw, 0)) : decodeSRGB(saturate(raw));
                if (iblLuma(lin) > 0.0015 || isNight)
                {
                    float2 ndc = float2(u * 2.0 - 1.0, 1.0 - v * 2.0);
                    float2 focal = max(abs(focalAndFlags.xy), float2(0.5, 0.5));
                    float3 ray = normalize(float3(ndc / focal, 1.0));
                    float rayElev = dot(ray, upV);
                    float wZen = smoothstep(0.16, 0.44, rayElev);
                    float wHor = smoothstep(-0.02, 0.10, rayElev) * (1.0 - smoothstep(0.24, 0.48, rayElev));
                    sZen = float4(lin * wZen, wZen);
                    sHor = float4(lin * wHor, wHor);
                    float align = saturate(dot(ray, sunV) * 0.5 + 0.5);
                    float wSun = pow(align, 3.0) + 0.05;
                    sSun = float4(lin * wSun, wSun);
                }
            }
        }
    }

    gZenith[idx] = sZen;
    gHorizon[idx] = sHor;
    gSunSky[idx] = sSun;
    GroupMemoryBarrierWithGroupSync();

    if (!cubeUsable && hasScene)
    {
        [unroll] for (uint stride2 = 32; stride2 > 0; stride2 >>= 1)
        {
            if (idx < stride2)
            {
                gZenith[idx] += gZenith[idx + stride2];
                gHorizon[idx] += gHorizon[idx + stride2];
                gSunSky[idx] += gSunSky[idx + stride2];
            }
            GroupMemoryBarrierWithGroupSync();
        }
    }

    if (idx == 0)
    {
        float3 fbSky = max(fallbackSky.rgb, 0.002);
        float3 fbGnd = max(fallbackGround.rgb, 0.001);
        float3 zenRgb = fbSky;
        float3 horRgb = fbSky;
        float3 sunRgb = fbSky;
        float3 gndRgb = fbGnd;
        float liveValid = 0.0;
        float sourceMode = 0.0;

        float alpha = saturate(sunViewAndBlend.w);
        float4 prev0 = 0, prev1 = 0, prev2 = 0, prev3 = 0;
        float prevValid = 0.0;
        if (alpha < 0.999)
        {
            prev0 = asfloat(stageIbl.Load4(0u));
            prev1 = asfloat(stageIbl.Load4(16u));
            prev2 = asfloat(stageIbl.Load4(32u));
            prev3 = asfloat(stageIbl.Load4(48u));
            prevValid = saturate(prev2.a);
        }

        float effAlpha = alpha;
        if (cubeUsable)
        {
            // When local trackside canopies/walls heavily occlude the cubemap upper hemisphere,
            // damp the temporal update rate so the established sky dome holds steady through bridges.
            float cubeSkyCov = saturate((cubeZen.w + cubeHor.w - 3.0) / 14.0);
            zenRgb = cubeZen.rgb / max(cubeZen.w, 1e-4);
            horRgb = cubeHor.rgb / max(cubeHor.w, 1e-4);
            sunRgb = cubeSun.w > 0.05 ? (cubeSun.rgb / cubeSun.w) : lerp(horRgb, zenRgb, 0.35);
            gndRgb = cubeGnd.w > 0.1 ? (cubeGnd.rgb / cubeGnd.w) : fbGnd;
            float gndL = iblLuma(gndRgb);
            gndRgb = lerp(gndL.xxx, gndRgb, 0.72);
            liveValid = 1.0;
            sourceMode = 1.0;
            if (alpha < 0.999 && prevValid > 0.5)
            {
                effAlpha = alpha * lerp(0.08, 1.0, cubeSkyCov);
            }
        }
        else if (hasScene)
        {
            float screenSkyW = gZenith[0].w + gHorizon[0].w;
            float screenCov = saturate((screenSkyW - 0.5) / 6.0);
            if (alpha < 0.999 && prevValid > 0.25 && screenCov < 0.35)
            {
                // Hold the stage's established live sky across temporary occlusions (grandstands, bridges).
                zenRgb = max(prev0.rgb, 0);
                horRgb = max(prev1.rgb, 0);
                sunRgb = max(prev2.rgb, 0);
                gndRgb = max(prev3.rgb, 0);
                liveValid = prevValid;
                sourceMode = prev3.a;
                effAlpha = 0.0;
            }
            else if (screenSkyW > 0.5)
            {
                bool hasZ = gZenith[0].w > 0.25;
                bool hasH = gHorizon[0].w > 0.25;
                float3 sZenRgb = hasZ ? (gZenith[0].rgb / gZenith[0].w) : (gHorizon[0].rgb / gHorizon[0].w);
                float3 sHorRgb = hasH ? (gHorizon[0].rgb / gHorizon[0].w) : sZenRgb;
                float3 sSunRgb = gSunSky[0].w > 0.1 ? (gSunSky[0].rgb / gSunSky[0].w) : sHorRgb;
                zenRgb = lerp(fbSky, sZenRgb, screenCov);
                horRgb = lerp(fbSky, sHorRgb, screenCov);
                sunRgb = lerp(fbSky, sSunRgb, screenCov);
                gndRgb = lerp(fbGnd, horRgb * 0.26, 0.35);
                liveValid = screenCov;
                sourceMode = 0.5;
                // Extra damping on screen-space fallback so camera turns cannot sway scene tone.
                effAlpha = alpha * 0.40;
            }
            else if (alpha < 0.999 && prevValid > 0.25)
            {
                effAlpha = alpha * 0.05;
            }
        }
        else if (alpha < 0.999 && prevValid > 0.25)
        {
            effAlpha = alpha * 0.05;
        }

        // Clamp extreme HDR outliers so a single blazing pixel cannot blow out IBL.
        zenRgb = clamp(zenRgb, 0.0, 2.5);
        horRgb = clamp(horRgb, 0.0, 2.5);
        sunRgb = clamp(sunRgb, 0.0, 3.0);
        gndRgb = clamp(gndRgb, 0.0, 1.5);

        if (alpha < 0.999 && effAlpha > 0.0)
        {
            zenRgb = lerp(max(prev0.rgb, 0), zenRgb, effAlpha);
            horRgb = lerp(max(prev1.rgb, 0), horRgb, effAlpha);
            sunRgb = lerp(max(prev2.rgb, 0), sunRgb, effAlpha);
            gndRgb = lerp(max(prev3.rgb, 0), gndRgb, effAlpha);
            liveValid = lerp(prevValid, liveValid, effAlpha);
        }

        stageIbl.Store4(0u, asuint(float4(zenRgb, iblLuma(zenRgb))));
        stageIbl.Store4(16u, asuint(float4(horRgb, iblLuma(horRgb))));
        stageIbl.Store4(32u, asuint(float4(sunRgb, liveValid)));
        stageIbl.Store4(48u, asuint(float4(gndRgb, sourceMode)));
    }
}
