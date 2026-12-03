// SRVGGNetCompact Body Layer: Conv2D(64 -> 64, 3x3) + PReLU(64).
// 2x1 register blocking: each 8x8 workgroup computes a 16x8 spatial tile (2 horizontal
// pixels per thread), reusing every unpacked weight load across 2 pixels in registers
// to halve weight L1 bandwidth and f16tof32 ALU across all 16 body layers.

ByteAddressBuffer inFeat : register(t0, space0);
ByteAddressBuffer weights : register(t1, space0);

RWByteAddressBuffer outFeat : register(u0, space1);

cbuffer ConvParams : register(b0, space2)
{
    uint width;
    uint height;
    uint layerIndex; // 0..15
    uint pad0;
};

// 10 x 18 x 32 uints = 23,040 bytes (22.5 KB, single load & barrier for all 64 channels).
groupshared uint s_tile[10][18][32];

uint pack2(float a, float b)
{
    return (f32tof16(a) & 0xffffu) | (f32tof16(b) << 16);
}

float2 unpack2(uint u)
{
    return float2(f16tof32(u & 0xffffu), f16tof32(u >> 16));
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 ltid : SV_GroupThreadID)
{
    int2 tileOrigin = int2(gid.x * 16u, gid.y * 8u) - int2(1, 1);
    int2 maxCoord = int2(width - 1u, height - 1u);
    uint lane = ltid.y * 8u + ltid.x;

    for (uint i = lane; i < 180u; i += 64u)
    {
        uint sy = i / 18u;
        uint sx = i - sy * 18u;
        int2 c = clamp(tileOrigin + int2(sx, sy), int2(0, 0), maxCoord);
        uint srcOff = (uint(c.y) * width + uint(c.x)) * 128u;
        [unroll] for (uint q = 0u; q < 8u; ++q)
        {
            uint4 v = inFeat.Load4(srcOff + q * 16u);
            s_tile[sy][sx][q * 4u + 0u] = v.x;
            s_tile[sy][sx][q * 4u + 1u] = v.y;
            s_tile[sy][sx][q * 4u + 2u] = v.z;
            s_tile[sy][sx][q * 4u + 3u] = v.w;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint py = gid.y * 8u + ltid.y;
    uint px0 = gid.x * 16u + ltid.x * 2u;
    if (py >= height || px0 >= width) return;
    bool hasP1 = (px0 + 1u) < width;

    uint layerBase = 4864u + layerIndex * 73984u;
    uint biasBase = layerBase + 73728u;
    uint preluBase = layerBase + 73856u;
    uint outBase0 = (py * width + px0) * 128u;
    uint outBase1 = outBase0 + 128u;
    uint lx0 = ltid.x * 2u;

    for (uint og = 0u; og < 4u; ++og)
    {
        uint4 b0 = weights.Load4(biasBase + og * 32u);
        uint4 b1 = weights.Load4(biasBase + og * 32u + 16u);
        float4 a0 = float4(unpack2(b0.x), unpack2(b0.y));
        float4 a1 = float4(unpack2(b0.z), unpack2(b0.w));
        float4 a2 = float4(unpack2(b1.x), unpack2(b1.y));
        float4 a3 = float4(unpack2(b1.z), unpack2(b1.w));
        float4 c0 = a0, c1 = a1, c2 = a2, c3 = a3;

        uint ogBase = layerBase + og * 18432u; // 9 * 64 * 32 bytes

        for (uint ky = 0u; ky < 3u; ++ky)
        {
            uint sy = ltid.y + ky;
            for (uint kx = 0u; kx < 3u; ++kx)
            {
                uint sx0 = lx0 + kx;
                uint sx1 = sx0 + 1u;
                uint kBase = ogBase + (ky * 3u + kx) * 2048u; // 64 * 32 bytes
                for (uint ic2 = 0u; ic2 < 32u; ++ic2)
                {
                    float2 iv0 = unpack2(s_tile[sy][sx0][ic2]);
                    float2 iv1 = unpack2(s_tile[sy][sx1][ic2]);

                    uint wOff0 = kBase + (ic2 * 2u) * 32u;
                    uint4 w00 = weights.Load4(wOff0);
                    uint4 w01 = weights.Load4(wOff0 + 16u);
                    float4 k0 = float4(unpack2(w00.x), unpack2(w00.y));
                    float4 k1 = float4(unpack2(w00.z), unpack2(w00.w));
                    float4 k2 = float4(unpack2(w01.x), unpack2(w01.y));
                    float4 k3 = float4(unpack2(w01.z), unpack2(w01.w));
                    a0 += k0 * iv0.x; a1 += k1 * iv0.x; a2 += k2 * iv0.x; a3 += k3 * iv0.x;
                    c0 += k0 * iv1.x; c1 += k1 * iv1.x; c2 += k2 * iv1.x; c3 += k3 * iv1.x;

                    uint wOff1 = wOff0 + 32u;
                    uint4 w10 = weights.Load4(wOff1);
                    uint4 w11 = weights.Load4(wOff1 + 16u);
                    float4 m0 = float4(unpack2(w10.x), unpack2(w10.y));
                    float4 m1 = float4(unpack2(w10.z), unpack2(w10.w));
                    float4 m2 = float4(unpack2(w11.x), unpack2(w11.y));
                    float4 m3 = float4(unpack2(w11.z), unpack2(w11.w));
                    a0 += m0 * iv0.y; a1 += m1 * iv0.y; a2 += m2 * iv0.y; a3 += m3 * iv0.y;
                    c0 += m0 * iv1.y; c1 += m1 * iv1.y; c2 += m2 * iv1.y; c3 += m3 * iv1.y;
                }
            }
        }

        uint4 p0w = weights.Load4(preluBase + og * 32u);
        uint4 p1w = weights.Load4(preluBase + og * 32u + 16u);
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
