// SRVGGNetCompact Output Layer (RGB pass): Conv2D(64 -> 48, 3x3) + PixelShuffle(4x)
// + nearest RGB residual, combining with the neural 4x alpha buffer (or 1.0 if
// opaque) and writing directly into the 4x RGBA8 output GPU texture.

ByteAddressBuffer inFeat : register(t0, space0);
ByteAddressBuffer weights : register(t1, space0);
ByteAddressBuffer inRgba : register(t2, space0);
ByteAddressBuffer alphaIn : register(t3, space0);

RWTexture2D<float4> dstTex : register(u0, space1);

cbuffer OutParams : register(b0, space2)
{
    uint width;
    uint height;
    uint hasAlpha;
    uint pad0;
};

groupshared uint s_tile[10][10][32];

float2 unpack2(uint u)
{
    return float2(f16tof32(u & 0xffffu), f16tof32(u >> 16));
}

float4 unpackRow4(uint u)
{
    return float4(u & 255u, (u >> 8) & 255u, (u >> 16) & 255u, (u >> 24) & 255u) * (1.0 / 255.0);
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
    float2 baseRG = unpack2(packedBase.x);
    float baseB = unpack2(packedBase.y).x;
    float3 baseRGB = float3(baseRG.x, baseRG.y, baseB);

    float4 rRow[4];
    float4 gRow[4];
    float4 bRow[4];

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

        float baseC = og == 0u ? baseRGB.r : (og == 1u ? baseRGB.g : baseRGB.b);
        if (og == 0u)
        {
            rRow[0] = saturate(acc0 + baseC);
            rRow[1] = saturate(acc1 + baseC);
            rRow[2] = saturate(acc2 + baseC);
            rRow[3] = saturate(acc3 + baseC);
        }
        else if (og == 1u)
        {
            gRow[0] = saturate(acc0 + baseC);
            gRow[1] = saturate(acc1 + baseC);
            gRow[2] = saturate(acc2 + baseC);
            gRow[3] = saturate(acc3 + baseC);
        }
        else
        {
            bRow[0] = saturate(acc0 + baseC);
            bRow[1] = saturate(acc1 + baseC);
            bRow[2] = saturate(acc2 + baseC);
            bRow[3] = saturate(acc3 + baseC);
        }
    }

    uint4 packedA = hasAlpha != 0u ? alphaIn.Load4(pixelIdx * 16u) : uint4(0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu);
    float4 aRow[4];
    aRow[0] = unpackRow4(packedA.x);
    aRow[1] = unpackRow4(packedA.y);
    aRow[2] = unpackRow4(packedA.z);
    aRow[3] = unpackRow4(packedA.w);

    uint2 dstBase = tid.xy * 4u;
    [unroll] for (uint dy = 0u; dy < 4u; ++dy)
    {
        dstTex[dstBase + uint2(0u, dy)] = float4(rRow[dy].x, gRow[dy].x, bRow[dy].x, aRow[dy].x);
        dstTex[dstBase + uint2(1u, dy)] = float4(rRow[dy].y, gRow[dy].y, bRow[dy].y, aRow[dy].y);
        dstTex[dstBase + uint2(2u, dy)] = float4(rRow[dy].z, gRow[dy].z, bRow[dy].z, aRow[dy].z);
        dstTex[dstBase + uint2(3u, dy)] = float4(rRow[dy].w, gRow[dy].w, bRow[dy].w, aRow[dy].w);
    }
}
