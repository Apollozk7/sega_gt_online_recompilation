// NV2A 3x3 Gaussian convolution with offsets in original Xbox texels.
float4 xboxGaussian(Texture2D<float4> image, SamplerState samplerState, float2 uv, float2 texel)
{
    float4 value = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            value += image.SampleLevel(samplerState, uv + float2(x, y) * texel, 0) *
                     (x == 0 ? 2 : 1) * (y == 0 ? 2 : 1) / 16;
    return value;
}
