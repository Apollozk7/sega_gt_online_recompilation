Texture2D<float4> baseline : register(t0, space2);
Texture2D<float> sceneDepth : register(t1, space2);
SamplerState pointClamp : register(s0, space2);
SamplerState depthClamp : register(s1, space2);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 car = baseline.SampleLevel(pointClamp, uv, 0);
    float depth = sceneDepth.SampleLevel(depthClamp, uv, 0);
    // SV_Position.z before D24 quantization may differ by one depth unit.
    return car.a >= 0 && abs(car.a - depth) <= 1.0 / 16777215.0 ? float4(car.rgb, 1) : 0;
}
