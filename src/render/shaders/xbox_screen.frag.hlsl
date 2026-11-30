#include "xbox_gaussian.hlsli"
Texture2D<float4> source : register(t0, space2);
SamplerState clampSampler : register(s0, space2);
cbuffer Fragment : register(b0, space3)
{
    float4 settings; // inverse rendered texture dimensions, constant alpha, specular enable
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0, float3 specular : TEXCOORD1) : SV_Target0
{
    // The title selects the NV2A 3x3 Gaussian convolution for its PAL display copy.
    float3 rgb = xboxGaussian(source, clampSampler, uv, settings.xy).rgb;
    return float4(max(rgb + specular * settings.w, 0), settings.z);
}
