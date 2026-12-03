#include "dof_common.hlsli"

Texture2D<float4> farBokehTex : register(t0, space2);
SamplerState farBokehSampler : register(s0, space2);
#ifndef DOF_FAR_ONLY
Texture2D<float4> nearBokehTex : register(t1, space2);
SamplerState nearBokehSampler : register(s1, space2);
#endif

#ifdef DOF_FAR_ONLY
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float2 invHalf = 1.0 / max(dimensions.zw, 1.0);
    float2 offsets[4] = {
        float2(-0.5, -0.5) * invHalf,
        float2( 0.5, -0.5) * invHalf,
        float2(-0.5,  0.5) * invHalf,
        float2( 0.5,  0.5) * invHalf
    };

    float3 farRgb = 0.0;
    float farW = 0.0;
    float farAlpha = 0.0;

    [unroll] for (int i = 0; i < 4; ++i)
    {
        float4 f = farBokehTex.SampleLevel(farBokehSampler, saturate(uv + offsets[i]), 0);
        float fw = max(f.a, 0.0);
        farRgb += f.rgb * fw;
        farW += fw;
        farAlpha += fw;
    }

    return float4(farW > 1e-4 ? (farRgb / farW) : 0.0, farAlpha * 0.25);
}
#else
struct Output
{
    float4 farSmooth : SV_Target0;
    float4 nearSmooth : SV_Target1;
};

// 4-tap bilinear 3x3 tent filter (smooths concentric sampling while keeping bokeh disc edges crisp
// and preventing zero-alpha empty pixels from darkening blurred edges).
Output main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    float2 invHalf = 1.0 / max(dimensions.zw, 1.0);
    float2 offsets[4] = {
        float2(-0.5, -0.5) * invHalf,
        float2( 0.5, -0.5) * invHalf,
        float2(-0.5,  0.5) * invHalf,
        float2( 0.5,  0.5) * invHalf
    };

    float3 farRgb = 0.0;
    float farW = 0.0;
    float farAlpha = 0.0;

    float3 nearRgb = 0.0;
    float nearW = 0.0;
    float nearAlpha = 0.0;

    [unroll] for (int i = 0; i < 4; ++i)
    {
        float2 sUV = saturate(uv + offsets[i]);
        float4 f = farBokehTex.SampleLevel(farBokehSampler, sUV, 0);
        float fw = max(f.a, 0.0);
        farRgb += f.rgb * fw;
        farW += fw;
        farAlpha += fw;

        float4 n = nearBokehTex.SampleLevel(nearBokehSampler, sUV, 0);
        float nw = max(n.a, 0.0);
        nearRgb += n.rgb * nw;
        nearW += nw;
        nearAlpha += nw;
    }

    Output o;
    o.farSmooth = float4(farW > 1e-4 ? (farRgb / farW) : 0.0, farAlpha * 0.25);
    o.nearSmooth = float4(nearW > 1e-4 ? (nearRgb / nearW) : 0.0, nearAlpha * 0.25);
    return o;
}
#endif
