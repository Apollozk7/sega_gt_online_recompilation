#include "ssr_common.hlsli"
Texture2D<float> sourceDepth : register(t0, space0);
SamplerState pointSampler : register(s0, space0);
RWTexture2D<float> destination : register(u0, space1);
[numthreads(8,8,1)]
void main(uint2 p : SV_DispatchThreadID)
{
    uint w,h; destination.GetDimensions(w,h);
    if (any(p >= uint2(w,h))) return;
    uint sw,sh,levels; sourceDepth.GetDimensions(g_source_mip,sw,sh,levels);
    uint2 first = p * uint2(sw,sh) / uint2(w,h);
    uint2 last = (p+1)*uint2(sw,sh)/uint2(w,h);
    float z = 1;
    for(uint y=first.y;y<last.y;++y)
        for(uint x=first.x;x<last.x;++x) z=min(z,sourceDepth.Load(int3(x,y,g_source_mip)));
    destination[p] = z;
}
