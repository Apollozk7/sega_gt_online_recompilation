// Preserve the full physical sample count before converting to guest resolution.
uint2 addCounts(uint2 a, uint2 b)
{
    uint low = a.x + b.x;
    return uint2(low, a.y + b.y + uint(low < a.x));
}

groupshared uint2 lanes[64];
RWByteAddressBuffer totals : register(u0, space1);

void storeGroupTotal(uint lane, uint index, uint2 count)
{
    lanes[lane] = count;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 32; stride != 0; stride >>= 1)
    {
        if (lane < stride) lanes[lane] = addCounts(lanes[lane], lanes[lane + stride]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0) totals.Store2(index * 8u, lanes[0]);
}
