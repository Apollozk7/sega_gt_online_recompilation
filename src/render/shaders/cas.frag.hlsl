#include "srgb.hlsli"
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
static float gInvWhite;
static int2 gMaxCoord;
static int2 gCenterCoord;
static float gCenterAlpha;
AF3 CasLoad(ASU2 p)
{
    int2 q = clamp(int2(p), 0, gMaxCoord);
    float4 sampleVal = scene.Load(int3(q, 0));
    if (all(q == gCenterCoord)) gCenterAlpha = sampleVal.a;
    float3 color = sampleVal.rgb;
    if (settings.z == 0) color = decodeSRGBFast(color);
    return saturate(color * gInvWhite);
}
void CasInput(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "../../../third_party/fidelityfx/ffx_cas.h"
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    gInvWhite = 1.0 / settings.w;
    gMaxCoord = int2(settings.xy) - 1;
    gCenterCoord = clamp(int2(position.xy), 0, gMaxCoord);
    gCenterAlpha = 1.0;
    AU4 c0, c1;
    CasSetup(c0, c1, .3, settings.x, settings.y, settings.x, settings.y);
    AF3 color;
    CasFilter(color.r, color.g, color.b, AU2(position.xy), c0, c1, true);
    color *= settings.w;
    if (settings.z == 0) color = encodeSRGBFast(color);
    return float4(color, gCenterAlpha);
}
