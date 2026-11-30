#include "srgb.hlsli"

Texture2D<float4> rearColor : register(t0, space2);
Texture2D<float> rearDepth : register(t1, space2);
SamplerState linearClamp : register(s0, space2);
SamplerState pointClamp : register(s1, space2);

cbuffer ResolveParams : register(b0, space3)
{
    float4 extents; // srcW, srcH, dstW, dstH
};

struct Output
{
    float4 color : SV_Target0;
    float depth : SV_Depth;
};

Output main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    Output o;
    float2 srcSize = max(extents.xy, float2(1, 1));
    float2 dstSize = max(extents.zw, float2(1, 1));
    int2 maxCoord = int2(srcSize) - 1;
    if (srcSize.x > dstSize.x || srcSize.y > dstSize.y)
    {
        float2 halfFootprint = 0.5 * srcSize / dstSize;
        float2 center = uv * srcSize;
        float2 minPos = clamp(center - halfFootprint, float2(0, 0), srcSize);
        float2 maxPos = clamp(center + halfFootprint, float2(0, 0), srcSize);
        int2 lo = clamp(int2(floor(minPos)), int2(0, 0), maxCoord);
        int2 hi = clamp(int2(ceil(maxPos)) - 1, lo, maxCoord);
        float3 sumRgb = 0;
        float sumA = 0;
        float sumW = 0;
        [loop] for (int y = lo.y; y <= hi.y; ++y)
        {
            float wy = max(0.0, min(float(y + 1), maxPos.y) - max(float(y), minPos.y));
            [loop] for (int x = lo.x; x <= hi.x; ++x)
            {
                float wx = max(0.0, min(float(x + 1), maxPos.x) - max(float(x), minPos.x));
                float w = wx * wy;
                if (w <= 0.0) continue;
                float4 s = rearColor.Load(int3(x, y, 0));
                sumRgb += decodeSRGB(max(s.rgb, 0.0)) * w;
                sumA += s.a * w;
                sumW += w;
            }
        }
        float invW = sumW > 1e-6 ? rcp(sumW) : 1.0;
        o.color = float4(encodeSRGB(sumRgb * invW), sumA * invW);
    }
    else if (abs(srcSize.x - dstSize.x) < 0.5 && abs(srcSize.y - dstSize.y) < 0.5)
    {
        int2 p = clamp(int2(uv * srcSize), int2(0, 0), maxCoord);
        o.color = rearColor.Load(int3(p, 0));
    }
    else
    {
        float2 coord = uv * srcSize - 0.5;
        int2 p0 = int2(floor(coord));
        float2 f = saturate(coord - float2(p0));
        int2 c00 = clamp(p0, int2(0, 0), maxCoord);
        int2 c10 = clamp(p0 + int2(1, 0), int2(0, 0), maxCoord);
        int2 c01 = clamp(p0 + int2(0, 1), int2(0, 0), maxCoord);
        int2 c11 = clamp(p0 + int2(1, 1), int2(0, 0), maxCoord);
        float4 s00 = rearColor.Load(int3(c00, 0));
        float4 s10 = rearColor.Load(int3(c10, 0));
        float4 s01 = rearColor.Load(int3(c01, 0));
        float4 s11 = rearColor.Load(int3(c11, 0));
        float3 top = lerp(decodeSRGB(max(s00.rgb, 0.0)), decodeSRGB(max(s10.rgb, 0.0)), f.x);
        float3 bot = lerp(decodeSRGB(max(s01.rgb, 0.0)), decodeSRGB(max(s11.rgb, 0.0)), f.x);
        float alpha = lerp(lerp(s00.a, s10.a, f.x), lerp(s01.a, s11.a, f.x), f.y);
        o.color = float4(encodeSRGB(lerp(top, bot, f.y)), alpha);
    }
    o.depth = rearDepth.SampleLevel(pointClamp, uv, 0);
    return o;
}
