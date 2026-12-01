Texture2D<float> sceneDepth : register(t0, space2);
Texture2D<float4> sceneVelocity : register(t1, space2);
SamplerState depthSampler : register(s0, space2);
SamplerState velocitySampler : register(s1, space2);

cbuffer Settings : register(b0, space3)
{
    row_major float4x4 previousClip;
    float4 dimensions; // render width, height, unused, hasVelocity
    float4 mirrorRect; // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
};

bool inMirror(float2 p)
{
    return mirrorRect.z > mirrorRect.x && all(p >= mirrorRect.xy) && all(p <= mirrorRect.zw);
}

struct Outputs
{
    float depth : SV_Target0;
    float2 motion : SV_Target1;
};

Outputs main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    Outputs result;
    result.depth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    if (inMirror(uv))
    {
        result.motion = 0;
        return result;
    }

    float4 vel = dimensions.w != 0 ? sceneVelocity.SampleLevel(velocitySampler, uv, 0) : float4(0, 0, 0, 0);
    if (vel.w > 0 && all(isfinite(vel.xy)))
    {
        result.motion = -vel.xy * dimensions.xy;
    }
    else if (result.depth > 0 && result.depth < 1)
    {
        float4 clip = float4(uv * float2(2, -2) + float2(-1, 1), result.depth, 1);
        float4 old = mul(clip, previousClip);
        result.motion = old.w > 0 ? (old.xy / old.w - clip.xy) * float2(0.5, -0.5) * dimensions.xy : 0;
    }
    else
    {
        result.motion = 0;
    }
    return result;
}
