cbuffer Wheel : register(b0, space3) { float4 spinAndId; };

float4 main(float4 position : SV_Position, float2 plane : TEXCOORD0) : SV_Target0
{
    return float4(plane, spinAndId.xy);
}
