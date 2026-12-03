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
    int2 pixel = int2(position.xy);
    float4 sharpSample = sceneTex.Load(int3(pixel, 0));

    float z;
    if (jitterAndDir.x == 0.0 && jitterAndDir.y == 0.0)
    {
        float d = depthTex.Load(int3(pixel, 0));
        if (d <= 0.0 || d >= 1.0)
        {
            z = 1e5;
        }
        else
        {
            float denom = d * projection.y - projection.x;
            float rawZ = abs(denom) > 1e-8 ? abs((projection.z - d * projection.w) / denom) : 1e5;
            z = isfinite(rawZ) ? min(rawZ, 1e5) : 1e5;
        }
    }
    else
    {
        z = dofLinearDepth(depthTex, depthSampler, uv);
    }
    float coc = dofSignedCoC(z);
    float farCoC = max(coc, 0.0);
    float nearCoC = max(-coc, 0.0);
    bool nearEnabled = jitterAndDir.z > 0.001;

    // Fast path for sharp in-focus pixels (70-85% of screen in live racing & garage):
    // skip bokeh texture fetches and sRGB decode/encode completely.
    if (farCoC < 0.015 && !nearEnabled)
    {
        return sharpSample;
    }

    float4 nearBokeh = 0.0;
    float nearAlpha = 0.0;
    if (nearEnabled)
    {
        nearBokeh = nearSmoothTex.SampleLevel(nearSmoothSampler, uv, 0);
        nearAlpha = saturate(nearBokeh.a);
        if (nearCoC > 0.012 && nearAlpha > 1e-4)
        {
            nearAlpha = max(nearAlpha, smoothstep(0.012, 0.16, nearCoC));
        }
        if (farCoC < 0.015 && nearAlpha <= 1e-4)
        {
            return sharpSample;
        }
    }

    float3 sharpLinear = decodeSRGBFastHdr(sharpSample.rgb);
    float3 result = sharpLinear;

    if (farCoC >= 0.015)
    {
        float4 farBokeh = farSmoothTex.SampleLevel(farSmoothSampler, uv, 0);
        float farBlend = smoothstep(0.02, 0.26, farCoC) * smoothstep(0.0, 0.25, farBokeh.a);
        result = lerp(result, farBokeh.rgb, farBlend);
    }

    if (nearEnabled && nearAlpha > 1e-4)
    {
        result = lerp(result, nearBokeh.rgb, nearAlpha);
    }

    return float4(encodeSRGBFastHdr(max(result, 0.0)), sharpSample.a);
}
