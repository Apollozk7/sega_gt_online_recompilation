
Texture2D<float4> scene:register(t0,space2);
Texture2D<float> exposure:register(t1,space2);
SamplerState sceneSampler:register(s0,space2);
SamplerState exposureSampler:register(s1,space2);
cbuffer Settings:register(b0,space3) { float4 settings; }
float3 decode(float3 c)
{
    return float3(c.r<=.04045?c.r/12.92:pow((c.r+.055)/1.055,2.4),c.g<=.04045?c.g/12.92:pow((c.g+.055)/1.055,2.4),c.b<=.04045?c.b/12.92:pow((c.b+.055)/1.055,2.4));
}
float3 encode(float3 c)
{
    c=max(c,0);
    return float3(c.r<=.0031308?c.r*12.92:1.055*pow(c.r,1/2.4)-.055,c.g<=.0031308?c.g*12.92:1.055*pow(c.g,1/2.4)-.055,c.b<=.0031308?c.b*12.92:1.055*pow(c.b,1/2.4)-.055);
}
float4 main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target0
{
    float4 color=scene.Load(int3(int2(position.xy),0));
    float3 radiance=settings.x!=0?color.rgb:decode(settings.w != 0 ? max(color.rgb,0) : saturate(color.rgb));
    radiance*=exposure.Load(int3(0,0,0));
    color.rgb=settings.x!=0?radiance:encode(settings.w != 0 ? radiance : saturate(radiance));
    return color;
}
