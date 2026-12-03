#include "dof_common.hlsli"
#include "srgb.hlsli"

Texture2D<float4> sceneTex : register(t0, space2);
Texture2D<float> depthTex : register(t1, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState depthSampler : register(s1, space2);

#ifdef DOF_FAR_ONLY
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float2 halfInv = 0.5 / max(dimensions.zw, 1.0);
    float2 offsets[4] = {
        float2(-0.5, -0.5) * halfInv,
        float2( 0.5, -0.5) * halfInv,
        float2(-0.5,  0.5) * halfInv,
        float2( 0.5,  0.5) * halfInv
    };

    float3 farColor = 0.0;
    float farWeight = 0.0;
    float farCoCSum = 0.0;

    [unroll] for (int i = 0; i < 4; ++i)
    {
        float2 sampleUV = saturate(uv + offsets[i]);
        float z = dofLinearDepth(depthTex, depthSampler, sampleUV);
        float farC = max(dofSignedCoC(z), 0.0);
        if (farC > 0.002)
        {
            float3 linearRgb = min(decodeSRGBFastHdr(sceneTex.SampleLevel(sceneSampler, sampleUV, 0).rgb), 16.0);
            float wFar = farC + 0.02;
            farColor += linearRgb * wFar;
            farWeight += wFar;
            farCoCSum += farC;
        }
    }

    return float4(farWeight > 0.0 ? (farColor / farWeight) : 0.0, farCoCSum * 0.25);
}
#else
struct Output
{
    float4 farPre : SV_Target0;
    float4 nearPre : SV_Target1;
};

Output main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    float2 halfInv = 0.5 / max(dimensions.zw, 1.0);
    float2 offsets[4] = {
        float2(-0.5, -0.5) * halfInv,
        float2( 0.5, -0.5) * halfInv,
        float2(-0.5,  0.5) * halfInv,
        float2( 0.5,  0.5) * halfInv
    };

    float3 farColor = 0.0;
    float farWeight = 0.0;
    float farCoCSum = 0.0;

    float3 nearColor = 0.0;
    float nearWeight = 0.0;
    float nearCoCMax = 0.0;

    [unroll] for (int i = 0; i < 4; ++i)
    {
        float2 sampleUV = saturate(uv + offsets[i]);
        float z = dofLinearDepth(depthTex, depthSampler, sampleUV);
        float coc = dofSignedCoC(z);

        float farC = max(coc, 0.0);
        float nearC = max(-coc, 0.0);

        if (farC > 0.002 || nearC > 0.002)
        {
            float3 linearRgb = min(decodeSRGBFastHdr(sceneTex.SampleLevel(sceneSampler, sampleUV, 0).rgb), 16.0);

            if (farC > 0.002)
            {
                float wFar = farC + 0.02;
                farColor += linearRgb * wFar;
                farWeight += wFar;
                farCoCSum += farC;
            }

            if (nearC > 0.002)
            {
                float wNear = nearC + 0.02;
                nearColor += linearRgb * wNear;
                nearWeight += wNear;
                nearCoCMax = max(nearCoCMax, nearC);
            }
        }
    }

    Output o;
    o.farPre = float4(farWeight > 0.0 ? (farColor / farWeight) : 0.0, farCoCSum * 0.25);
    o.nearPre = float4(nearWeight > 0.0 ? (nearColor / nearWeight) : 0.0, nearCoCMax);
    return o;
}
#endif
