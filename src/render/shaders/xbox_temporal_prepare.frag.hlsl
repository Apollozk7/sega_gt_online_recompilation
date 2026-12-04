#include "srgb.hlsli"
Texture2D<float4> scene : register(t0, space2);
Texture2D<float> sceneDepth : register(t1, space2);
Texture2D<float4> sceneVelocity : register(t2, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState depthSampler : register(s1, space2);
SamplerState velocitySampler : register(s2, space2);
cbuffer Settings : register(b0, space3)
{
    row_major float4x4 previousClip;
    float4 dimensions; // render width, height, dilate3x3 (DLSS), hasVelocity
    float4 mirrorRect; // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
};
bool inMirror(float2 p)
{
    return mirrorRect.z > mirrorRect.x && all(p >= mirrorRect.xy) && all(p <= mirrorRect.zw);
}
struct Inputs
{
    float4 color : SV_Target0;
    float depth : SV_Target1;
    float2 motion : SV_Target2;
    float reactive : SV_Target3;
};
Inputs main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    Inputs result;
    // 3D geometry is already rasterized with Halton subpixel projection jitter.
    // Sample color, depth and per-pixel velocity at the same texel so edges stay crisp.
    float4 color = scene.SampleLevel(sceneSampler, uv, 0);
    result.color = float4(decodeSRGB(color.rgb), color.a);
    result.depth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    if (inMirror(uv))
    {
        result.motion = 0;
        result.reactive = 1;
        return result;
    }
    float4 centerVel = dimensions.w != 0 ? sceneVelocity.SampleLevel(velocitySampler, uv, 0) : float4(0, 0, 0, 0);
    float4 vel = centerVel;
    bool isWheelCenter = centerVel.w >= 31.5;
    if (dimensions.z != 0 && dimensions.w != 0)
    {
        bool revZ = dimensions.z < 0;
        float nearest = result.depth;
        float2 bestUV = uv;
        bool moved = false;
        float2 stepUV = 1.0 / dimensions.xy;
        [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0) continue;
            float2 tapUV = saturate(uv + float2(x, y) * stepUV);
            if (inMirror(tapUV)) continue;
            float z = sceneDepth.SampleLevel(depthSampler, tapUV, 0);
            if (revZ ? (z > nearest) : (z < nearest))
            {
                nearest = z;
                bestUV = tapUV;
                moved = true;
            }
        }
        if (moved)
        {
            float4 tv = sceneVelocity.SampleLevel(velocitySampler, bestUV, 0);
            // Never let road/world pixels below a rear tire overwrite wheel velocity during
            // 3x3 nearest-depth dilation, or DLSS smears road history across the tire edge.
            if (tv.w > 0 && !(isWheelCenter && tv.w < 2.0))
                vel = tv;
        }
    }
    if (vel.w > 0 && all(isfinite(vel.xy)))
    {
        result.motion = -vel.xy * dimensions.xy;
        result.reactive = (isWheelCenter || vel.w >= 31.5) ? 0.85 : 0;
    }
    else if (result.depth > 0 && result.depth < 1)
    {
        float4 clip = float4(uv * float2(2, -2) + float2(-1, 1), result.depth, 1);
        float4 old = mul(clip, previousClip);
        result.motion = old.w > 0 ? (old.xy / old.w - clip.xy) * float2(.5, -.5) * dimensions.xy : 0;
        result.reactive = 1;
    }
    else
    {
        result.motion = 0;
        result.reactive = 1;
    }
    return result;
}
