#ifndef XBOX_STAGE_IBL_HLSLI
#define XBOX_STAGE_IBL_HLSLI

// ============================================================================
// Persistent GPU Stage Lighting + Live Sky IBL Buffer Layout (8 x float4 = 128B)
// ============================================================================
//
// Populated per-frame by:
//   1) CPU (`XboxGraphics::upload_stage_lighting` in xbox_screen.cpp) -> slots [4..7]
//      Authoritative un-premultiplied stage sun direction, color, strength, shadow
//      opacity, and true eye-space world-up from `xbox_stage_lighting.h`.
//   2) GPU (`xbox_sky_ibl.comp.hlsl` dispatched in `filter_scene`) -> slots [0..3]
//      Live linear RGB sky zenith, sky horizon, sun-side sky, and ground bounce
//      sampled from the active Xbox env cubemap or rendered scene far-sky pixels,
//      temporally smoothed so driving past buildings never causes IBL flicker.
//
// NOTE FOR AGENTS:
//   Any shader that needs true sky/horizon/ground IBL or un-premultiplied stage
//   sun data should bind `XboxGraphics::stage_ibl_buffer` as a read-only
//   `ByteAddressBuffer` and include this header.
//
//   Slot layout:
//     [0] skyZenith        : rgb = linear upper sky (+Y),       a = linear sky luminance
//     [1] skyHorizon       : rgb = linear horizon band,         a = linear horizon luminance
//     [2] skySunDir        : rgb = linear sky near sun azimuth, a = live sky validity (0..1)
//     [3] skyGround        : rgb = linear ground bounce (-Y),   a = source (1=cube, 0.5=screen, 0=stage)
//     [4] stageSunEyeDir   : xyz = eye-space dir TOWARD sun,    w = sunStrength (0..1; ~0.02 at night)
//     [5] stageSunDiffuse  : rgb = un-premultiplied linear sun, a = directShare (0..1)
//     [6] stageSunSpecular : rgb = un-premultiplied linear spec,a = shadowStrength (0.5..0.8)
//     [7] stageViewUp      : xyz = eye-space world-up (0,1,0),  w = bitflags (1=valid, 2=enhancedAtmo, 4=night, 8=course)
//     [8] stageViewRight   : xyz = eye-space world-right (1,0,0), w = hasLiveEnvCube (0/1)
//     [9] stageViewFwd     : xyz = eye-space world-fwd (0,0,1), w = unused
// ============================================================================

struct StageIblData
{
    float3 skyZenith;
    float skyLuma;
    float3 skyHorizon;
    float horizonLuma;
    float3 skySunDir;
    float liveValid;
    float3 skyGround;
    float sourceMode;
    float3 sunEyeDir;
    float sunStrength;
    float3 sunDiffuseLin;
    float directShare;
    float3 sunSpecularLin;
    float shadowStrength;
    float3 viewUpEye;
    uint flags;
    float3 viewRightEye;
    float hasEnvCube;
    float3 viewFwdEye;
};

StageIblData loadStageIbl(ByteAddressBuffer buf)
{
    StageIblData d;
    float4 s0 = asfloat(buf.Load4(0u));
    float4 s1 = asfloat(buf.Load4(16u));
    float4 s2 = asfloat(buf.Load4(32u));
    float4 s3 = asfloat(buf.Load4(48u));
    float4 s4 = asfloat(buf.Load4(64u));
    float4 s5 = asfloat(buf.Load4(80u));
    float4 s6 = asfloat(buf.Load4(96u));
    float4 s7 = asfloat(buf.Load4(112u));
    float4 s8 = asfloat(buf.Load4(128u));
    float4 s9 = asfloat(buf.Load4(144u));
    d.skyZenith = max(s0.rgb, 0);
    d.skyLuma = max(s0.a, 0);
    d.skyHorizon = max(s1.rgb, 0);
    d.horizonLuma = max(s1.a, 0);
    d.skySunDir = max(s2.rgb, 0);
    d.liveValid = saturate(s2.a);
    d.skyGround = max(s3.rgb, 0);
    d.sourceMode = s3.a;
    d.sunEyeDir = s4.xyz;
    d.sunStrength = saturate(s4.w);
    d.sunDiffuseLin = max(s5.rgb, 0);
    d.directShare = saturate(s5.a);
    d.sunSpecularLin = max(s6.rgb, 0);
    d.shadowStrength = clamp(s6.a, 0.25, 1.0);
    d.viewUpEye = dot(s7.xyz, s7.xyz) > 0.25 ? normalize(s7.xyz) : float3(0, 1, 0);
    d.flags = uint(s7.w + 0.5);
    d.viewRightEye = dot(s8.xyz, s8.xyz) > 0.25 ? normalize(s8.xyz) : float3(1, 0, 0);
    d.hasEnvCube = s8.w;
    d.viewFwdEye = dot(s9.xyz, s9.xyz) > 0.25 ? normalize(s9.xyz) : float3(0, 0, 1);
    return d;
}

float3 eyeDirToWorldCube(StageIblData d, float3 eyeDir)
{
    return float3(dot(eyeDir, d.viewRightEye), dot(eyeDir, d.viewUpEye), dot(eyeDir, d.viewFwdEye));
}

bool stageIblValid(StageIblData d) { return (d.flags & 1u) != 0u; }
bool stageIblEnhancedAtmosphere(StageIblData d) { return (d.flags & 2u) != 0u; }
bool stageIblIsNight(StageIblData d) { return (d.flags & 4u) != 0u; }
bool stageIblIsCourse(StageIblData d) { return (d.flags & 8u) != 0u; }

// Smoothly evaluates the live 3-band sky/horizon/ground hemisphere IBL along an
// eye-space direction vector using the stage's true eye-space world-up axis.
float3 evalStageHemisphereIbl(StageIblData d, float3 eyeDir)
{
    float upDot = clamp(dot(eyeDir, d.viewUpEye), -1.0, 1.0);
    float3 lower = lerp(d.skyGround, d.skyHorizon, smoothstep(-0.35, 0.08, upDot));
    return lerp(lower, d.skyZenith, smoothstep(0.05, 0.65, upDot));
}

#endif
