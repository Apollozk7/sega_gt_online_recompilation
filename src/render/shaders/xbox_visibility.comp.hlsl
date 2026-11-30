#include "xbox_visibility_sum.hlsli"
Texture2D<float> coverage : register(t0, space0);
SamplerState coverageSampler : register(s0, space0);
cbuffer Size : register(b0, space2) { uint4 bounds; }

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 count = 0;
    for (uint y = thread.y; y < bounds.w; y += 64)
        for (uint x = thread.x; x < bounds.z; x += 64)
            count = addCounts(count, uint2(uint(coverage.Load(int3(bounds.xy + uint2(x,y), 0))), 0));
    storeGroupTotal(lane, group.y * 8 + group.x, count);
}
