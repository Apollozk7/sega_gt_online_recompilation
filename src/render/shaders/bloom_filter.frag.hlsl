Texture2D<float4> source : register(t0, space2);
Texture2D<float4> detail : register(t1, space2);
SamplerState sourceSampler : register(s0, space2);
SamplerState detailSampler : register(s1, space2);
cbuffer Settings : register(b0, space3) { float4 settings; }
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float3 light = 0;
    // Normalized tent filter for downsampling and smooth multiscale reconstruction.
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
        light += source.SampleLevel(sourceSampler, uv + float2(x,y)*settings.xy, 0).rgb *
                 (x == 0 ? 2 : 1) * (y == 0 ? 2 : 1) / 16;
    if (settings.z != 0) light = lerp(light, detail.SampleLevel(detailSampler, uv, 0).rgb, .5);
    return float4(light, 1);
}
