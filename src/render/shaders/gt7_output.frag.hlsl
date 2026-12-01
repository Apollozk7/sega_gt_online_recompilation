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
    float3 linearColor = settings.w != 0 ? (settings.x != 0 ? decodeSRGB(max(color.rgb, 0)) : decodeSRGBFast(color.rgb)) : max(color.rgb, 0);
    if (fuseFlags.x > 0.5) linearColor *= exposure.Load(int3(0, 0, 0));
    if (fuseFlags.y > 0.5) linearColor += bloom.SampleLevel(bloomSampler, uv, 0).rgb * .09;

    // Calibrate legacy Xbox SDR linear light into GT7's photographic dynamic range:
    // 1. Luminance-preserving S-curve contrast expansion around middle gray (0.17)
    //    grounds lifted milky shadows and expands highlights into GT7's smooth shoulder.
    //    A shadow floor guard protects already-dark dusk/night stages from crushing.
    // 2. Perceptual vibrance restores depth to washed-out colors without over-saturating
    //    vivid car paint or introducing color noise in deep shadows.
    linearColor = max(linearColor, 0.0);
    float luma = dot(linearColor, float3(0.2126, 0.7152, 0.0722));
    if (luma > 1e-5)
    {
        float darkStage = saturate(fuseFlags.z);
        float pivot = 0.165;
        float shadowGuard = lerp(0.042, 0.067, darkStage);
        float contrast = lerp(1.28, 1.14, darkStage);
        float highlightGain = lerp(1.15, 1.07, darkStage);
        float ratio = (luma + shadowGuard) / (pivot + shadowGuard);
        float contrastScale = min(pow(ratio, contrast - 1.0), 1.80) * highlightGain;
        linearColor *= contrastScale;
        luma *= contrastScale;

        float peak = max(linearColor.r, max(linearColor.g, linearColor.b));
        float trough = min(linearColor.r, min(linearColor.g, linearColor.b));
        float sat = (peak - trough) / max(peak, 1e-4);
        float lumaWeight = smoothstep(0.004, 0.050, luma) * (1.0 - 0.35 * smoothstep(0.65, 1.80, luma));
        float chromaBoost = 1.0 + lerp(0.35, 0.08, sat) * lumaWeight;
        linearColor = max(luma + (linearColor - luma) * chromaBoost, 0.0);
    }

    float inputWhite = settings.x != 0 ? settings.z / 100.0 : 2.5;
    float3 mapped = gran_turismo_7(linearColor * inputWhite, settings.y, settings.x != 0);
    // SDL expects linear Rec.709 relative to OS SDR white, rather than GT7's 100-nit units.
    color.rgb = settings.x != 0 ? max(gt7_to_rec709(mapped), 0) * 100.0 / settings.z : saturate(mapped);
    if (settings.w != 0) color.rgb = settings.x != 0 ? encodeSRGB(min(color.rgb, settings.y / settings.z)) : encodeSRGBFast(color.rgb);
    return color;
}
