Texture2D<float4> sceneColor : register(t0, space2);
Texture2D<float4> scattering : register(t1, space2);
Texture2D<float> sceneDepth : register(t2, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState scatteringSampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
#ifdef XBOX_SHAFTS
StructuredBuffer<float4> stageIbl : register(t3, space2);
#include "srgb.hlsli"
#include "xbox_shafts.hlsli"
#include "xbox_stage_ibl.hlsli"
#else
cbuffer Settings : register(b0, space3)
{
    float4 eye, cameraRight, cameraUp, cameraForward, projection, jitter;
    float4 lightRight, lightUp, lightForward;
    float4 origins[3], ranges[3];
    float4 dimensions, radiance;
};
#endif

#include "srgb.hlsli"
float3 decode(float3 x) { return decodeSRGBFast(x); }
float3 encode(float3 x) { return encodeSRGBFast(x); }

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
#ifdef XBOX_SHAFTS
    float4 color = sceneColor.SampleLevel(colorSampler, uv, 0);
#else
    float4 color = sceneColor.Load(int3(pixel, 0));
#endif
#ifdef XBOX_SHAFTS
    if (inShaftMirror(uv)) return color;
    float rawDepth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    float z = shaftDepth(rawDepth);
    float maxRange = sunUp.w > 1.0 ? sunUp.w : shaftRange;
    bool isSky = rawDepth <= 0.0 || rawDepth >= 1.0 || z >= maxRange - 0.5;
    uint flags = uint(viewSign.w + 0.5);
    bool hdr = (flags & 4u) != 0u;

    StageIblData ibl = loadStageIbl(stageIbl);
    bool isNight = stageIblIsNight(ibl) || ((flags & 8u) != 0u);
    float sunStrength = stageIblValid(ibl) ? ibl.sunStrength : saturate(sunWorldDir.w);
    float sunElev = saturate(sunViewDir.w);
    float3 sunLin = stageIblValid(ibl) ? ibl.sunDiffuseLin : max(sunRadiance.rgb, 0);

    // Low-angle sunsets pass through a longer atmospheric airmass: give sunsets a rich
    // warm boost while keeping midday crisp, airy, and readable.
    float lowSun = 1.0 - smoothstep(0.25, 0.72, sunElev);
    float airmassBoost = isNight ? 1.0 : lerp(1.0, 1.90, lowSun);

    // Tint directional Mie shafts by BOTH the authoritative directional light (sun/moon)
    // and the live sampled sun-side skylight so blue-sky days feel crisp, sunsets glow
    // warm amber/gold, overcast stays muted, and night stays subtle cool moonlight.
    float3 skySunRef = min(ibl.liveValid > 0.05 ? lerp(ibl.skyHorizon, ibl.skySunDir, 0.65) : ibl.skyHorizon, 1.0);
    float skySunLuma = dot(skySunRef, float3(0.2126, 0.7152, 0.0722));
    float3 skyChroma = skySunLuma > 0.01 ? clamp(skySunRef / skySunLuma, 0.45, 2.20) : float3(1.0, 1.0, 1.0);
    float3 tintedSun = lerp(sunLin, sunLin * skyChroma, 0.58 * ibl.liveValid);
    float3 directSkyGlow = skySunRef * (0.20 * ibl.liveValid);
    float skyMieMask = isSky ? (isNight ? 0.35 : lerp(0.45, 0.80, lowSun)) : 1.0;
    float mieIntensity = (isNight ? 0.18 : (lerp(0.38, 0.72, sunStrength) * airmassBoost)) * skyMieMask;
    float3 mieColor = (tintedSun + directSkyGlow) * mieIntensity;

    // Skylight Rayleigh / aerial in-scattering blends live horizon and zenith skylight along
    // the vertical view direction so distant air inherits the real sky gradient without
    // double-brightening the already-authored sky dome itself.
    float skyGrad = saturate(1.0 - uv.y * 1.45);
    float3 skyAir = min(lerp(ibl.skyHorizon, ibl.skyZenith, skyGrad * 0.55), 1.0);
    float skyAirLuma = dot(skyAir, float3(0.2126, 0.7152, 0.0722));
    float skyRayleighMask = isSky ? 0.10 : 1.0;
    float rayleighScale = (isNight
        ? 0.06
        : (0.10 * lerp(0.50, 1.0, sunStrength) * lerp(1.0, 1.45, lowSun))) * skyRayleighMask;
    float3 rayleighColor = skyAir * (rayleighScale * saturate(skyAirLuma * 4.0 + 0.18));
#else
    float depth = sceneDepth.Load(int3(pixel, 0));
    float z = min(projection.z / max(1 - depth, 1e-7), dimensions.w);
    bool hdr = dimensions.z != 0;
#endif
    uint w, h;
    scattering.GetDimensions(w, h);
#ifdef XBOX_SHAFTS
    float2 coord = uv * float2(w, h);
    int2 center = int2(floor(coord - 0.5));
    int2 maxCoord = int2(w, h) - 1;
    float invDepthDenom = 1.0 / max(0.35, z * 0.045);
    float2 scatter = 0;
    float weights = 0;
    // 3x3 depth-aware joint bilateral upsample cleanly denoises half-res IGN raymarching
    // while keeping foreground car, bridge, and building silhouettes crisp.
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        int2 p = clamp(center + int2(x, y), 0, maxCoord);
        float4 tap = scattering.Load(int3(p, 0));
        float2 offset = (float2(p) + 0.5) - coord;
        float weight = exp(-(dot(offset, offset) * 0.45 + abs(tap.a - z) * invDepthDenom));
        scatter += max(tap.rb, 0) * weight;
        weights += weight;
    }
    float2 resolvedScatter = weights > 1e-5 ? max(scatter / weights, 0) : 0;
    float3 light = mieColor * resolvedScatter.x + rayleighColor * resolvedScatter.y;

    // Hue-preserving volumetric luminance rolloff: lets daylight & sunset shafts read cleanly
    // across bridges, stands, and trees without washing out the track ahead.
    float maxVeil = isNight ? 0.065 : lerp(0.24, 0.40, lowSun);
    float lightLuma = dot(light, float3(0.2126, 0.7152, 0.0722));
    if (lightLuma > 1e-5)
        light *= maxVeil / (maxVeil + lightLuma);

    // The pre-tonemap scene buffer is always sRGB-encoded (extended sRGB in R16G16B16A16F
    // when HDR is enabled), matching xbox_ao_apply, xbox_ssr_apply, and xbox_headlights_apply.
    float3 baseLin = decodeSRGBFastHdr(max(color.rgb, 0.0));

    // Distance-based aerial perspective haze separates foreground cars/tarmac from mid-track
    // barriers and distant grandstands/hills using the live sky horizon color.
    if (!isSky && z > 24.0 && stageIblValid(ibl))
    {
        float distFactor = 1.0 - exp(-max(z - 24.0, 0.0) * (isNight ? 0.0012 : lerp(0.0022, 0.0036, lowSun)));
        float hazeAmt = distFactor * (isNight ? 0.14 : lerp(0.22, 0.34, lowSun)) * saturate(ibl.liveValid * 0.85 + 0.15);
        float3 hazeCol = lerp(ibl.skyHorizon, ibl.skyZenith, 0.22);
        baseLin = lerp(baseLin, hazeCol, hazeAmt);
    }

    float basePeak = max(baseLin.r, max(baseLin.g, baseLin.b));
    if (hdr)
    {
        light *= 1.0 / (1.0 + basePeak * 0.45);
        color.rgb = encodeSRGBFastHdr(max(baseLin + light, 0.0));
    }
    else
    {
        // Softly roll off added volumetric light as scene approaches SDR white so
        // warm sunset shafts keep their golden-amber hue instead of clipping R first.
        float headroom = saturate(1.0 - basePeak);
        light *= lerp(0.22, 1.0, sqrt(headroom));
        float3 linearColor = baseLin + light;
        float peak = max(linearColor.r, max(linearColor.g, linearColor.b));
        if (peak > 1.0)
        {
            float maxAdd = max(light.r, max(light.g, light.b));
            if (maxAdd > 1e-5)
            {
                float safeScale = saturate((1.0 - basePeak) / maxAdd);
                linearColor = baseLin + light * safeScale;
            }
        }
        color.rgb = encodeSRGBFastHdr(saturate(linearColor));
    }
    return color;
#else
    float2 coord = (position.xy - .5) * .5;
    float3 light = 0;
    float weights = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        int2 p = clamp(int2(coord) + int2(x, y), 0, int2(w, h) - 1);
        float4 tap = scattering.Load(int3(p, 0));
        float2 offset = p + .5 - coord;
        float weight = exp(-dot(offset, offset) * .65 - abs(tap.a - z) / max(.08, z * .025));
        light += tap.rgb * weight;
        weights += weight;
    }
    light = weights > 1e-5 ? max(light / weights, 0) : 0;
    float3 linearColor = hdr ? max(color.rgb, 0) : decode(saturate(color.rgb));
    linearColor += light;
    color.rgb = hdr ? linearColor : encode(saturate(linearColor));
    return color;
#endif
}
