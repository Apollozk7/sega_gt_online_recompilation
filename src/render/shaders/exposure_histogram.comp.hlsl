#include "srgb.hlsli"
Texture2D<float4> source:register(t0,space0);
SamplerState sourceSampler:register(s0,space0);
RWByteAddressBuffer bins:register(u0,space1);
cbuffer Settings:register(b0,space2) { float4 dimensions; } // x=w, y=h, z=stride (2 or 4), w=extended_srgb
groupshared uint localBins[128];
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID,uint index:SV_GroupIndex)
{
    if (index < 128) localBins[index] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint stride = max(uint(dimensions.z), 2u);
    uint2 p = id.xy * stride;
    if (all(p < uint2(dimensions.xy)))
    {
        float3 c = max(source.Load(int3(p, 0)).rgb, 0);
        c = decodeSRGBFastHdr(dimensions.w != 0 ? c : saturate(c));
        float ev = log2(max(dot(c, float3(.2126, .7152, .0722)), 1e-5));
        uint bin = min(uint(saturate((ev + 16) * (1.0 / 32.0)) * 128), 127);
        InterlockedAdd(localBins[bin], 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (index < 128) bins.InterlockedAdd(index * 4u, localBins[index]);
}
