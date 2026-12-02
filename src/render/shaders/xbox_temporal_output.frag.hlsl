#include "srgb.hlsli"
Texture2D<float4> reconstructed : register(t0, space2);
Texture2D<float4> original : register(t1, space2);
SamplerState linearClamp : register(s0, space2);
SamplerState alphaSampler : register(s1, space2);
cbuffer Settings : register(b0, space3)
{
    float4 mirrorRect; // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
};
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
    float4 orig = original.SampleLevel(alphaSampler, uv, 0);
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw))
        return orig;
    return float4(encodeSRGBFastHdr(reconstructed.Load(int3(pixel, 0)).rgb), orig.a);
}
