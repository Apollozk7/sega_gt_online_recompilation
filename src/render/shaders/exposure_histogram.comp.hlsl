Texture2D<float4> source:register(t0,space0);
SamplerState sourceSampler:register(s0,space0);
RWTexture2D<uint> bins:register(u0,space1);
cbuffer Settings:register(b0,space2) { float4 dimensions; }
groupshared uint localBins[128];
float3 decode(float3 c) { return lerp(c/12.92,pow(max((c+.055)/1.055,0),2.4),step(.04045,c)); }
[numthreads(16,16,1)] void main(uint3 id:SV_DispatchThreadID,uint index:SV_GroupIndex)
{
 if(index<128) localBins[index]=0;
 GroupMemoryBarrierWithGroupSync();
 uint2 p = id.xy * 2u;
 if(all(p < uint2(dimensions.xy))) {
  float3 c=max(source.Load(int3(p,0)).rgb,0); if(dimensions.z==0)c=decode(dimensions.w != 0 ? c : saturate(c));
  float ev=log2(max(dot(c,float3(.2126,.7152,.0722)),1e-5));
  uint bin=min(uint(saturate((ev+16)/32)*128),127); InterlockedAdd(localBins[bin],1);
 }
 GroupMemoryBarrierWithGroupSync();
 if(index<128) InterlockedAdd(bins[uint2(index,0)],localBins[index]);
}
