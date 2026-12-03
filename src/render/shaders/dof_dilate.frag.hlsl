#include "dof_common.hlsli"

Texture2D<float4> src0 : register(t0, space2);
Texture2D<float4> src1 : register(t1, space2);
SamplerState samp0 : register(s0, space2);
SamplerState samp1 : register(s1, space2);

// Separable dilation at quarter resolution.
// Pass 0 (jitterAndDir.x < 0.5): horizontal over nearPre (t0) and farPre (t1).
// Pass 1 (jitterAndDir.x >= 0.5): vertical over pass 0's RG16F output (t0).
float2 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    bool vertical = jitterAndDir.x >= 0.5;
    float2 stepUV = jitterAndDir.zw;
    // Quarter-res step spans 2 half-res pixels; cover full maxHalfRadius cleanly.
    int tapRadius = clamp(int(ceil(focusParams.z * 0.55)), 1, 9);

    float maxNear = 0.0;
    float maxFar = 0.0;

    [loop] for (int i = -tapRadius; i <= tapRadius; ++i)
    {
        float2 sampleUV = saturate(uv + stepUV * float(i));
        if (!vertical)
        {
            float n = src0.SampleLevel(samp0, sampleUV, 0).a;
            float f = src1.SampleLevel(samp1, sampleUV, 0).a;
            maxNear = max(maxNear, n);
            maxFar = max(maxFar, f);
        }
        else
        {
            float2 nf = src0.SampleLevel(samp0, sampleUV, 0).rg;
            maxNear = max(maxNear, nf.x);
            maxFar = max(maxFar, nf.y);
        }
    }

    return float2(maxNear, maxFar);
}
