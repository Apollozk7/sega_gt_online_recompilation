
// Reproject each history tap, validate depth/world normals, and accumulate with a
// true sample counter (encoded in bent-normal length [1, 2]) plus motion-aware clamping.
Texture2D<float4> current:register(t0,space2);
Texture2D<float4> history:register(t1,space2);
Texture2D<float4> velocity:register(t2,space2);
#ifdef XBOX_AO
Texture2D<float4> depth:register(t3,space2);
#define SURFACE_DEPTH(p) depth.Load(int3(p,0)).w
#else
Texture2D<float> depth:register(t3,space2);
#define SURFACE_DEPTH(p) depth.Load(int3(p,0))
#endif
Texture2D<float4> normals:register(t4,space2);
Texture2D<float4> oldSurface:register(t5,space2);
SamplerState sampler0:register(s0,space2); SamplerState sampler1:register(s1,space2);
SamplerState sampler2:register(s2,space2); SamplerState sampler3:register(s3,space2);
SamplerState sampler4:register(s4,space2); SamplerState sampler5:register(s5,space2);
cbuffer Settings:register(b0,space3)
{
    float4 projection,options,jitter,right,up,forward,oldRight,oldUp,oldForward,oldJitter;
}
float3 safeNormal(float3 n) { return n*rsqrt(max(dot(n,n),1e-12)); }
struct Output
{
    float4 visibility:SV_Target0;
#ifndef XBOX_AO
    float4 surface:SV_Target1;
#endif
};
Output main(float4 position:SV_Position,float2 uv:TEXCOORD0)
{
    int2 pixel=int2(position.xy),size=int2(round(1/options.xy));
    float4 now=current.Load(int3(pixel,0));
    Output output;
    output.visibility=now;
#ifdef XBOX_AO
    float4 centerGeom=depth.Load(int3(pixel,0));
    float d=centerGeom.w;
    if(options.z==0 || d>=.999999) return output;
    float zNow=projection.z/max(1-d,1e-7);
    if(zNow>185.0) return output;
    float3 n=safeNormal(centerGeom.xyz);
    float3 world=safeNormal(right.xyz*n.x+up.xyz*n.y+forward.xyz*n.z);
#else
    float d=SURFACE_DEPTH(pixel);
    float3 n=safeNormal(normals.Load(int3(pixel,0)).xyz);
    float3 world=safeNormal(right.xyz*n.x+up.xyz*n.y+forward.xyz*n.z);
    float zNow=projection.z/max(1-d,1e-7);
    output.surface=float4(zNow,world);
    if(options.z==0 || d>=.999999) return output;
#endif
#ifdef XBOX_AO
    uint vw, vh;
    velocity.GetDimensions(vw, vh);
    int2 velPixel = clamp(int2(position.xy * float2(vw, vh) * options.xy), int2(0, 0), int2(vw, vh) - 1);
    float4 motion=velocity.Load(int3(velPixel,0));
    motion.z /= projection.w; // Previous clip W to positive eye-space Z.
    if (motion.w == 0 && jitter.z > 0.5)
    {
        motion = float4(0, 0, zNow, 1);
    }
#else
    float4 motion=velocity.Load(int3(pixel,0));
#endif
    float2 oldUV=uv-motion.xy+(oldJitter.xy-jitter.xy)*float2(.5,-.5);
    if(motion.w==0 || any(oldUV<0) || any(oldUV>1)) return output;
    float2 coord=oldUV/options.xy-.5;
    int2 base=int2(floor(coord)); float2 f=frac(coord);
    float oldAo=0, oldCount=0, total=0;
    float3 oldBentSum=0;
    float zTol=max(.08,motion.z*.045);
    [unroll] for(int y=0;y<2;++y) [unroll] for(int x=0;x<2;++x)
    {
        int2 q=base+int2(x,y);
        if(any(q<0)||any(q>=size)) continue;
        float4 surface=oldSurface.Load(int3(q,0));
#ifdef XBOX_AO
        if(surface.w>=.999999) continue;
        float oldZ=projection.z/max(1-surface.w,1e-7);
        if(abs(oldZ-motion.z)>zTol) continue;
        float3 oldWorld=safeNormal(oldRight.xyz*surface.x+oldUp.xyz*surface.y+oldForward.xyz*surface.z);
        if(dot(oldWorld,world)<.84) continue;
#else
        if(abs(surface.x-motion.z)>zTol||dot(surface.yzw,world)<.84) continue;
#endif
        float weight=(x?f.x:1-f.x)*(y?f.y:1-f.y);
        float4 tap=history.Load(int3(q,0));
        float tapLen=length(tap.yzw);
        float tapCount=clamp((tapLen-1.0)*128.0+1.0,1.0,256.0);
        float3 tapBent=tapLen>1e-4?(tap.yzw/tapLen):n;
        oldAo+=tap.x*weight;
        oldBentSum+=tapBent*weight;
        oldCount+=tapCount*weight;
        total+=weight;
    }
    if(total<.001) return output;
    oldAo/=total;
    oldCount/=total;
    float3 bentW=oldRight.xyz*oldBentSum.x+oldUp.xyz*oldBentSum.y+oldForward.xyz*oldBentSum.z;
    float3 oldBent=safeNormal(float3(dot(bentW,right.xyz),dot(bentW,up.xyz),dot(bentW,forward.xyz)));
    float m1=now.x,m2=now.x*now.x,cnt=1;
    float curZTol=max(.08,zNow*.045);
    static const int2 kCross[4]={int2(-1,0),int2(1,0),int2(0,-1),int2(0,1)};
    [unroll] for(int ci=0;ci<4;++ci)
    {
        int2 q=clamp(pixel+kCross[ci],0,size-1);
#ifdef XBOX_AO
        float4 gq=depth.Load(int3(q,0));
        if(gq.w>=.999999) continue;
        float z=projection.z/max(1-gq.w,1e-7);
        if(abs(z-zNow)>curZTol) continue;
        float3 tapNormal=safeNormal(gq.xyz);
#else
        float z=projection.z/max(1-SURFACE_DEPTH(q),1e-7);
        if(abs(z-zNow)>curZTol) continue;
        float3 tapNormal=safeNormal(normals.Load(int3(q,0)).xyz);
#endif
        if(dot(n,tapNormal)<.84) continue;
        float tap=current.Load(int3(q,0)).x;
        m1+=tap; m2+=tap*tap; cnt+=1;
    }
    float mean=cnt>0?m1/cnt:now.x;
    float sigma=cnt>1?sqrt(max(m2/cnt-mean*mean,0)):0;
    float motionPx=length(motion.xy/options.xy);
    // Gentle motion ramp so slow garage/showroom orbits keep deep temporal history
    // while fast race motion stays responsive to moving occluders.
    float motionFactor=smoothstep(0.5,24.0,motionPx);
    float staticPad=max(4.0*sigma,0.35);
    float movingPad=max(3.0*sigma,0.18);
    float pad=lerp(staticPad,movingPad,motionFactor);
    float lo=saturate(mean-pad),hi=saturate(mean+pad);
    float clampedAo=clamp(oldAo,lo,hi);
    // Softly pull history toward the current variance band instead of hard-snapping or
    // cliff-resetting oldCount on a single stochastic outlier frame.
    float excess=abs(clampedAo-oldAo);
    float pull=smoothstep(0.02,0.25,excess);
    float effectiveOldAo=lerp(oldAo,clampedAo,lerp(0.15,0.45,motionFactor)*pull);
    oldCount=lerp(oldCount,min(oldCount,lerp(64.0,24.0,motionFactor)),pull*0.5);
    float maxCount=lerp(256.0,48.0,motionFactor);
    float newCount=min(oldCount+1.0,maxCount);
    float blend=1.0-1.0/newCount;
    output.visibility.x=lerp(now.x,effectiveOldAo,blend);
    float3 nowBent=dot(now.yzw,now.yzw)>1e-4?normalize(now.yzw):n;
    float3 bent=safeNormal(lerp(nowBent,oldBent,blend));
    bent=dot(bent,n)>0?bent:n;
    output.visibility.yzw=bent*(1.0+(newCount-1.0)/128.0);
    return output;
}
