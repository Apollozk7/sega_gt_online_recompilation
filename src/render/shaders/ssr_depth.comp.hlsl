#include "ssr_common.hlsli"

Texture2D<float> sourceDepth : register(t0, space0);
SamplerState pointSampler : register(s0, space0);

RWTexture2D<float> outMip0    : register(u0, space1);
RWTexture2D<float> outMip1    : register(u1, space1);
RWTexture2D<float> outMip2    : register(u2, space1);
RWTexture2D<float> outMip3    : register(u3, space1);
RWTexture2D<float> outMip4    : register(u4, space1);
RWTexture2D<float> outScratch : register(u5, space1);

groupshared float gs_z[16][16];

// Fold any odd-dimension right/bottom remainder strips from sourceDepth into z so the
// multi-mip LDS pyramid stays 100% conservative for every odd or even resolution.
float foldEdgeTail(float z, uint2 q, uint2 dstSize, uint2 srcSize, uint scale)
{
    const bool rightEdge  = (q.x + 1u == dstSize.x);
    const bool bottomEdge = (q.y + 1u == dstSize.y);
    if (!rightEdge && !bottomEdge)
    {
        return z;
    }

    const uint xStart = q.x * scale;
    const uint yStart = q.y * scale;
    const uint xBase  = xStart + scale;
    const uint yBase  = yStart + scale;
    const uint xEnd   = rightEdge  ? srcSize.x : min(xBase, srcSize.x);
    const uint yEnd   = bottomEdge ? srcSize.y : min(yBase, srcSize.y);

    if (rightEdge && xEnd > xBase)
    {
        for (uint y = yStart; y < yEnd; ++y)
        {
            for (uint x = xBase; x < xEnd; ++x)
            {
                z = min(z, sourceDepth.Load(int3(x, y, 0)));
            }
        }
    }
    if (bottomEdge && yEnd > yBase)
    {
        const uint xLimit = min(xBase, srcSize.x);
        for (uint y = yBase; y < yEnd; ++y)
        {
            for (uint x = xStart; x < xLimit; ++x)
            {
                z = min(z, sourceDepth.Load(int3(x, y, 0)));
            }
        }
    }
    return z;
}

