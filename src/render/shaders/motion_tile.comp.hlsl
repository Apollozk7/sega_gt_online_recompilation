Texture2D<float4> velocity : register(t0, space0);
SamplerState velocitySampler : register(s0, space0);
RWTexture2D<float2> outTiles : register(u0, space1);

cbuffer Settings : register(b0, space2)
{
    float4 dimensions; // input width/height, output width/height
    float4 exposure;   // half-exposure/frame interval, max input radius, near, linear HDR flag
    float4 jitterUV;
    float4 xboxProjection;
};

float2 halfMotion(float4 motion)
{
    if (motion.w == 0 || motion.w >= 31.5 || !all(isfinite(motion.xy)))
        return 0;
    float2 pixels = motion.xy * dimensions.xy * exposure.x;
    return pixels * min(1.0, exposure.y / max(length(pixels), 0.0001));
}

groupshared float2 s_best[64];
groupshared float s_bestSq[64];

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
    int2 dims = int2(dimensions.xy + 0.5);
    int2 base = int2(group.xy) * 16 + int2(local.xy) * 2;
    float2 best = 0;
    float bestSq = 0;
    [unroll] for (int dy = 0; dy < 2; ++dy)
    {
        [unroll] for (int dx = 0; dx < 2; ++dx)
        {
            int2 px = base + int2(dx, dy);
            if (all(px < dims))
            {
                float2 v = halfMotion(velocity.Load(int3(px, 0)));
                float sq = dot(v, v);
                if (sq > bestSq)
                {
                    best = v;
                    bestSq = sq;
                }
            }
        }
    }
    s_best[lane] = best;
    s_bestSq[lane] = bestSq;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint stride = 32; stride > 0; stride >>= 1)
    {
        if (lane < stride && s_bestSq[lane + stride] > s_bestSq[lane])
        {
            s_best[lane] = s_best[lane + stride];
            s_bestSq[lane] = s_bestSq[lane + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (lane == 0)
    {
        uint tw, th;
        outTiles.GetDimensions(tw, th);
        if (group.x < tw && group.y < th)
            outTiles[group.xy] = s_best[0];
    }
}
