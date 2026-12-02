#include "xbox_visibility_sum.hlsli"
ByteAddressBuffer groups : register(t0, space0);

[numthreads(64, 1, 1)]
void main(uint lane : SV_GroupIndex)
{
    storeGroupTotal(lane, 0, groups.Load2(lane * 8u));
}
