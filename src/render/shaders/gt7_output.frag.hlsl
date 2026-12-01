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
    float4 fuseFlags; // x: applyExposure, y: applyBloom, z: unused, w: unused
}
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 color = scene.Load(int3(int2(position.xy), 0));
    float3 linearColor = settings.w != 0 ? (settings.x != 0 ? decodeSRGB(max(color.rgb, 0)) : decodeSRGBFast(color.rgb)) : max(color.rgb, 0);
    if (fuseFlags.x > 0.5) linearColor *= exposure.Load(int3(0, 0, 0));
    if (fuseFlags.y > 0.5) linearColor += bloom.SampleLevel(bloomSampler, uv, 0).rgb * .12;
    float inputWhite = settings.x != 0 ? settings.z / 100.0 : 2.5;
    float3 mapped = gran_turismo_7(max(linearColor, 0) * inputWhite, settings.y, settings.x != 0);
    // SDL expects linear Rec.709 relative to OS SDR white, rather than GT7's 100-nit units.
    color.rgb = settings.x != 0 ? max(gt7_to_rec709(mapped), 0) * 100.0 / settings.z : saturate(mapped);
    if (settings.w != 0) color.rgb = settings.x != 0 ? encodeSRGB(min(color.rgb, settings.y / settings.z)) : encodeSRGBFast(color.rgb);
    return color;
}
