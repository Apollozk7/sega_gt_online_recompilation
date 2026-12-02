// SRVGGNetCompact Layer 0: Conv2D(3 -> 64, 3x3) + PReLU(64).
// channelMode == 0 processes RGB; channelMode == 1 processes (A, A, A) for
// neural alpha-mask reconstruction of rounded UI shapes and drop shadows.

ByteAddressBuffer inRgba : register(t0, space0);
ByteAddressBuffer weights : register(t1, space0);

RWByteAddressBuffer outFeat : register(u0, space1);

cbuffer InParams : register(b0, space2)
{
    uint width;
    uint height;
    uint channelMode; // 0 = RGB, 1 = AAA
    uint pad0;
};

groupshared float3 s_in[10][10];

uint pack2(float a, float b)
{
    return (f32tof16(a) & 0xffffu) | (f32tof16(b) << 16);
}

float2 unpack2(uint u)
{
    return float2(f16tof32(u & 0xffffu), f16tof32(u >> 16));
}

float3 loadPixel(int2 coord)
{
    int2 c = clamp(coord, int2(0, 0), int2(width - 1u, height - 1u));
    uint2 packed = inRgba.Load2((uint(c.y) * width + uint(c.x)) * 8u);
    float2 rg = unpack2(packed.x);
    float2 ba = unpack2(packed.y);
    return channelMode != 0u ? float3(ba.y, ba.y, ba.y) : float3(rg.x, rg.y, ba.x);
}

[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 ltid : SV_GroupThreadID, uint3 tid : SV_DispatchThreadID)
{
    int2 tileOrigin = int2(gid.xy) * 8 - int2(1, 1);
    uint lane = ltid.y * 8u + ltid.x;
    for (uint i = lane; i < 100u; i += 64u)
    {
        uint sy = i / 10u;
        uint sx = i - sy * 10u;
        s_in[sy][sx] = loadPixel(tileOrigin + int2(sx, sy));
    }
    GroupMemoryBarrierWithGroupSync();

    if (tid.x >= width || tid.y >= height) return;

    uint outBase = (tid.y * width + tid.x) * 128u;

    [unroll] for (uint og = 0u; og < 4u; ++og)
    {
        uint4 b0 = weights.Load4(4608u + og * 32u);
        uint4 b1 = weights.Load4(4608u + og * 32u + 16u);
        float4 acc0 = float4(unpack2(b0.x), unpack2(b0.y));
        float4 acc1 = float4(unpack2(b0.z), unpack2(b0.w));
        float4 acc2 = float4(unpack2(b1.x), unpack2(b1.y));
        float4 acc3 = float4(unpack2(b1.z), unpack2(b1.w));

        [unroll] for (uint ky = 0u; ky < 3u; ++ky)
        {
            [unroll] for (uint kx = 0u; kx < 3u; ++kx)
            {
                float3 px = s_in[ltid.y + ky][ltid.x + kx];
                uint kBase = (og * 9u + ky * 3u + kx) * 128u; // 4 in_c * 32 bytes

                [unroll] for (uint ic = 0u; ic < 3u; ++ic)
                {
                    float v = ic == 0u ? px.x : (ic == 1u ? px.y : px.z);
                    uint wOff = kBase + ic * 32u;
                    uint4 w0 = weights.Load4(wOff);
                    uint4 w1 = weights.Load4(wOff + 16u);
                    acc0 += float4(unpack2(w0.x), unpack2(w0.y)) * v;
                    acc1 += float4(unpack2(w0.z), unpack2(w0.w)) * v;
                    acc2 += float4(unpack2(w1.x), unpack2(w1.y)) * v;
                    acc3 += float4(unpack2(w1.z), unpack2(w1.w)) * v;
                }
            }
        }

        uint4 p0 = weights.Load4(4736u + og * 32u);
        uint4 p1 = weights.Load4(4736u + og * 32u + 16u);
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