[numthreads(16, 16, 1)]
void main(uint3 dispatchId : SV_DispatchThreadID, uint3 groupThreadId : SV_GroupThreadID, uint3 groupId : SV_GroupID)
{
    // g_source_mip == 0: seed pass (outMip0 = 1:1 copy of sourceDepth, outMip1..4 = 1/2..1/16)
    // g_source_mip == 1: continue pass (outMip0 = 1/2 of sourceDepth, outMip1..4 = 1/4..1/32)
    // g_max_mip: number of output mips to write in this pass [1..5]
    // g_frame_index: non-zero to mirror the final written mip into outScratch for the next pass
    const uint2 srcSize = g_buffer_dimensions;
    const uint  mips    = g_max_mip;
    const bool  seed    = (g_source_mip == 0u);
    const uint  lx      = groupThreadId.x;
    const uint  ly      = groupThreadId.y;
    const uint2 p0      = dispatchId.xy;

    const uint2 dst0 = seed ? srcSize : max(srcSize >> 1u, uint2(1u, 1u));
    const uint  s0   = seed ? 1u : 2u;

    float z = 1.0f;
    if (p0.x < dst0.x && p0.y < dst0.y)
    {
        if (seed)
        {
            z = sourceDepth.Load(int3(p0, 0));
        }
        else
        {
            const uint2 b = p0 * 2u;
            const uint2 m = srcSize - 1u;
            z = min(
                min(sourceDepth.Load(int3(min(b + uint2(0u, 0u), m), 0)),
                    sourceDepth.Load(int3(min(b + uint2(1u, 0u), m), 0))),
                min(sourceDepth.Load(int3(min(b + uint2(0u, 1u), m), 0)),
                    sourceDepth.Load(int3(min(b + uint2(1u, 1u), m), 0))));
            z = foldEdgeTail(z, p0, dst0, srcSize, 2u);
        }
        outMip0[p0] = z;
        if (mips == 1u && g_frame_index != 0u)
        {
            outScratch[p0] = z;
        }
    }
    if (mips <= 1u)
    {
        return;
    }

    gs_z[ly][lx] = z;
    GroupMemoryBarrierWithGroupSync();

    // Mip +1 (8x8 active threads)
    if (lx < 8u && ly < 8u)
    {
        const uint2 dst1 = max(dst0 >> 1u, uint2(1u, 1u));
        const uint2 q1   = groupId.xy * 8u + uint2(lx, ly);
        float z1 = min(
            min(gs_z[ly * 2u][lx * 2u],      gs_z[ly * 2u][lx * 2u + 1u]),
            min(gs_z[ly * 2u + 1u][lx * 2u], gs_z[ly * 2u + 1u][lx * 2u + 1u]));
        if (q1.x < dst1.x && q1.y < dst1.y)
        {
            z1 = foldEdgeTail(z1, q1, dst1, srcSize, s0 * 2u);
            outMip1[q1] = z1;
            if (mips == 2u && g_frame_index != 0u)
            {
                outScratch[q1] = z1;
            }
        }
        gs_z[ly][lx] = z1;
    }
    if (mips <= 2u)
    {
        return;
    }
    GroupMemoryBarrierWithGroupSync();

    // Mip +2 (4x4 active threads)
    if (lx < 4u && ly < 4u)
    {
        const uint2 dst2 = max(dst0 >> 2u, uint2(1u, 1u));
        const uint2 q2   = groupId.xy * 4u + uint2(lx, ly);
        float z2 = min(
            min(gs_z[ly * 2u][lx * 2u],      gs_z[ly * 2u][lx * 2u + 1u]),
            min(gs_z[ly * 2u + 1u][lx * 2u], gs_z[ly * 2u + 1u][lx * 2u + 1u]));
        if (q2.x < dst2.x && q2.y < dst2.y)
        {
            z2 = foldEdgeTail(z2, q2, dst2, srcSize, s0 * 4u);
            outMip2[q2] = z2;
            if (mips == 3u && g_frame_index != 0u)
            {
                outScratch[q2] = z2;
            }
        }
        gs_z[ly][lx] = z2;
    }
    if (mips <= 3u)
    {
        return;
    }
    GroupMemoryBarrierWithGroupSync();

    // Mip +3 (2x2 active threads)
    if (lx < 2u && ly < 2u)
    {
        const uint2 dst3 = max(dst0 >> 3u, uint2(1u, 1u));
        const uint2 q3   = groupId.xy * 2u + uint2(lx, ly);
        float z3 = min(
            min(gs_z[ly * 2u][lx * 2u],      gs_z[ly * 2u][lx * 2u + 1u]),
            min(gs_z[ly * 2u + 1u][lx * 2u], gs_z[ly * 2u + 1u][lx * 2u + 1u]));
        if (q3.x < dst3.x && q3.y < dst3.y)
        {
            z3 = foldEdgeTail(z3, q3, dst3, srcSize, s0 * 8u);
            outMip3[q3] = z3;
            if (mips == 4u && g_frame_index != 0u)
            {
                outScratch[q3] = z3;
            }
        }
        gs_z[ly][lx] = z3;
    }
    if (mips <= 4u)
    {
        return;
    }
    GroupMemoryBarrierWithGroupSync();

    // Mip +4 (1x1 active thread)
    if (lx == 0u && ly == 0u)
    {
        const uint2 dst4 = max(dst0 >> 4u, uint2(1u, 1u));
        const uint2 q4   = groupId.xy;
        if (q4.x < dst4.x && q4.y < dst4.y)
        {
            float z4 = min(min(gs_z[0][0], gs_z[0][1]), min(gs_z[1][0], gs_z[1][1]));
            z4 = foldEdgeTail(z4, q4, dst4, srcSize, s0 * 16u);
            outMip4[q4] = z4;
            if (g_frame_index != 0u)
            {
                outScratch[q4] = z4;
            }
        }
    }
}
