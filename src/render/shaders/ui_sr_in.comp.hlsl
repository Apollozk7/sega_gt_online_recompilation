// SRVGGNetCompact Layer 0: Conv2D(3 -> 64, 3x3) + PReLU(64) on a spatial tile.
// Processes 2 horizontal pixels per thread (16x8 tile per 8x8 workgroup) to halve
// weight memory loads and FP16 unpack ALU across every pixel.

ByteAddressBuffer inRgba : register(t0, space0);
ByteAddressBuffer weights : register(t1, space0);

RWByteAddressBuffer outFeat : register(u0, space1);

cbuffer InParams : register(b0, space2)
{
    uint width;
    uint height;
    uint pad0;
    uint pad1;
};

groupshared float3 s_in[10][18];

uint pack2(float a, float b)
{
    return (f32tof16(a) & 0xffffu) | (f32tof16(b) << 16);
}

float2 unpack2(uint u)
{
    return float2(f16tof32(u & 0xffffu), f16tof32(u >> 16));
}

float3 loadPixel(int2 coord)
{
    int2 c = clamp(coord, int2(0, 0), int2(width - 1u, height - 1u));
    uint2 packed = inRgba.Load2((uint(c.y) * width + uint(c.x)) * 8u);
    float2 rg = unpack2(packed.x);
    float b = unpack2(packed.y).x;
    return float3(rg.x, rg.y, b);
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 ltid : SV_GroupThreadID)
{
    int2 tileOrigin = int2(gid.x * 16u, gid.y * 8u) - int2(1, 1);
    uint lane = ltid.y * 8u + ltid.x;
    for (uint i = lane; i < 180u; i += 64u)
    {
        uint sy = i / 18u;
        uint sx = i - sy * 18u;
        s_in[sy][sx] = loadPixel(tileOrigin + int2(sx, sy));
    }
    GroupMemoryBarrierWithGroupSync();

    uint py = gid.y * 8u + ltid.y;
    uint px0 = gid.x * 16u + ltid.x * 2u;
    if (py >= height || px0 >= width) return;
    bool hasP1 = (px0 + 1u) < width;

    uint outBase0 = (py * width + px0) * 128u;
    uint outBase1 = outBase0 + 128u;
    uint lx0 = ltid.x * 2u;

    [unroll] for (uint og = 0u; og < 4u; ++og)
    {
        uint4 b0 = weights.Load4(4608u + og * 32u);
        uint4 b1 = weights.Load4(4608u + og * 32u + 16u);
        float4 a0 = float4(unpack2(b0.x), unpack2(b0.y));
        float4 a1 = float4(unpack2(b0.z), unpack2(b0.w));
        float4 a2 = float4(unpack2(b1.x), unpack2(b1.y));
        float4 a3 = float4(unpack2(b1.z), unpack2(b1.w));
        float4 c0 = a0, c1 = a1, c2 = a2, c3 = a3;

        [unroll] for (uint ky = 0u; ky < 3u; ++ky)
        {
            [unroll] for (uint kx = 0u; kx < 3u; ++kx)
            {
                float3 p0 = s_in[ltid.y + ky][lx0 + kx];
                float3 p1 = s_in[ltid.y + ky][lx0 + kx + 1u];
                uint kBase = (og * 9u + ky * 3u + kx) * 128u;

                [unroll] for (uint ic = 0u; ic < 3u; ++ic)
                {
                    float v0 = ic == 0u ? p0.x : (ic == 1u ? p0.y : p0.z);
                    float v1 = ic == 0u ? p1.x : (ic == 1u ? p1.y : p1.z);
                    uint wOff = kBase + ic * 32u;
                    uint4 w0 = weights.Load4(wOff);
                    uint4 w1 = weights.Load4(wOff + 16u);
                    float4 k0 = float4(unpack2(w0.x), unpack2(w0.y));
                    float4 k1 = float4(unpack2(w0.z), unpack2(w0.w));
                    float4 k2 = float4(unpack2(w1.x), unpack2(w1.y));
                    float4 k3 = float4(unpack2(w1.z), unpack2(w1.w));
                    a0 += k0 * v0; a1 += k1 * v0; a2 += k2 * v0; a3 += k3 * v0;
                    c0 += k0 * v1; c1 += k1 * v1; c2 += k2 * v1; c3 += k3 * v1;
                }
            }
        }

        uint4 p0w = weights.Load4(4736u + og * 32u);
        uint4 p1w = weights.Load4(4736u + og * 32u + 16u);
        float4 s0 = float4(unpack2(p0w.x), unpack2(p0w.y));
        float4 s1 = float4(unpack2(p0w.z), unpack2(p0w.w));
        float4 s2 = float4(unpack2(p1w.x), unpack2(p1w.y));
        float4 s3 = float4(unpack2(p1w.z), unpack2(p1w.w));

        a0 = max(a0, 0.0) + min(a0, 0.0) * s0;
        a1 = max(a1, 0.0) + min(a1, 0.0) * s1;
        a2 = max(a2, 0.0) + min(a2, 0.0) * s2;
        a3 = max(a3, 0.0) + min(a3, 0.0) * s3;
        outFeat.Store4(outBase0 + og * 32u, uint4(pack2(a0.x, a0.y), pack2(a0.z, a0.w),
                                                  pack2(a1.x, a1.y), pack2(a1.z, a1.w)));
        outFeat.Store4(outBase0 + og * 32u + 16u, uint4(pack2(a2.x, a2.y), pack2(a2.z, a2.w),
                                                        pack2(a3.x, a3.y), pack2(a3.z, a3.w)));

        if (hasP1)
        {
            c0 = max(c0, 0.0) + min(c0, 0.0) * s0;
            c1 = max(c1, 0.0) + min(c1, 0.0) * s1;
            c2 = max(c2, 0.0) + min(c2, 0.0) * s2;
            c3 = max(c3, 0.0) + min(c3, 0.0) * s3;
            outFeat.Store4(outBase1 + og * 32u, uint4(pack2(c0.x, c0.y), pack2(c0.z, c0.w),
                                                      pack2(c1.x, c1.y), pack2(c1.z, c1.w)));
            outFeat.Store4(outBase1 + og * 32u + 16u, uint4(pack2(c2.x, c2.y), pack2(c2.z, c2.w),
                                                            pack2(c3.x, c3.y), pack2(c3.z, c3.w)));
        }
    }
}
