// SRVGGNetCompact Body Layer: Conv2D(64 -> 64, 3x3) + PReLU(64).
// Uses an 8x8 spatial tile with a 1-pixel halo (10x10x64 halfs = 12.5 KB) in
// groupshared memory so all 64 lanes broadcast identical weight loads from L1/L2.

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

groupshared uint s_tile[10][10][32];

uint pack2(float a, float b)
{
    return (f32tof16(a) & 0xffffu) | (f32tof16(b) << 16);
}

float2 unpack2(uint u)
{
    return float2(f16tof32(u & 0xffffu), f16tof32(u >> 16));
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 ltid : SV_GroupThreadID, uint3 tid : SV_DispatchThreadID)
{
    int2 tileOrigin = int2(gid.xy) * 8 - int2(1, 1);
    int2 maxCoord = int2(width - 1u, height - 1u);
    uint lane = ltid.y * 8u + ltid.x;

    for (uint i = lane; i < 100u; i += 64u)
    {
        uint sy = i / 10u;
        uint sx = i - sy * 10u;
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

    if (tid.x >= width || tid.y >= height) return;

    uint layerBase = 4864u + layerIndex * 73984u;
    uint biasBase = layerBase + 73728u;
    uint preluBase = layerBase + 73856u;
    uint outBase = (tid.y * width + tid.x) * 128u;

    for (uint og = 0u; og < 4u; ++og)
    {
        uint4 b0 = weights.Load4(biasBase + og * 32u);
        uint4 b1 = weights.Load4(biasBase + og * 32u + 16u);
        float4 acc0 = float4(unpack2(b0.x), unpack2(b0.y));
        float4 acc1 = float4(unpack2(b0.z), unpack2(b0.w));
        float4 acc2 = float4(unpack2(b1.x), unpack2(b1.y));
        float4 acc3 = float4(unpack2(b1.z), unpack2(b1.w));

        uint ogBase = layerBase + og * 18432u; // 9 * 64 * 32 bytes

        for (uint ky = 0u; ky < 3u; ++ky)
        {
            for (uint kx = 0u; kx < 3u; ++kx)
            {
                uint kBase = ogBase + (ky * 3u + kx) * 2048u; // 64 * 32 bytes
                for (uint ic2 = 0u; ic2 < 32u; ++ic2)
                {
                    float2 iv = unpack2(s_tile[ltid.y + ky][ltid.x + kx][ic2]);
                    uint wOff0 = kBase + (ic2 * 2u) * 32u;
                    uint4 w00 = weights.Load4(wOff0);
                    uint4 w01 = weights.Load4(wOff0 + 16u);
                    acc0 += float4(unpack2(w00.x), unpack2(w00.y)) * iv.x;
                    acc1 += float4(unpack2(w00.z), unpack2(w00.w)) * iv.x;
                    acc2 += float4(unpack2(w01.x), unpack2(w01.y)) * iv.x;
                    acc3 += float4(unpack2(w01.z), unpack2(w01.w)) * iv.x;

                    uint wOff1 = wOff0 + 32u;
                    uint4 w10 = weights.Load4(wOff1);
                    uint4 w11 = weights.Load4(wOff1 + 16u);
                    acc0 += float4(unpack2(w10.x), unpack2(w10.y)) * iv.y;
                    acc1 += float4(unpack2(w10.z), unpack2(w10.w)) * iv.y;
                    acc2 += float4(unpack2(w11.x), unpack2(w11.y)) * iv.y;
                    acc3 += float4(unpack2(w11.z), unpack2(w11.w)) * iv.y;
                }
            }
        }

        uint4 p0 = weights.Load4(preluBase + og * 32u);
        uint4 p1 = weights.Load4(preluBase + og * 32u + 16u);
        float4 s0 = float4(unpack2(p0.x), unpack2(p0.y));
        float4 s1 = float4(unpack2(p0.z), unpack2(p0.w));
        float4 s2 = float4(unpack2(p1.x), unpack2(p1.y));
        float4 s3 = float4(unpack2(p1.z), unpack2(p1.w));

        acc0 = max(acc0, 0.0) + min(acc0, 0.0) * s0;
        acc1 = max(acc1, 0.0) + min(acc1, 0.0) * s1;
        acc2 = max(acc2, 0.0) + min(acc2, 0.0) * s2;
        acc3 = max(acc3, 0.0) + min(acc3, 0.0) * s3;

        outFeat.Store4(outBase + og * 32u, uint4(pack2(acc0.x, acc0.y), pack2(acc0.z, acc0.w),
                                                 pack2(acc1.x, acc1.y), pack2(acc1.z, acc1.w)));
        outFeat.Store4(outBase + og * 32u + 16u, uint4(pack2(acc2.x, acc2.y), pack2(acc2.z, acc2.w),
                                                       pack2(acc3.x, acc3.y), pack2(acc3.z, acc3.w)));
    }
}
