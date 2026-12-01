Texture2D<float4> source : register(t0, space2);
SamplerState sourceSampler : register(s0, space2);
cbuffer Region : register(b0, space3)
{
    float4 rect; // x, y, w, h in source texels
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    uint sw, sh;
    source.GetDimensions(sw, sh);
    float2 sampleUV = (rect.xy + uv * rect.zw) / float2(max(sw, 1u), max(sh, 1u));
    return source.SampleLevel(sourceSampler, sampleUV, 0);
}
