Texture2D<float4> background : register(t0, space2);
SamplerState pointSampler : register(s0, space2);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    return max(background.SampleLevel(pointSampler, uv, 0), 1);
}
