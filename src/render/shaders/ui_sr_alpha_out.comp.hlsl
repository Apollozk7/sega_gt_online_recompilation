// SRVGGNetCompact Output Layer (Alpha pass): Conv2D(64 -> 48, 3x3) + PixelShuffle(4x)
// + nearest alpha residual, averaging the 3 replicated channels and storing the
// 4x4 block of UNORM8 alpha values into alphaOut (16 bytes per source texel).

ByteAddressBuffer inFeat : register(t0, space0);
ByteAddressBuffer weights : register(t1, space0);
ByteAddressBuffer inRgba : register(t2, space0);

RWByteAddressBuffer alphaOut : register(u0, space1);

cbuffer OutParams : register(b0, space2)
{
    uint width;
    uint height;
    uint pad0;
    uint pad1;
};

groupshared uint s_tile[10][10][32];

float2 unpack2(uint u)
{
    return float2(f16tof32(u & 0xffffu), f16tof32(u >> 16));
}

uint packRow4(float4 v)
{
    uint4 q = uint4(saturate(v) * 255.0 + 0.5);
    return (q.x & 255u) | ((q.y & 255u) << 8) | ((q.z & 255u) << 16) | ((q.w & 255u) << 24);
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

    uint pixelIdx = tid.y * width + tid.x;
    uint2 packedBase = inRgba.Load2(pixelIdx * 8u);
    float baseA = unpack2(packedBase.y).y;

    // If the source pixel and all 8 neighbours are fully transparent, the 4x
    // alpha block is exactly zero — skip the conv so transparent regions stay
    // perfectly clean (no DC lift around text or badge cutouts).
    bool anyOpaque = false;
    [unroll] for (int ny = -1; ny <= 1 && !anyOpaque; ++ny)
    {
        [unroll] for (int nx = -1; nx <= 1 && !anyOpaque; ++nx)
        {
            int2 nc = clamp(int2(tid.xy) + int2(nx, ny), int2(0, 0), maxCoord);
            float na = unpack2(inRgba.Load2((uint(nc.y) * width + uint(nc.x)) * 8u + 4u).x).y;
            anyOpaque = na > 0.0;
        }
    }
    if (!anyOpaque)
    {
        alphaOut.Store4(pixelIdx * 16u, uint4(0u, 0u, 0u, 0u));
        return;
    }

    float4 sum0 = 0.0;
    float4 sum1 = 0.0;
    float4 sum2 = 0.0;
    float4 sum3 = 0.0;

    for (uint og = 0u; og < 3u; ++og)
    {
        uint4 b0 = weights.Load4(1243904u + og * 32u);
        uint4 b1 = weights.Load4(1243904u + og * 32u + 16u);
        float4 acc0 = float4(unpack2(b0.x), unpack2(b0.y));
        float4 acc1 = float4(unpack2(b0.z), unpack2(b0.w));
        float4 acc2 = float4(unpack2(b1.x), unpack2(b1.y));
        float4 acc3 = float4(unpack2(b1.z), unpack2(b1.w));

        uint ogBase = 1188608u + og * 18432u;

        for (uint ky = 0u; ky < 3u; ++ky)
        {
            for (uint kx = 0u; kx < 3u; ++kx)
            {
                uint kBase = ogBase + (ky * 3u + kx) * 2048u;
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

        sum0 += acc0;
        sum1 += acc1;
        sum2 += acc2;
        sum3 += acc3;
    }

    float4 r0 = sum0 * (1.0 / 3.0) + baseA;
    float4 r1 = sum1 * (1.0 / 3.0) + baseA;
    float4 r2 = sum2 * (1.0 / 3.0) + baseA;
    float4 r3 = sum3 * (1.0 / 3.0) + baseA;

    alphaOut.Store4(pixelIdx * 16u, uint4(packRow4(r0), packRow4(r1), packRow4(r2), packRow4(r3)));
}
