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
// Prefers the live rendered Xbox environment cubemap when active; automatically
// falls back to far-sky pixels in `sceneColor`/`sceneDepth` (excluding the
// rear-view mirror rect) for bumper/hood views, and finally to authored stage
// fog/ambient data if occluded (e.g. tunnels). Temporally smoothed per frame.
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
};

groupshared float4 gZenith[64];
groupshared float4 gHorizon[64];
groupshared float4 gSunSky[64];
groupshared float4 gGround[64];

float iblLuma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

float linearizeIblDepth(float d)
{
    if (d <= 0.0 || d >= 1.0) return 10000.0;
    float denom = d * clipZW.y - clipZW.x;
    if (abs(denom) <= 1e-7) return 10000.0;
    return abs((clipZW.z - d * clipZW.w) / denom);
}

float3 decodeEnvSample(float3 sdr)
{
    float3 lin = decodeSRGB(saturate(sdr));
    float l = iblLuma(lin);
    // Gentle inverse-SDR expansion for bright sun/horizon highlights in RGB565 cubemaps.
    return lin * (1.0 + 0.95 * l * l);
}

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_GroupThreadID)
{
    uint idx = tid.x;
    float4 zen = 0;
    float4 hor = 0;
    float4 sunS = 0;
    float4 gnd = 0;

    bool hasCube = sunWorldAndFlags.w > 0.5;
    bool hasScene = focalAndFlags.z > 0.5;
    bool isHdr = fallbackGround.a > 0.5;
    float3 sunW = dot(sunWorldAndFlags.xyz, sunWorldAndFlags.xyz) > 0.25 ? normalize(sunWorldAndFlags.xyz) : float3(0, 1, 0);
    float3 sunV = dot(sunViewAndBlend.xyz, sunViewAndBlend.xyz) > 0.25 ? normalize(sunViewAndBlend.xyz) : float3(0, 1, 0);

    // Path 1: 64-direction Fibonacci sphere sample on the live Xbox environment cubemap.
    // Keep horizon/sun bands above d.y = 0.08 so road-level track walls and grandstands
    // do not pollute the sky IBL with brown/yellow wall albedo.
    if (hasCube)
    {
        const float goldenAngle = 2.39996322972865332;
        float y = 1.0 - 2.0 * (float(idx) + 0.5) / 64.0;
        float r = sqrt(saturate(1.0 - y * y));
        float phi = float(idx) * goldenAngle;
        float3 d = float3(cos(phi) * r, y, sin(phi) * r);
        float3 sampleLin = decodeEnvSample(envCube.SampleLevel(linearSampler, d, 0).rgb);

        if (d.y > 0.35)
        {
            float w = saturate((d.y - 0.35) / 0.55);
            zen = float4(sampleLin * w, w);
        }
        if (d.y >= 0.08 && d.y <= 0.46)
        {
            float w = 1.0 - abs(d.y - 0.24) / 0.22;
            w = saturate(w);
            hor = float4(sampleLin * w, w);
        }
        if (d.y < -0.12)
        {
            float w = saturate((-d.y - 0.12) / 0.75);
            gnd = float4(sampleLin * w, w);
        }
        float sunDot = dot(d, sunW);
        if (sunDot > 0.30 && d.y > 0.08)
        {
            float w = pow(saturate((sunDot - 0.30) / 0.70), 2.0);
            sunS = float4(sampleLin * w, w);
        }
    }

    gZenith[idx] = zen;
    gHorizon[idx] = hor;
    gSunSky[idx] = sunS;
    gGround[idx] = gnd;
    GroupMemoryBarrierWithGroupSync();

    // Parallel reduction for cubemap totals.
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
    bool cubeUsable = hasCube && gZenith[0].w > 0.1 && gHorizon[0].w > 0.1 && cubeSkyLuma > 0.004;

    float4 cubeZen = gZenith[0];
    float4 cubeHor = gHorizon[0];
    float4 cubeSun = gSunSky[0];
    float4 cubeGnd = gGround[0];
    GroupMemoryBarrierWithGroupSync();

    // Path 2: Screen-space far-sky + ground sampling. Always evaluated when the scene
    // color/depth are available because the full-res sky dome is free of road-level
    // walls and grandstands that contaminate car-height RGB565 environment cubemaps.
    float4 sZen = 0;
    float4 sHor = 0;
    float4 sSun = 0;
    float4 sGnd = 0;
    if (hasScene)
    {
        uint gx = idx & 7u;
        uint gy = idx >> 3u;
        float u = (float(gx) + 0.5) / 8.0;
        // Upper 6 rows (48 samples) cover sky [0.03..0.52]; bottom 2 rows (16 samples) cover road [0.68..0.92].
        if (gy < 6u)
        {
            float v = lerp(0.03, 0.52, (float(gy) + 0.5) / 6.0);
            bool inMirror = mirrorRect.z > mirrorRect.x && u >= mirrorRect.x && u <= mirrorRect.z && v >= mirrorRect.y && v <= mirrorRect.w;
            if (!inMirror)
            {
                float depth = sceneDepth.SampleLevel(depthSampler, float2(u, v), 0);
                bool revZ = focalAndFlags.z > 1.5;
                // Catch both cleared far backdrop and finite-radius camera-follow skybox domes.
                bool isSky = (revZ ? (depth <= 0.0012 || depth >= 0.99999) : (depth >= 0.9988 || depth <= 0.00001)) ||
                             (linearizeIblDepth(depth) >= 400.0);
                if (isSky)
                {
                    float3 raw = sceneColor.SampleLevel(colorSampler, float2(u, v), 0).rgb;
                    float3 lin = isHdr ? decodeSRGBFastHdr(max(raw, 0)) : decodeSRGB(saturate(raw));
                    // Exclude pure-black unrendered letterbox borders.
                    if (iblLuma(lin) > 0.0015 || focalAndFlags.w > 0.5)
                    {
                        float wZen = 1.0 - smoothstep(0.18, 0.34, v);
                        float wHor = smoothstep(0.14, 0.30, v);
                        sZen = float4(lin * wZen, wZen);
                        sHor = float4(lin * wHor, wHor);
                        float2 ndc = float2(u * 2.0 - 1.0, 1.0 - v * 2.0);
                        float2 focal = max(abs(focalAndFlags.xy), float2(0.5, 0.5));
                        float3 ray = normalize(float3(ndc / focal, 1.0));
                        float align = saturate(dot(ray, sunV) * 0.5 + 0.5);
                        float wSun = pow(align, 3.0) + 0.05;
                        sSun = float4(lin * wSun, wSun);
                    }
                }
            }
        }
        else
        {
            float v = lerp(0.68, 0.92, (float(gy - 6u) + 0.5) / 2.0);
            float depth = sceneDepth.SampleLevel(depthSampler, float2(u, v), 0);
            bool revZ = focalAndFlags.z > 1.5;
            bool isGnd = (revZ ? (depth > 0.0012 && depth < 0.9999) : (depth > 0.0001 && depth < 0.9988)) &&
                         (linearizeIblDepth(depth) < 400.0);
            if (isGnd)
            {
                float3 raw = sceneColor.SampleLevel(colorSampler, float2(u, v), 0).rgb;
                float3 lin = isHdr ? decodeSRGBFastHdr(max(raw, 0)) : decodeSRGB(saturate(raw));
                sGnd = float4(lin, 1.0);
            }
        }
    }

    gZenith[idx] = sZen;
    gHorizon[idx] = sHor;
    gSunSky[idx] = sSun;
    gGround[idx] = sGnd;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint stride2 = 32; stride2 > 0; stride2 >>= 1)
    {
        if (idx < stride2)
        {
            gZenith[idx] += gZenith[idx + stride2];
            gHorizon[idx] += gHorizon[idx + stride2];
            gSunSky[idx] += gSunSky[idx + stride2];
            gGround[idx] += gGround[idx + stride2];
        }
        GroupMemoryBarrierWithGroupSync();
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

        float screenSkyW = gZenith[0].w + gHorizon[0].w;
        bool screenUsable = hasScene && screenSkyW > 0.5;
        if (screenUsable)
        {
            bool hasZ = gZenith[0].w > 0.25;
            bool hasH = gHorizon[0].w > 0.25;
            zenRgb = hasZ ? (gZenith[0].rgb / gZenith[0].w) : (gHorizon[0].rgb / gHorizon[0].w);
            horRgb = hasH ? (gHorizon[0].rgb / gHorizon[0].w) : zenRgb;
            sunRgb = gSunSky[0].w > 0.1 ? (gSunSky[0].rgb / gSunSky[0].w) : horRgb;
            gndRgb = gGround[0].w > 0.5 ? (gGround[0].rgb / gGround[0].w) : (cubeUsable && cubeGnd.w > 0.1 ? (cubeGnd.rgb / cubeGnd.w) : fbGnd);
            // Blend in cubemap zenith slightly when upper-sky screen coverage is sparse.
            if (cubeUsable && gZenith[0].w < 2.0)
            {
                float3 cZen = cubeZen.rgb / max(cubeZen.w, 1e-4);
                zenRgb = lerp(zenRgb, cZen, saturate(1.0 - gZenith[0].w * 0.5) * 0.35);
            }
            liveValid = saturate(screenSkyW * 0.25);
            sourceMode = cubeUsable ? 0.75 : 0.5;
        }
        else if (cubeUsable)
        {
            zenRgb = cubeZen.rgb / max(cubeZen.w, 1e-4);
            horRgb = cubeHor.rgb / max(cubeHor.w, 1e-4);
            sunRgb = cubeSun.w > 0.05 ? (cubeSun.rgb / cubeSun.w) : lerp(horRgb, zenRgb, 0.35);
            gndRgb = cubeGnd.w > 0.1 ? (cubeGnd.rgb / cubeGnd.w) : fbGnd;
            liveValid = 1.0;
            sourceMode = 1.0;
        }

        // Clamp extreme HDR outliers so a single blazing pixel cannot blow out IBL.
        zenRgb = clamp(zenRgb, 0.0, 2.5);
        horRgb = clamp(horRgb, 0.0, 2.5);
        sunRgb = clamp(sunRgb, 0.0, 3.0);
        gndRgb = clamp(gndRgb, 0.0, 1.5);

        float alpha = saturate(sunViewAndBlend.w);
        if (alpha < 0.999)
        {
            // Keep smooth temporal sky IBL when driving under bridges or past tall buildings.
            float effAlpha = liveValid > 0.05 ? alpha : (alpha * 0.15);
            float4 prev0 = asfloat(stageIbl.Load4(0u));
            float4 prev1 = asfloat(stageIbl.Load4(16u));
            float4 prev2 = asfloat(stageIbl.Load4(32u));
            float4 prev3 = asfloat(stageIbl.Load4(48u));
            zenRgb = lerp(max(prev0.rgb, 0), zenRgb, effAlpha);
            horRgb = lerp(max(prev1.rgb, 0), horRgb, effAlpha);
            sunRgb = lerp(max(prev2.rgb, 0), sunRgb, effAlpha);
            gndRgb = lerp(max(prev3.rgb, 0), gndRgb, effAlpha);
            liveValid = lerp(saturate(prev2.a), liveValid, effAlpha);
        }

        stageIbl.Store4(0u, asuint(float4(zenRgb, iblLuma(zenRgb))));
        stageIbl.Store4(16u, asuint(float4(horRgb, iblLuma(horRgb))));
        stageIbl.Store4(32u, asuint(float4(sunRgb, liveValid)));
        stageIbl.Store4(48u, asuint(float4(gndRgb, sourceMode)));
    }
}
