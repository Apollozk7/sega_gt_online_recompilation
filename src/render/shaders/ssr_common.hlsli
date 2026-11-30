// Use full precision in the adapters on both backends.
#define min16float float
#define min16float2 float2
#define min16float3 float3
#define min16float4 float4
// SDL adapters for AMD FidelityFX SSSR and the reflection denoiser.
cbuffer SsrConstants : register(b0, space2)
{
    uint2 g_buffer_dimensions; float2 g_inv_buffer_dimensions;
    float4 g_projection; // focal x/y, near, HDR
    float4 g_eye, g_right, g_up, g_forward;
    float4 g_previous_eye, g_previous_right, g_previous_up, g_previous_forward;
    float4 g_previous_projection;
    float4 g_jitter_uv; // current and previous top-left UV jitter
    uint g_frame_index, g_max_mip, g_history_valid, g_source_mip;
    float4 g_temporal_controls;
};
static const float g_temporal_stability_factor = .96;
static const float g_roughness_sigma_min = .01;
static const float g_roughness_sigma_max = .02;
static const float g_depth_sigma = .02;
float3 ViewPosition(float3 p)
{
    float z = g_projection.z / max(1 - p.z, 1e-7);
    float2 ndc = (p.xy - g_jitter_uv.xy) * float2(2, -2) + float2(-1, 1);
    return float3(ndc / g_projection.xy * z, z);
}
float3 WorldNormal(float3 n, bool previous)
{
    if (dot(n,n) < 1e-8) n=float3(0,0,-1);
    return normalize(previous ? n.x*g_previous_right.xyz + n.y*g_previous_up.xyz + n.z*g_previous_forward.xyz
                              : n.x*g_right.xyz + n.y*g_up.xyz + n.z*g_forward.xyz);
}
float3 ProjectView(float3 p)
{
    return float3(p.xy / p.z * g_projection.xy * float2(.5, -.5) + .5 + g_jitter_uv.xy,
                  1 - g_projection.z / p.z);
}
bool FFX_DNSR_Reflections_IsGlossyReflection(float roughness) { return roughness < .8; }
bool FFX_DNSR_Reflections_IsMirrorReflection(float roughness) { return roughness < .0001; }
float3 FFX_DNSR_Reflections_ScreenSpaceToViewSpace(float3 p) { return ViewPosition(p); }
float3 FFX_DNSR_Reflections_ViewSpaceToWorldSpace(float4 p)
{
    return p.x*g_right.xyz + p.y*g_up.xyz + p.z*g_forward.xyz + p.w*g_eye.xyz;
}
float3 FFX_DNSR_Reflections_WorldSpaceToScreenSpacePrevious(float3 p)
{
    p -= g_previous_eye.xyz;
    float3 v = float3(dot(p,g_previous_right.xyz),dot(p,g_previous_up.xyz),dot(p,g_previous_forward.xyz));
    return float3(v.xy / max(v.z,.0001) * g_previous_projection.xy * float2(.5,-.5) + .5 + g_jitter_uv.zw,
                  1 - g_previous_projection.z / max(v.z,.0001));
}
float FFX_DNSR_Reflections_GetLinearDepth(float2 uv, float depth) { return g_projection.z / max(1-depth,1e-7); }
uint FFX_DNSR_Reflections_RoundedDivide(uint value, uint divisor) { return (value+divisor-1)/divisor; }
