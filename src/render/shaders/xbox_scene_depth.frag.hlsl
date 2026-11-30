Texture2D<float> sceneDepth : register(t0, space2);
SamplerState pointClamp : register(s0, space2);

cbuffer Settings : register(b0, space3) { float4 clipZW; }

float main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float depth = sceneDepth.SampleLevel(pointClamp, uv, 0);
    if (depth <= 0 || depth >= 1) return 0;
    // Recover eye-space Z from the original row-vector perspective transform.
    return abs((clipZW.z - depth * clipZW.w) / (depth * clipZW.y - clipZW.x));
}
