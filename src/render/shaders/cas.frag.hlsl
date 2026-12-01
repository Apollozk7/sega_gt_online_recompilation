#include "srgb.hlsli"
Texture2D<float4> scene : register(t0, space2);
SamplerState sceneSampler : register(s0, space2);
cbuffer Settings : register(b0, space3) { float4 settings; }

// Exact FidelityFX CAS 1:1 sharpen-only (sharpness = 0.3, green-channel contrast weight)
// without per-pixel CasSetup overhead or per-tap center-coordinate branches.
// settings.z == 0: sRGB in & out, == 1: linear in & out, == 2: linear in, sRGB out (fused with gt7_output).
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 maxCoord = int2(settings.xy) - 1;
    int2 c = clamp(int2(position.xy), 0, maxCoord);
    float invWhite = 1.0 / settings.w;
    float4 centerSample = scene.Load(int3(c, 0));
    float3 e = centerSample.rgb;
    float3 b = scene.Load(int3(c.x, max(c.y - 1, 0), 0)).rgb;
    float3 d = scene.Load(int3(max(c.x - 1, 0), c.y, 0)).rgb;
    float3 f = scene.Load(int3(min(c.x + 1, maxCoord.x), c.y, 0)).rgb;
    float3 h = scene.Load(int3(c.x, min(c.y + 1, maxCoord.y), 0)).rgb;
    if (settings.z < 0.5)
    {
        if (settings.w > 1.001)
        {
            b = decodeSRGBFastHdr(b);
            d = decodeSRGBFastHdr(d);
            e = decodeSRGBFastHdr(e);
            f = decodeSRGBFastHdr(f);
            h = decodeSRGBFastHdr(h);
        }
        else
        {
            b = decodeSRGBFast(b);
            d = decodeSRGBFast(d);
            e = decodeSRGBFast(e);
            f = decodeSRGBFast(f);
            h = decodeSRGBFast(h);
        }
    }
    b = saturate(b * invWhite);
    d = saturate(d * invWhite);
    e = saturate(e * invWhite);
    f = saturate(f * invWhite);
    h = saturate(h * invWhite);
    float mnG = min(min(d.g, e.g), min(f.g, min(b.g, h.g)));
    float mxG = max(max(d.g, e.g), max(f.g, max(b.g, h.g)));
    float ampG = sqrt(saturate(min(mnG, 1.0 - mxG) / max(mxG, 1e-6)));
    // peak = -1.0 / lerp(8.0, 5.0, 0.3) = -1.0 / 7.1
    float wG = ampG * (-1.0 / 7.1);
    float rcpWeight = 1.0 / (1.0 + 4.0 * wG);
    float3 color = saturate(((b + d + f + h) * wG + e) * rcpWeight) * settings.w;
    if (settings.z < 0.5 || settings.z > 1.5)
        color = settings.w > 1.001 ? encodeSRGBFastHdr(color) : encodeSRGBFast(color);
    return float4(color, centerSample.a);
}
