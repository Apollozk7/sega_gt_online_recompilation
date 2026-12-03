// Prepares a spatial tile of an Xbox UI texture for 4x SRVGGNetCompact AI upscaling:
// reads hardware-decoded RGBA texels and performs alpha-aware color bleed into
// transparent pixels (a < 0.02) so zero-alpha background RGB never bleeds halos
// across UI shapes during 3x3 convolutions.

Texture2D<float4> srcTex : register(t0, space0);
SamplerState srcSamp : register(s0, space0);

RWByteAddressBuffer outRgba : register(u0, space1);

cbuffer PrepParams : register(b0, space2)
{
    uint srcWidth;
    uint srcHeight;
    uint padX0;
    uint padY0;
    uint padWidth;
    uint padHeight;
    uint hasAlpha;
    uint pad0;
};

uint pack2(float a, float b)
{
    return (f32tof16(a) & 0xffffu) | (f32tof16(b) << 16);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= padWidth || tid.y >= padHeight) return;

    int2 p = int2(padX0 + tid.x, padY0 + tid.y);
    int2 dims = int2(srcWidth, srcHeight);
    float4 c = srcTex.Load(int3(p, 0));
    float3 rgb = saturate(c.rgb);
    float alpha = hasAlpha != 0u ? saturate(c.a) : 1.0;

    if (hasAlpha != 0u && alpha < 0.02)
    {
        float3 sum = 0.0;
        float wsum = 0.0;
        [unroll] for (int dy = -2; dy <= 2; ++dy)
        {
            [unroll] for (int dx = -2; dx <= 2; ++dx)
            {
                if (dx == 0 && dy == 0) continue;
                int2 q = clamp(p + int2(dx, dy), int2(0, 0), dims - 1);
                float4 n = srcTex.Load(int3(q, 0));
                if (n.a >= 0.05)
                {
                    float w = n.a / float(dx * dx + dy * dy);
                    sum += saturate(n.rgb) * w;
                    wsum += w;
                }
            }
        }
        if (wsum > 0.0)
            rgb = sum / wsum;
    }

    uint byteOffset = (tid.y * padWidth + tid.x) * 8u;
    outRgba.Store2(byteOffset, uint2(pack2(rgb.r, rgb.g), pack2(rgb.b, alpha)));
}
