Texture2D<float> sceneDepth : register(t0, space2);
SamplerState pointClamp : register(s0, space2);

cbuffer Settings : register(b0, space3)
{
    row_major float4x4 currentToPrevious;
    float4 clipZW;
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float depth = sceneDepth.SampleLevel(pointClamp, uv, 0);
    if (depth <= 0 || depth >= 1) return 0;
    float4 clip = float4(uv * float2(2, -2) + float2(-1, 1), depth, 1);
    float eyeZ = (clipZW.z - depth * clipZW.w) / (depth * clipZW.y - clipZW.x);
    float4 previous = mul(clip, currentToPrevious) * (eyeZ * clipZW.y + clipZW.w);
    if (previous.w <= .1) return 0;
    float2 delta = (clip.xy - previous.xy / previous.w) * float2(.5, -.5);
    return float4(delta, previous.w, 1);
}
