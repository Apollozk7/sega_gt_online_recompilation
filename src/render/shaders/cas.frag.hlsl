Texture2D<float4> scene : register(t0, space2);
SamplerState sceneSampler : register(s0, space2);
cbuffer Settings : register(b0, space3) { float4 settings; }
#define A_GPU
#define A_HLSL
// The vendored helper uses select(value_if_false, value_if_true, condition).
// Keep its vector selection compatible with glslang's HLSL frontend.
uint CasSelect(uint a, uint b, bool condition) { return condition ? b : a; }
uint2 CasSelect(uint2 a, uint2 b, bool2 condition)
{ return uint2(condition.x ? b.x : a.x, condition.y ? b.y : a.y); }
uint3 CasSelect(uint3 a, uint3 b, bool3 condition)
{ return uint3(condition.x ? b.x : a.x, condition.y ? b.y : a.y, condition.z ? b.z : a.z); }
uint4 CasSelect(uint4 a, uint4 b, bool4 condition)
{ return uint4(condition.x ? b.x : a.x, condition.y ? b.y : a.y,
               condition.z ? b.z : a.z, condition.w ? b.w : a.w); }
#define select CasSelect
#include "../../../third_party/fidelityfx/ffx_a.h"
#undef select
AF3 CasLoad(ASU2 p)
{
    int2 q = clamp(int2(p), 0, int2(settings.xy) - 1);
    float3 color = scene.Load(int3(q, 0)).rgb;
    if (settings.z == 0) color = lerp(color/12.92, pow(max((color+.055)/1.055,0),2.4), step(.04045,color));
    return saturate(color / settings.w);
}
void CasInput(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "../../../third_party/fidelityfx/ffx_cas.h"
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    AU4 c0, c1;
    CasSetup(c0, c1, .3, settings.x, settings.y, settings.x, settings.y);
    AF3 color;
    CasFilter(color.r, color.g, color.b, AU2(position.xy), c0, c1, true);
    color *= settings.w;
    if (settings.z == 0) color = lerp(color*12.92,1.055*pow(max(color,0),1/2.4)-.055,step(.0031308,color));
    return float4(color, scene.Load(int3(int2(position.xy), 0)).a);
}
