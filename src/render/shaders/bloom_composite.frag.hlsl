Texture2D<float4> scene : register(t0, space2);
Texture2D<float4> bloom : register(t1, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState bloomSampler : register(s1, space2);
cbuffer Settings : register(b0, space3) { float4 settings; }
float3 decode(float3 x) { x = max(x, 0); return lerp(x/12.92, pow((x+.055)/1.055,2.4), step(.04045,x)); }
float3 encode(float3 x) { return lerp(x*12.92,1.055*pow(max(x,0),1/2.4)-.055,step(.0031308,x)); }
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 color = scene.Load(int3(int2(position.xy), 0));
    float3 linearColor = settings.w != 0 ? color.rgb : decode(color.rgb);
    linearColor += bloom.SampleLevel(bloomSampler, uv, 0).rgb * .12;
    color.rgb = settings.w != 0 ? linearColor : encode(settings.z != 0 ? linearColor : saturate(linearColor));
    return color;
}
