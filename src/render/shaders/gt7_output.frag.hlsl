#include "gt7_tonemapping.hlsli"
#include "srgb.hlsli"
Texture2D<float4> scene : register(t0, space2);
Texture2D<float> exposure : register(t1, space2);
Texture2D<float4> bloom : register(t2, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState exposureSampler : register(s1, space2);
SamplerState bloomSampler : register(s2, space2);
cbuffer Settings : register(b0, space3)
{
    float4 settings;
    float4 fuseFlags; // x: applyExposure, y: applyBloom, z: darkStage (0 day/sunset, 1 night), w: unused
}
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 color = scene.Load(int3(int2(position.xy), 0));
    float3 linearColor = settings.w != 0 ? decodeSRGBFastHdr(color.rgb) : max(color.rgb, 0);
    if (fuseFlags.x > 0.5) linearColor *= exposure.Load(int3(0, 0, 0));
    if (fuseFlags.y > 0.5) linearColor += bloom.SampleLevel(bloomSampler, uv, 0).rgb * 0.16;

    // Calibrate legacy Xbox SDR/HDR linear light into GT7's photographic dynamic range:
    // 1. Clean non-crushing S-curve contrast around middle gray (0.17) preserves detail in
    //    dark paint and sky-lit shadows while opening sunlit highlights into GT7's shoulder.
    // 2. Perceptual vibrance + subtle motorsport split-toning (warm sunlit highs, cool shadow depth).
    // 3. Gentle photographic corner vignette (HUD renders after tonemapping, so UI stays bright).
    linearColor = max(linearColor, 0.0);
    float luma = dot(linearColor, float3(0.2126, 0.7152, 0.0722));
    if (luma > 1e-5)
    {
        float darkStage = saturate(fuseFlags.z);
        float pivot = 0.17;
        float shadowGuard = lerp(0.095, 0.120, darkStage);
        float contrast = lerp(1.12, 1.08, darkStage);
        float highlightGain = lerp(1.22, 1.10, darkStage);
        float ratio = (luma + shadowGuard) / (pivot + shadowGuard);
        float contrastScale = min(pow(ratio, contrast - 1.0), 1.80) * highlightGain;
        linearColor *= contrastScale;
        luma *= contrastScale;

        // Subtle photographic split-tone: sunlit highlights lean warm golden, deep shadows lean cool sky.
        float hiWeight = smoothstep(0.32, 1.35, luma) * lerp(1.0, 0.35, darkStage);
        float loWeight = (1.0 - smoothstep(0.015, 0.16, luma)) * smoothstep(0.002, 0.02, luma) * lerp(1.0, 0.45, darkStage);
        float3 splitTint = float3(1.0 + 0.040 * hiWeight - 0.030 * loWeight,
                                  1.0 + 0.012 * hiWeight - 0.004 * loWeight,
                                  1.0 - 0.035 * hiWeight + 0.048 * loWeight);
        linearColor *= splitTint;
        luma = dot(linearColor, float3(0.2126, 0.7152, 0.0722));

        float peak = max(linearColor.r, max(linearColor.g, linearColor.b));
        float trough = min(linearColor.r, min(linearColor.g, linearColor.b));
        float sat = (peak - trough) / max(peak, 1e-4);
        float lumaWeight = smoothstep(0.004, 0.045, luma) * (1.0 - 0.25 * smoothstep(0.75, 2.0, luma));
        float chromaBoost = 1.0 + lerp(0.38, 0.12, sat) * lumaWeight;
        linearColor = max(luma + (linearColor - luma) * chromaBoost, 0.0);
    }

    // Subtle natural lens vignette focusing attention on the car and apex ahead.
    float2 vCoord = uv * 2.0 - 1.0;
    float r2 = dot(vCoord, vCoord);
    float vignette = lerp(1.0, 0.87, smoothstep(0.45, 1.85, r2));
    linearColor *= vignette;

    float inputWhite = settings.x != 0 ? settings.z / 100.0 : 2.5;
    float3 mapped = gran_turismo_7(linearColor * inputWhite, settings.y, settings.x != 0);
    // SDL expects linear Rec.709 relative to OS SDR white, rather than GT7's 100-nit units.
    color.rgb = settings.x != 0 ? min(max(gt7_to_rec709(mapped), 0) * 100.0 / settings.z, settings.y / settings.z) : saturate(mapped);
    if (settings.w != 0 && fuseFlags.w < 0.5)
        color.rgb = settings.x != 0 ? encodeSRGBFastHdr(color.rgb) : encodeSRGBFast(color.rgb);
    return color;
}
