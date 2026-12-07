#ifndef XBOX_STAGE_IBL_HLSLI
#define XBOX_STAGE_IBL_HLSLI

// ============================================================================
// Persistent GPU Stage Lighting + Live Sky IBL + L2 SH Buffer (18 x float4 = 288B)
// ============================================================================
//
// Populated per-frame by:
//   1) CPU (`XboxGraphics::upload_stage_lighting` in xbox_stage_env.cpp) -> slots [4..9]
//      Authoritative un-premultiplied stage sun direction, color, strength, shadow
//      opacity, and true eye-space world basis from `xbox_stage_lighting.h`.
//   2) GPU (`xbox_sky_ibl.comp.hlsl` dispatched in `update_stage_sky_ibl`) -> slots [0..3], [10..17]
//      Live linear RGB sky zenith, sky horizon, sun-side sky, ground bounce, AND
//      cosine-convolved L2 Spherical Harmonics diffuse irradiance (9 RGB bands)
//      integrated from the live 360-degree environment cubemap or sky dome.
//   3) GPU (`xbox_ibl_prefilter*.comp.hlsl`) -> `prefiltered_env_cube` (FP16 6-mip GGX cube)
//
//   Slot layout:
//     [0]  skyZenith        : rgb = linear upper sky (+Y),       a = linear sky luminance
//     [1]  skyHorizon       : rgb = linear horizon band,         a = linear horizon luminance
//     [2]  skySunDir        : rgb = linear sky near sun azimuth, a = live sky validity (0..1)
//     [3]  skyGround        : rgb = linear ground bounce (-Y),   a = source (1=cube, 0.5=screen, 0=stage)
//     [4]  stageSunEyeDir   : xyz = eye-space dir TOWARD sun,    w = sunStrength (0..1; ~0.02 at night)
//     [5]  stageSunDiffuse  : rgb = un-premultiplied linear sun, a = directShare (0..1)
//     [6]  stageSunSpecular : rgb = un-premultiplied linear spec,a = shadowStrength (0.5..0.8)
//     [7]  stageViewUp      : xyz = eye-space world-up (0,1,0),  w = bitflags (1=valid, 2=enhancedAtmo, 4=night, 8=course)
//     [8]  stageViewRight   : xyz = eye-space world-right (1,0,0), w = hasPrefilteredEnvCube (0/1)
//     [9]  stageViewFwd     : xyz = eye-space world-fwd (0,0,1), w = prefilterMaxMip (e.g. 5.0)
//     [10..16]              : packed 9 x float3 cosine-convolved L2 SH diffuse irradiance (E(n)/PI) + [16].w = shValid (0/1)
//     [17]                  : reserved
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
    float prefilterMaxMip;
    float3 sh[9];
    float shValid;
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
    float4 s10 = asfloat(buf.Load4(160u));
    float4 s11 = asfloat(buf.Load4(176u));
    float4 s12 = asfloat(buf.Load4(192u));
    float4 s13 = asfloat(buf.Load4(208u));
    float4 s14 = asfloat(buf.Load4(224u));
    float4 s15 = asfloat(buf.Load4(240u));
    float4 s16 = asfloat(buf.Load4(256u));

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
    d.prefilterMaxMip = max(s9.w, 0.0);

    d.sh[0] = s10.xyz;
    d.sh[1] = float3(s10.w, s11.xy);
    d.sh[2] = float3(s11.zw, s12.x);
    d.sh[3] = s12.yzw;
    d.sh[4] = s13.xyz;
    d.sh[5] = float3(s13.w, s14.xy);
    d.sh[6] = float3(s14.zw, s15.x);
    d.sh[7] = s15.yzw;
    d.sh[8] = s16.xyz;
    d.shValid = saturate(s16.w);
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
bool stageIblEnabled(StageIblData d) { return (d.flags & 16u) != 0u; }

// Smoothly evaluates the live 3-band sky/horizon/ground hemisphere IBL along an
// eye-space direction vector using the stage's true eye-space world-up axis.
float3 evalStageHemisphereIbl(StageIblData d, float3 eyeDir)
{
    float upDot = clamp(dot(eyeDir, d.viewUpEye), -1.0, 1.0);
    float3 lower = lerp(d.skyGround, d.skyHorizon, smoothstep(-0.35, 0.08, upDot));
    return lerp(lower, d.skyZenith, smoothstep(0.05, 0.65, upDot));
}

// Evaluates cosine-convolved L2 Spherical Harmonics diffuse irradiance E(n)/PI
// in linear light from the live 360-degree environment (fallback to hemisphere if uninitialized).
float3 evalStageIrradianceSH(StageIblData d, float3 eyeNormal)
{
    if (d.shValid < 0.5)
        return evalStageHemisphereIbl(d, eyeNormal);

    float3 n = normalize(eyeDirToWorldCube(d, eyeNormal));
    float x = n.x, y = n.y, z = n.z;
    // Standard Ramamoorthi & Hanrahan (2001) real SH basis (cosine lobe + 1/PI already baked in sh[]).
    float3 irr =
        d.sh[0] * 0.28209479 +
        d.sh[1] * (0.48860251 * y) +
        d.sh[2] * (0.48860251 * z) +
        d.sh[3] * (0.48860251 * x) +
        d.sh[4] * (1.09254843 * x * y) +
        d.sh[5] * (1.09254843 * y * z) +
        d.sh[6] * (0.31539157 * (3.0 * z * z - 1.0)) +
        d.sh[7] * (1.09254843 * x * z) +
        d.sh[8] * (0.54627422 * (x * x - y * y));
    return max(irr, 0.0);
}

// Samples the GGX prefiltered FP16 linear HDR specular cubemap at the exact mip
// corresponding to perceptualRoughness (falls back cleanly to hemisphere if mip chain unavailable).
float3 samplePrefilteredEnv(TextureCube<float4> envCube, SamplerState envSampler, StageIblData d, float3 eyeDir, float perceptualRoughness)
{
    if (d.hasEnvCube < 0.5)
        return evalStageHemisphereIbl(d, eyeDir);
    float3 cubeDirW = eyeDirToWorldCube(d, eyeDir);
    float mip = clamp(perceptualRoughness, 0.0, 1.0) * d.prefilterMaxMip;
    return max(envCube.SampleLevel(envSampler, cubeDirW, mip).rgb, 0.0);
}

#endif
