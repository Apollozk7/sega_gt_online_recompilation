#include "dof_common.hlsli"
#include "srgb.hlsli"

Texture2D<float4> sceneTex : register(t0, space2);
Texture2D<float> depthTex : register(t1, space2);
Texture2D<float4> farSmoothTex : register(t2, space2);
Texture2D<float4> nearSmoothTex : register(t3, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState depthSampler : register(s1, space2);
SamplerState farSmoothSampler : register(s2, space2);
SamplerState nearSmoothSampler : register(s3, space2);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 sharpSample = sceneTex.Load(int3(int2(position.xy), 0));
    float3 sharpLinear = decodeSRGBFastHdr(sharpSample.rgb);

    float z = dofLinearDepth(depthTex, depthSampler, uv);
    float coc = dofSignedCoC(z);
    float farCoC = max(coc, 0.0);
    float nearCoC = max(-coc, 0.0);

    float4 farBokeh = farSmoothTex.SampleLevel(farSmoothSampler, uv, 0);
    float4 nearBokeh = nearSmoothTex.SampleLevel(nearSmoothSampler, uv, 0);

    // Smoothly transition from razor-sharp full-res subject into silky half-res far bokeh.
    float farBlend = smoothstep(0.012, 0.16, farCoC) * smoothstep(0.0, 0.25, farBokeh.a);
    float3 result = lerp(sharpLinear, farBokeh.rgb, farBlend);

    // Composite out-of-focus foreground over sharp subjects and background with physical alpha coverage.
    float nearAlpha = saturate(nearBokeh.a);
    if (nearCoC > 0.012 && nearAlpha > 1e-4)
    {
        nearAlpha = max(nearAlpha, smoothstep(0.012, 0.16, nearCoC));
    }
    if (nearAlpha > 1e-4)
    {
        result = lerp(result, nearBokeh.rgb, nearAlpha);
    }

    return float4(encodeSRGBFastHdr(max(result, 0.0)), sharpSample.a);
}
