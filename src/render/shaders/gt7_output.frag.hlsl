#include "gt7_tonemapping.hlsli"
#include "srgb.hlsli"
Texture2D<float4> scene : register(t0, space2);
SamplerState sceneSampler : register(s0, space2);
cbuffer Settings : register(b0, space3) { float4 settings; }
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 color = scene.Load(int3(int2(position.xy), 0));
    if (settings.w != 0) color.rgb = decodeSRGB(color.rgb);
    float inputWhite = settings.x != 0 ? settings.z / 100.0 : 2.5;
    float3 mapped = gran_turismo_7(max(color.rgb, 0) * inputWhite, settings.y, settings.x != 0);
    // SDL expects linear Rec.709 relative to OS SDR white, rather than GT7's 100-nit units.
    color.rgb = settings.x != 0 ? max(gt7_to_rec709(mapped), 0) * 100.0 / settings.z : saturate(mapped);
    if (settings.w != 0) color.rgb = encodeSRGB(settings.x != 0 ? min(color.rgb, settings.y / settings.z) : color.rgb);
    return color;
}
