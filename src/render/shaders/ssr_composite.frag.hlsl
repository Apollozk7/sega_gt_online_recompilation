Texture2D<float4> scene : register(t0, space2);
Texture2D<float4> material : register(t1, space2);
Texture2D<float4> reflections : register(t2, space2);
Texture2D<float4> baseline : register(t3, space2);
Texture2D<float> hitConfidence : register(t4, space2);
SamplerState s0 : register(s0, space2);
SamplerState s1 : register(s1, space2);
SamplerState s2 : register(s2, space2);
SamplerState s3 : register(s3, space2);
SamplerState s4 : register(s4, space2);
#include "srgb.hlsli"
cbuffer Settings : register(b0, space3) { float4 dimensions; }
float3 decode(float3 x) { return decodeSRGBFastHdr(x); }
float3 encode(float3 x) { return encodeSRGBFastHdr(x); }
float4 main(float4 position : SV_Position,float2 uv : TEXCOORD0) : SV_Target0
{
    int2 p=int2(position.xy);
    float4 color=scene.SampleLevel(s0,uv,0);
    uint mw,mh;
    material.GetDimensions(mw,mh);
    bool upscaled=(mw!=uint(dimensions.x+0.5) || mh!=uint(dimensions.y+0.5));
    float4 m,reflSample,original;
    float confidence;
    if(!upscaled)
    {
        m=material.Load(int3(p,0));
        if(m.a>=.8 || max(m.r,max(m.g,m.b))==0) return color;
        reflSample=reflections.Load(int3(p,0));
        confidence=saturate(dimensions.z>1.5?reflSample.w:hitConfidence.Load(int3(p,0)));
        if(confidence==0) return color;
        original=baseline.Load(int3(p,0));
    }
    else
    {
        int2 mp=clamp(int2(uv*float2(mw,mh)),int2(0,0),int2(mw,mh)-1);
        m=material.Load(int3(mp,0));
        if(m.a>=.8 || max(m.r,max(m.g,m.b))==0) return color;
        float2 coord=uv*float2(mw,mh)-0.5;
        int2 base=int2(floor(coord));
        float2 f=frac(coord);
        float3 reflSum=0;
        float confSum=0,wSum=0;
        [unroll] for(int dy=0;dy<2;++dy)
        [unroll] for(int dx=0;dx<2;++dx)
        {
            int2 q=clamp(base+int2(dx,dy),int2(0,0),int2(mw,mh)-1);
            float4 qm=material.Load(int3(q,0));
            if(qm.a>=.8 || max(qm.r,max(qm.g,qm.b))==0) continue;
            float w=(dx!=0?f.x:1.0-f.x)*(dy!=0?f.y:1.0-f.y);
            float4 qr=reflections.Load(int3(q,0));
            float qc=saturate(dimensions.z>1.5?qr.w:hitConfidence.Load(int3(q,0)));
            reflSum+=qr.rgb*w;
            confSum+=qc*w;
            wSum+=w;
        }
        if(wSum<=1e-4) return color;
        reflSample=float4(reflSum/wSum,confSum/wSum);
        confidence=reflSample.w;
        if(confidence==0) return color;
        original=baseline.Load(int3(mp,0));
    }
    float3 linearColor=dimensions.z==1?color.rgb:decode(color.rgb);
    float3 refl=reflSample.rgb;
    if(dimensions.z>1.5) refl=min(refl,6.0);
    // Uniformly bound the baseline subtraction to linearColor so upscaled half-res edges or
    // post-pass darkening never clip individual channels to zero and distort reflection hue.
    float3 origRgb=max(original.rgb,0.0);
    float origMax=max(origRgb.r,max(origRgb.g,origRgb.b));
    if(origMax>1e-4)
    {
        float3 ratios=float3(
            origRgb.r>1e-4 ? linearColor.r/origRgb.r : 1.0,
            origRgb.g>1e-4 ? linearColor.g/origRgb.g : 1.0,
            origRgb.b>1e-4 ? linearColor.b/origRgb.b : 1.0);
        origRgb*=saturate(min(ratios.r,min(ratios.g,ratios.b)));
    }
    // Only a validated screen hit may replace the material's cubemap reflection.
    // Keep confidence separate from the denoiser's hit-distance alpha channel.
    linearColor=max(0,linearColor+confidence*(refl*m.rgb-origRgb));
    color.rgb=dimensions.z==1?linearColor:encode(dimensions.z>1.5?linearColor:saturate(linearColor));
    return color;
}
