#include "motion_blur.hlsli"
Texture2D<float2> tiles : register(t0, space2);
SamplerState tileSampler : register(s0, space2);

float2 main(Input input) : SV_Target0
{
    int2 center = int2(input.position.xy);
    int2 size = (int2(dimensions.xy) + 15) / 16;
    float2 largest = 0;
    float largestSquared = 0;
    // Two tiles cover the maximum 32-input-pixel blur radius, including silhouettes.
    [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x)
    {
        float2 v = tiles.Load(int3(clamp(center + int2(x, y), 0, size - 1), 0));
        float magnitude = dot(v, v);
        if (magnitude > largestSquared) { largest = v; largestSquared = magnitude; }
    }
    return largest;
}
