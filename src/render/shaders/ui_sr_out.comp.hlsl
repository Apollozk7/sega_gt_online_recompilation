// SRVGGNetCompact Output Layer: Conv2D(64 -> 48, 3x3) + PixelShuffle(4x) + RGB residual,
// paired with zero-extra-pass clamped Catmull-Rom 4x alpha reconstruction directly from
// inRgba (eliminating the second 18-layer Alpha CNN pass and alpha_buffer_ completely).

ByteAddressBuffer inFeat : register(t0, space0);
ByteAddressBuffer weights : register(t1, space0);
ByteAddressBuffer inRgba : register(t2, space0);

RWTexture2D<float4> dstTex : register(u0, space1);

cbuffer OutParams : register(b0, space2)
{
    uint padWidth;
    uint padHeight;
    uint outOffX;   // tile interior offset inside padded tile buffer
    uint outOffY;
    uint tileW;     // valid output source pixels in this tile
    uint tileH;
    uint dstX0;     // tile origin in full source texture coordinates
    uint dstY0;
    uint hasAlpha;
    uint pad0;
    uint pad1;
    uint pad2;
};

groupshared uint s_tile[10][10][32];

float2 unpack2(uint u)
{
    return float2(f16tof32(u & 0xffffu), f16tof32(u >> 16));
}

float loadAlpha(int2 coord)
{
    int2 c = clamp(coord, int2(0, 0), int2(padWidth - 1u, padHeight - 1u));
    uint packedBA = inRgba.Load((uint(c.y) * padWidth + uint(c.x)) * 8u + 4u);
    return unpack2(packedBA).y;
}

float4 catmullRomWeights(float t)
{
    float t2 = t * t;
    float t3 = t2 * t;
    return float4(
        -0.5 * t + t2 - 0.5 * t3,
         1.0 - 2.5 * t2 + 1.5 * t3,
         0.5 * t + 2.0 * t2 - 1.5 * t3,
        -0.5 * t2 + 0.5 * t3);
}

// Clamped bicubic 4x alpha reconstruction: preserves crisp rounded badges/gauges
// and smooth drop shadows with zero ringing and exact 0.0/1.0 preservation.
void reconstructAlpha4x(int2 srcPos, out float4 aRow[4])
{
    float a[4][4];
    float minA = 1.0;
    float maxA = 0.0;
    [unroll] for (int gy = 0; gy < 4; ++gy)
    {
        [unroll] for (int gx = 0; gx < 4; ++gx)
        {
            float v = loadAlpha(srcPos + int2(gx - 1, gy - 1));
            a[gy][gx] = v;
            minA = min(minA, v);
            maxA = max(maxA, v);
        }
    }

    if (maxA <= 0.001)
    {
        aRow[0] = 0.0; aRow[1] = 0.0; aRow[2] = 0.0; aRow[3] = 0.0;
        return;
    }
    if (minA >= 0.999)
    {
        aRow[0] = 1.0; aRow[1] = 1.0; aRow[2] = 1.0; aRow[3] = 1.0;
        return;
    }

    // Sub-texel centers for 4x magnification: -0.375, -0.125, +0.125, +0.375
    // Relative to (0,0) = center of srcPos, shift into [0, 1] Catmull-Rom interval cleanly.
    static const float kSub[4] = { -0.375, -0.125, 0.125, 0.375 };
    [unroll] for (int dy = 0; dy < 4; ++dy)
    {
        float fy = kSub[dy];
        int yBase = fy < 0.0 ? 0 : 1;
        float ty = fy < 0.0 ? (fy + 1.0) : fy;
        float4 wy = catmullRomWeights(ty);

        float rowVals[4];
        [unroll] for (int dx = 0; dx < 4; ++dx)
        {
            float fx = kSub[dx];
            int xBase = fx < 0.0 ? 0 : 1;
            float tx = fx < 0.0 ? (fx + 1.0) : fx;
            float4 wx = catmullRomWeights(tx);

            float sum = 0.0;
            float localMin = 1.0;
            float localMax = 0.0;
            [unroll] for (int iy = 0; iy < 4; ++iy)
            {
                int sy = clamp(yBase + iy - 1, 0, 3);
                float r = 0.0;
                [unroll] for (int ix = 0; ix < 4; ++ix)
                {
                    int sx = clamp(xBase + ix - 1, 0, 3);
                    float av = a[sy][sx];
                    r += av * wx[ix];
                    if ((iy == 1 || iy == 2) && (ix == 1 || ix == 2))
                    {
                        localMin = min(localMin, av);
                        localMax = max(localMax, av);
                    }
                }
                sum += r * wy[iy];
            }
            // Clamp to the 2x2 neighborhood bounds so bicubic never introduces halos or DC lift.
            float clamped = clamp(sum, localMin, localMax);
            // Gentle edge-aware contrast boost on sharp cutout masks (high local contrast),
            // leaving soft alpha gradients untouched.
            float contrast = localMax - localMin;
            if (contrast > 0.65)
            {
                float sharp = smoothstep(0.18, 0.82, clamped);
                clamped = lerp(clamped, sharp, saturate((contrast - 0.65) * 2.0) * 0.45);
            }
            rowVals[dx] = saturate(clamped);
        }
        aRow[dy] = float4(rowVals[0], rowVals[1], rowVals[2], rowVals[3]);
    }
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 ltid : SV_GroupThreadID, uint3 tid : SV_DispatchThreadID)
{
    int2 tileOrigin = int2(outOffX, outOffY) + int2(gid.xy) * 8 - int2(1, 1);
    int2 maxCoord = int2(padWidth - 1u, padHeight - 1u);
    uint lane = ltid.y * 8u + ltid.x;

    for (uint i = lane; i < 100u; i += 64u)
    {
        uint sy = i / 10u;
        uint sx = i - sy * 10u;
        int2 c = clamp(tileOrigin + int2(sx, sy), int2(0, 0), maxCoord);
        uint srcOff = (uint(c.y) * padWidth + uint(c.x)) * 128u;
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

    if (tid.x >= tileW || tid.y >= tileH) return;

    int2 padPos = int2(outOffX + tid.x, outOffY + tid.y);
    uint pixelIdx = uint(padPos.y) * padWidth + uint(padPos.x);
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

    float4 aRow[4];
    if (hasAlpha != 0u)
    {
        reconstructAlpha4x(padPos, aRow);
    }
    else
    {
        aRow[0] = 1.0; aRow[1] = 1.0; aRow[2] = 1.0; aRow[3] = 1.0;
    }

    uint2 dstBase = uint2(dstX0 + tid.x, dstY0 + tid.y) * 4u;
    [unroll] for (uint dy = 0u; dy < 4u; ++dy)
    {
        dstTex[dstBase + uint2(0u, dy)] = float4(rRow[dy].x, gRow[dy].x, bRow[dy].x, aRow[dy].x);
        dstTex[dstBase + uint2(1u, dy)] = float4(rRow[dy].y, gRow[dy].y, bRow[dy].y, aRow[dy].y);
        dstTex[dstBase + uint2(2u, dy)] = float4(rRow[dy].z, gRow[dy].z, bRow[dy].z, aRow[dy].z);
        dstTex[dstBase + uint2(3u, dy)] = float4(rRow[dy].w, gRow[dy].w, bRow[dy].w, aRow[dy].w);
    }
}
