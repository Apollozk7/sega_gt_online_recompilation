#include "microfacet.hlsli"

struct Light
{
    float4 ambient, diffuse, specular, direction, halfVector, position, attenuation;
};

#ifdef XBOX_TEXTURE_TABLE
#include "xbox_draw_table.hlsli"
#ifdef XBOX_TRACK_LIGHTING
StructuredBuffer<DrawTableEntry> drawTable : register(t16, space2);
StructuredBuffer<Light> drawLights : register(t17, space2);
StructuredBuffer<float4> stageIbl : register(t18, space2);
#include "xbox_stage_ibl.hlsli"
#define XBOX_STAGE_IBL_BOUND
#else
StructuredBuffer<DrawTableEntry> drawTable : register(t0, space0);
StructuredBuffer<Light> drawLights : register(t1, space0);
#endif
static DrawTableEntry dt;
#define XBOX_DT_BOUND
#elif defined(XBOX_REFLECTION_TABLE)
#include "xbox_draw_table.hlsli"
#ifdef XBOX_REFLECTION_MASK
StructuredBuffer<DrawTableEntry> drawTable : register(t4, space2);
StructuredBuffer<Light> drawLights : register(t5, space2);
StructuredBuffer<float4> stageIbl : register(t6, space2);
#else
StructuredBuffer<DrawTableEntry> drawTable : register(t3, space2);
StructuredBuffer<Light> drawLights : register(t4, space2);
StructuredBuffer<float4> stageIbl : register(t5, space2);
#endif
#include "xbox_stage_ibl.hlsli"
#define XBOX_STAGE_IBL_BOUND
static DrawTableEntry dt;
static DrawTableEntry dt2;
#define XBOX_DT_BOUND
#endif

#ifdef XBOX_DT_BOUND
#define sizeScale dt.sizeScale
#define bias dt.bias
#define composite dt.composite
#define viewportOffset dt.viewportOffset
#define fixedTransform dt.fixedTransform
#ifndef XBOX_REFLECTION_TABLE
#define model dt.model
#define inverseModel dt.inverseModel
#define material dt.material
#endif
#define texmat dt.texmat0
#define fog dt.fog
#define currentColor dt.currentColor
#define currentSecondary dt.currentSecondary
#define currentUV dt.currentUV
#define currentTap dt.currentTap
#define arrayEnabled dt.arrayEnabled
#define uvTransform dt.uvTransform
#define lightingOptions dt.lightingOptions
#define sceneAmbient dt.sceneAmbient
#define eyePosition dt.eyePosition
#define specularPower dt.specularPower
#define pbr dt.pbr
#define rasterOrigin bias.zw
#define prevUVRow0 dt.prevUVRow0
#define prevUVRow1 dt.prevUVRow1
#define prevWRow dt.prevWRow
#define motionJitter dt.motionJitter
#define DRAW_LIGHT(i) drawLights[dt.drawMeta.y + (i)]
#else
#ifdef XBOX_TRACK_LIGHTING
cbuffer DrawConstants : register(b1, space3)
#else
cbuffer DrawConstants : register(b0, space1)
#endif
{
    float4 sizeScale;
    float4 bias;
    float4 composite[4];
    float4 viewportOffset;
    float4 fixedTransform; // enabled, maximum depth
    float4 model[4], inverseModel[4], texmat[16];
    float4 reflectOptions;
    float4 fog;
#ifdef XBOX_PACKED_NORMAL
    float4 currentColor, currentSecondary, currentUV, currentTap;
    uint4 arrayEnabled;
#else
    float4 projectedInputs[3], projectedUV[2];
#endif
    float4 uvTransform;
    uint4 lightingOptions; // enable flags, light control, material sources, active count
    float4 material, sceneAmbient, eyePosition, specularPower, pbr, rasterOrigin;
    float4 prevUVRow0, prevUVRow1, prevWRow, motionJitter;
    Light lights[8];
};
#define DRAW_LIGHT(i) lights[(i)]
#endif

struct DrawVertex
{
    float4 position : TEXCOORD0;
    float4 color : TEXCOORD1;
    float4 texcoord : TEXCOORD2;
    float4 normal : TEXCOORD3;
    float4 secondary : TEXCOORD4;
    float4 tap1 : TEXCOORD5;
    float4 tap2 : TEXCOORD6;
    float4 tap3 : TEXCOORD7;
};

float3 unitVector(float3 vectorValue)
{
    float magnitude = length(vectorValue);
    return magnitude > 0 ? vectorValue / magnitude : 0;
}

float4 materialSource(uint source, DrawVertex v)
{
    return source == 1 ? v.color : source == 2 ? v.secondary : 1;
}

#ifndef XBOX_REFLECTION_TABLE
void lightSurface(DrawVertex v, inout float4 primary, inout float4 secondary)
{
    float4 eye = float4(dot(v.position, model[0]), dot(v.position, model[1]),
                        dot(v.position, model[2]), dot(v.position, model[3]));
    float3 normal = float3(dot(v.normal.xyz, inverseModel[0].xyz),
                           dot(v.normal.xyz, inverseModel[1].xyz), dot(v.normal.xyz, inverseModel[2].xyz));
    if ((lightingOptions.x & 2) || pbr.x > 0) normal = unitVector(normal);
    bool specular = (lightingOptions.x & 4) != 0;
    bool localEye = (lightingOptions.y & 0x10000) != 0;
    float3 view = specular && localEye ? unitVector(eyePosition.xyz / eyePosition.w - eye.xyz / eye.w) : 0;
    if (pbr.x > 0) view = unitVector(-eye.xyz / eye.w);
    uint sources = lightingOptions.z;
    uint e = sources & 3, a = (sources >> 2) & 3, d = (sources >> 4) & 3;
    float3 ambient = materialSource(a, v).rgb;
    float4 diffuse = materialSource(d, v);
    float3 color = sceneAmbient.rgb;
    if (e && a) color = materialSource(e, v).rgb + ambient * material.rgb;
    else if (e || a) color += materialSource(e | a, v).rgb * material.rgb;
    float3 highlight = 0;
    float3 peakLightDiff = 0;
    for (uint i = 0; i < lightingOptions.w; ++i)
    {
        Light light = DRAW_LIGHT(i);
        bool positional = light.direction.w >= 2;
        float3 direction = light.direction.xyz;
        float attenuation = 1;
        if (positional)
        {
            direction = light.position.xyz - eye.xyz / eye.w;
            float distance = length(direction);
            if (distance > light.position.w) continue;
            if (distance > 0) direction /= distance;
            attenuation = 1 / (light.attenuation.x + distance * (light.attenuation.y + distance * light.attenuation.z));
            if (light.direction.w == 3)
            {
                float cone = dot(direction, light.direction.xyz) + light.halfVector.w;
                if (cone <= 0) continue;
                if (cone < 1)
                {
                    float3 falloff = light.halfVector.xyz;
                    float numerator = cone + falloff.x;
                    float denominator = cone * falloff.y + falloff.z;
                    if (numerator <= 0 || denominator < 0) continue;
                    if (denominator > 0) attenuation *= saturate(numerator / denominator);
                }
            }
        }
        else direction = unitVector(direction);
        float facing = max(0, dot(normal, direction));
        if (pbr.x > 0)
        {
            peakLightDiff = max(peakLightDiff, attenuation * max(light.diffuse.rgb, 0));
            float3 h = unitVector(view + direction);
            float noV = max(dot(normal, view), 0.001);
            float noH = saturate(dot(normal, h));
            float voH = saturate(dot(view, h));
            float3 F0_v = lerp(float3(.04,.04,.04), max(diffuse.rgb, float3(0.65, 0.67, 0.70)), pbr.y);
            float3 F = fresnel(voH, F0_v);
            float coatF = pbr.z * fresnel(voH, .04).r;
            float transmission = (1 - coatF) * (1 - coatF);
            // Conductors on non-table shaders keep multi-bounce diffuse fill + hemisphere IBL below
            // so alloy wheels and chrome trim never collapse to black on the shadow side.
            float3 direct = diffuse.rgb * lerp(1.0, 0.30, pbr.y) * (1 - F * 0.65) * transmission;
            color += attenuation * (ambient * light.ambient.rgb + direct * light.diffuse.rgb * facing);
            if (facing > 0)
            {
                float3 specLight = max(light.specular.rgb, light.diffuse.rgb * 0.85);
                float3 lobe = microfacet(noV, facing, noH, pbr.x) * F * transmission;
                if (coatF > 0) lobe += microfacet(noV, facing, noH, pbr.w) * coatF;
                highlight += attenuation * facing * 3.14159265359 * lobe * specLight;
            }
            continue;
        }
        if (specular && facing > 0)
        {
            float3 halfway = localEye || positional ? unitVector(direction + view) : light.halfVector.xyz;
            float cosine = max(0, dot(normal, halfway));
            if (cosine > -specularPower.x)
            {
                float denom = specularPower.y * cosine + specularPower.z;
                float power = denom == 0 ? 10000 : denom < 0 ? 0 : clamp((cosine + specularPower.x) / denom, 0, 10000);
                highlight += attenuation * power * light.specular.rgb * materialSource((sources >> 6) & 3, v).rgb;
            }
        }
        color += attenuation * (ambient * light.ambient.rgb + diffuse.rgb * light.diffuse.rgb * facing);
    }
    if (pbr.x > 0 && pbr.y > 0.05)
    {
        float noV = max(dot(normal, view), 0.001);
        float3 R = reflect(-view, normal);
#ifdef XBOX_STAGE_IBL_BOUND
        StageIblData ibl = loadStageIbl(stageIbl);
        float3 hemiRgb = stageIblValid(ibl) ? evalStageHemisphereIbl(ibl, R) : float3(0.35, 0.35, 0.38);
        float3 metalF0 = lerp(float3(0.04, 0.04, 0.04), max(diffuse.rgb * 0.85, float3(0.62, 0.64, 0.68)), pbr.y);
        float3 F_env = metalF0 + (max(float3(1 - pbr.x, 1 - pbr.x, 1 - pbr.x), metalF0) - metalF0) * pow(1 - noV, 5);
        float envStrength = lerp(0.18, 0.85, pow(1 - saturate(pbr.x), 1.5)) * pbr.y;
        float3 lightTint = stageIblValid(ibl) ? max(peakLightDiff, sqrt(max(hemiRgb, 0))) : max(peakLightDiff, float3(0.35, 0.35, 0.38));
        color += lightTint * F_env * envStrength;
#else
        float rUp = saturate(R.y * 0.5 + 0.5);
        float hemiIbl = lerp(0.36, lerp(1.05, 0.92, smoothstep(0.45, 0.95, rUp)), smoothstep(0.20, 0.50, rUp));
        float3 metalF0 = lerp(float3(0.04, 0.04, 0.04), max(diffuse.rgb * 0.85, float3(0.62, 0.64, 0.68)), pbr.y);
        float3 F_env = metalF0 + (max(float3(1 - pbr.x, 1 - pbr.x, 1 - pbr.x), metalF0) - metalF0) * pow(1 - noV, 5);
        float envStrength = lerp(0.18, 0.85, pow(1 - saturate(pbr.x), 1.5)) * pbr.y;
        float3 lightTint = max(peakLightDiff, float3(0.35, 0.35, 0.38));
        color += lightTint * hemiIbl * F_env * envStrength;
#endif
    }
    if (specular && (lightingOptions.y & 1)) secondary.rgb = (lightingOptions.x & 16) ? max(highlight, 0) : saturate(highlight);
    else color += highlight;
    if (!specular) secondary.rgb = 0;
    if (!specular || !(lightingOptions.y & 0x20000)) secondary.a = 1;
    primary = float4((lightingOptions.x & 16) ? max(color, 0) : saturate(color), saturate(d ? diffuse.a : material.a));
}
#endif

#if defined(XBOX_TRACK_LIGHTING) || defined(XBOX_REFLECTION_TABLE)
// Captures per-pixel linear indirect specular/IBL radiance (RGB) and effective
// roughness (A) so CORTAO bent normals and SSR can apply exact specular occlusion
// and cubemap fallback same-frame.
static float4 gPbrSpecOut = 0;
// Captures smooth eye-space normal (oct-encoded RG), physical Fresnel reflection
// weight (B), and effective reflection roughness (A) for screen-space reflections.
static float4 gSsrSurfaceOut = 0;

#ifdef XBOX_STAGE_IBL_BOUND
static StageIblData gStageIblCache;
static bool gStageIblCached = false;
StageIblData getStageIblCached()
{
    if (!gStageIblCached)
    {
        gStageIblCache = loadStageIbl(stageIbl);
        gStageIblCached = true;
    }
    return gStageIblCache;
}
#endif

float2 encodeOctNormal(float3 n)
{
    float invL1 = 1.0 / max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    float2 p = n.xy * invL1;
    if (n.z < 0.0)
        p = (1.0 - abs(p.yx)) * float2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
    return p;
}

// Smooth UV-locked value noise (zero camera swimming, mip-attenuated by caller).
float procHash21(float2 p)
{
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float procValueNoise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = procHash21(i);
    float b = procHash21(i + float2(1.0, 0.0));
    float c = procHash21(i + float2(0.0, 1.0));
    float d = procHash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// Expand bright sky/sun/lamp highlights from 8-bit SDR cubemaps into realistic linear HDR
// so clearcoat lacquer and glass catch crisp light ribbons across hoods, roofs, and fenders.
float3 expandSdrEnv(float3 sdrRgb, float boost)
{
    float3 lin = decodeSRGBFast(sdrRgb);
    float luma = dot(lin, float3(0.2126, 0.7152, 0.0722));
    float hot = smoothstep(0.40, 1.0, luma);
    return lin * (1.0 + boost * hot * hot);
}

// Karis / Lazarov analytic split-sum specular environment BRDF approximation.
float3 envBrdfApprox(float NoV, float roughness, float3 F0)
{
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
    float4 r = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
    return max(F0 * ab.x + ab.y, 0.0);
}

// Fragment-stage physically based lighting in linear light.
// lightingOptions.x bits: 32 = per-pixel lit PBR, 64 = wheel atlas split,
// 128 = unlit track specular, 256 = glass, 512 = water, 1024 = asphalt, 2048 = lit scenery.
float3 pbrShadeLit(float3 eyePos, float3 eyeNormal, float4 vColor, float4 vSecondary,
                   float3 texRgb, bool hasTex, float3 envCube, float3 hiCube, bool hasEnv,
                   float envMask, float3 fogRgb, out float outAlpha)
{
    float3 V = unitVector(-eyePos);
    float3 N = unitVector(eyeNormal);
    if (dot(N, N) < 0.001) N = unitVector(cross(ddx(eyePos), ddy(eyePos)));
    if (dot(N, V) < 0) N = -N;
    float NoV = max(dot(N, V), 0.001);

    // Tokuyoshi & Kaplanyan (2019) geometric specular AA for low-poly normals.
    float3 dndx = ddx(N), dndy = ddy(N);
    float nVar = 0.15 * (dot(dndx, dndx) + dot(dndy, dndy));
    float aaKernel = min(2.0 * nVar, 0.14);

    bool isWheelAtlas = (lightingOptions.x & 64u) != 0u;
    bool isGlass = (lightingOptions.x & 256u) != 0u;
    bool isWater = (lightingOptions.x & 512u) != 0u;
    bool isScenery = (lightingOptions.x & 2048u) != 0u;

    float3 texLin = hasTex ? decodeSRGBFast(texRgb) : float3(1, 1, 1);
    float rough = pbr.x;
    float metallic = pbr.y;
    float clearCoat = pbr.z * envMask;
    float coatRough = isGlass ? 0.020 : min(pbr.w, 0.028);
    if (isWheelAtlas && hasTex)
    {
        float wheelLuma = dot(texLin, float3(0.2126, 0.7152, 0.0722));
        float metalMask = smoothstep(0.032, 0.20, wheelLuma);
        // Painted/machined alloy rims stay bright metallic-silver while rubber tread stays deep matte.
        metallic = metalMask * 0.56;
        rough = lerp(0.90, 0.20, metalMask);
        clearCoat = metalMask * 0.45;
        coatRough = 0.06;
    }
    {
        float rC = clamp(rough, 0.035, 0.96);
        float r2 = rC * rC;
        rough = sqrt(sqrt(saturate(r2 * r2 + aaKernel * 0.75)));
        float crC = clamp(coatRough, 0.022, 0.7);
        float cr2 = crC * crC;
        coatRough = sqrt(sqrt(saturate(cr2 * cr2 + aaKernel * 0.65)));
    }

    uint sources = lightingOptions.z;
    uint e = sources & 3u, a = (sources >> 2) & 3u, d = (sources >> 4) & 3u;
    float3 vertAmb = decodeSRGBFast(saturate(a == 1u ? vColor.rgb : a == 2u ? vSecondary.rgb : 1));
    float3 vertDiff = decodeSRGBFast(saturate(d == 1u ? vColor.rgb : d == 2u ? vSecondary.rgb : 1));
    float3 baseAmb = decodeSRGBFast(sceneAmbient.rgb);
#ifdef XBOX_REFLECTION_TABLE
    float4 matParam = dt.material;
#else
    float4 matParam = material;
#endif
    if (e != 0u && a != 0u)
        baseAmb = decodeSRGBFast(e == 1u ? vColor.rgb : e == 2u ? vSecondary.rgb : 1) +
                  vertAmb * decodeSRGBFast(matParam.rgb);
    else if (e != 0u || a != 0u)
        baseAmb += decodeSRGBFast((e | a) == 1u ? vColor.rgb : (e | a) == 2u ? vSecondary.rgb : 1) *
                   decodeSRGBFast(matParam.rgb);
    outAlpha = saturate(d != 0u ? (d == 1u ? vColor.a : vSecondary.a) : matParam.a);

    // Recover linear surface hue for conductor F0 (Xbox premultiplies material.Diffuse into lights when d == 0).
    float3 surfaceColor = texLin * vertDiff;
    if (d == 0u && lightingOptions.w > 0u)
    {
        float3 peakLight = 0;
        float peakVal = 0;
        for (uint k = 0; k < lightingOptions.w; ++k)
        {
            float3 ld = decodeSRGBFast(DRAW_LIGHT(k).diffuse.rgb);
            float m = max(ld.r, max(ld.g, ld.b));
            if (m > peakVal) { peakVal = m; peakLight = ld; }
        }
        if (peakVal > 0.01) surfaceColor *= peakLight / peakVal;
    }
    float dielectricF0 = isWater ? 0.02037 : 0.04;
    float scPeak = max(surfaceColor.r, max(surfaceColor.g, surfaceColor.b));
    float3 metalF0 = scPeak > 0.015 ? clamp(surfaceColor * max(1.0, 0.84 / scPeak), 0.14, 0.96) : float3(0.80, 0.82, 0.86);
    float3 F0 = lerp(float3(dielectricF0, dielectricF0, dielectricF0), metalF0, metallic);
    // Metallic-flake automotive paint basecoat tint for clearcoated car bodies.
    float3 paintFlakeF0 = lerp(F0, max(surfaceColor * 0.55, float3(0.06, 0.06, 0.06)), clearCoat * (1.0 - metallic) * 0.48);

#ifdef XBOX_STAGE_IBL_BOUND
    StageIblData stageIblData = getStageIblCached();
    bool hasStageIbl = stageIblValid(stageIblData);
    bool isCourseStage = hasStageIbl && stageIblIsCourse(stageIblData);
    bool isNightCourse = isCourseStage && stageIblIsNight(stageIblData);
#else
    bool hasStageIbl = false;
    bool isCourseStage = false;
    bool isNightCourse = false;
#endif
    // 8-bit SDR night cubemaps and track buffers stay artificially bright for visibility
    // while car diffuse drops 5-10x at night; expand bright sky/sun/studio highlights into
    // real HDR radiance during daytime/showrooms while keeping night lacquer controlled.
#ifdef XBOX_STAGE_IBL_BOUND
    float sunStrS1 = sqrt(max(stageIblData.sunStrength, 0.0));
    float courseEnvScale = isCourseStage
        ? (isNightCourse ? 0.28 : lerp(0.55, 1.15, sunStrS1 * sqrt(sunStrS1)))
        : 1.15;
    float envHotBoost = isCourseStage
        ? (isNightCourse ? 0.85 : lerp(1.1, 3.6, stageIblData.sunStrength))
        : 4.5;
    float hiEnvScale = isCourseStage
        ? (isNightCourse ? 0.22 : lerp(0.55, 1.35, stageIblData.sunStrength))
        : 1.50;
#else
    float courseEnvScale = 1.15;
    float envHotBoost = 4.0;
    float hiEnvScale = 1.40;
#endif

    float3 envBaseLin = hasEnv ? decodeSRGBFast(envCube) : 0;
    float envLuma = hasEnv ? dot(envBaseLin, float3(0.2126, 0.7152, 0.0722))
                           : dot(baseAmb, float3(0.2126, 0.7152, 0.0722));
    float envHot = hasEnv ? smoothstep(0.60, 1.0, envLuma) : 0.0;
    float3 envLin = hasEnv ? envBaseLin * (1.0 + envHotBoost * envHot * envHot) : 0;
    float3 directDiffuse = 0, directSpec = 0, indirectAmb = 0;

    for (uint i = 0; i < lightingOptions.w; ++i)
    {
        Light light = DRAW_LIGHT(i);
        bool positional = light.direction.w >= 2;
        float3 L = light.direction.xyz;
        float attenuation = 1;
        if (positional)
        {
            L = light.position.xyz - eyePos;
            float distance = length(L);
            if (distance > light.position.w) continue;
            if (distance > 0) L /= distance;
            attenuation = 1 / (light.attenuation.x + distance * (light.attenuation.y + distance * light.attenuation.z));
            if (light.direction.w == 3)
            {
                float cone = dot(L, light.direction.xyz) + light.halfVector.w;
                if (cone <= 0) continue;
                if (cone < 1)
                {
                    float3 falloff = light.halfVector.xyz;
                    float numerator = cone + falloff.x;
                    float denominator = cone * falloff.y + falloff.z;
                    if (numerator <= 0 || denominator < 0) continue;
                    if (denominator > 0) attenuation *= saturate(numerator / denominator);
                }
            }
        }
        else L = unitVector(L);

        float NoL = saturate(dot(N, L));
        float3 rawDiffLin = decodeSRGBFast(light.diffuse.rgb);
        float3 lightDiffLin = rawDiffLin * vertDiff * texLin;
        float3 lightAmbLin = decodeSRGBFast(light.ambient.rgb) * vertAmb * texLin;
        float3 authSpecLin = decodeSRGBFast(light.specular.rgb);
        float rawDiffMax = max(rawDiffLin.r, max(rawDiffLin.g, rawDiffLin.b));
        float3 specLight;
#ifdef XBOX_STAGE_IBL_BOUND
        if (isScenery)
        {
            // Lit track scenery uses Bank 0 lights directly; never inject Bank 1 car sun specular.
            specLight = max(authSpecLin * 1.4, rawDiffLin * 0.65);
        }
        else if (!positional && i == 0u && hasStageIbl)
        {
            // Use authoritative un-premultiplied stage sun specular/diffuse so dark car paint
            // or night courses never get a fake bright warm-yellow specular floor.
            float3 stageSpecBase = max(stageIblData.sunSpecularLin, stageIblData.sunDiffuseLin * 0.78);
            float stageScale = lerp(stageIblIsNight(stageIblData) ? 0.14 : 0.35, 2.20, stageIblData.sunStrength);
            specLight = max(authSpecLin * 2.1, stageSpecBase * stageScale);
        }
        else
#endif
        {
            float sunScale = (!positional && i == 0u) ? clamp(max(rawDiffMax * 1.5, envLuma * 2.4), 0.50, 2.8) : rawDiffMax * 0.75;
            specLight = isScenery ? max(authSpecLin * 1.4, rawDiffLin * 0.65) : max(authSpecLin * 2.0, float3(1.0, 0.95, 0.88) * sunScale * 1.65);
        }

        float3 H = unitVector(V + L);
        float NoH = saturate(dot(N, H));
        float VoH = saturate(dot(V, H));
        float3 F = fresnel(VoH, paintFlakeF0);
        float coatF = clearCoat * fresnel(VoH, 0.04).r;
        float coatTrans = (1.0 - coatF) * (1.0 - coatF);

        // Compensate Xbox gamma-authored car lights so painted bodywork stays lush and vibrant in linear PBR.
        directDiffuse += attenuation * lightDiffLin * (isScenery ? 1.0 : 1.58) * (1.0 - metallic) * (1.0 - F) * coatTrans * NoL;
        indirectAmb += attenuation * lightAmbLin;
        if (NoL > 0)
        {
            float3 lobe = microfacet(NoV, NoL, NoH, rough) * F * coatTrans;
            if (coatF > 0) lobe += microfacet(NoV, NoL, NoH, coatRough) * coatF * 2.10;
            directSpec += attenuation * lobe * NoL * 3.14159265359 * specLight;
        }
    }

    // Split-sum environment BRDF for basecoat/metal and automotive clearcoat (physical polyurethane IOR ~1.5 => F0 = 0.04).
    float3 baseBrdf = envBrdfApprox(NoV, rough, paintFlakeF0);
    float coatF0 = 0.04;
    float coatBrdf = clearCoat * envBrdfApprox(NoV, coatRough, float3(coatF0, coatF0, coatF0)).r;
    float coatTrans_v = 1.0 - coatBrdf;

    // Hemisphere sky/horizon/ground IBL irradiance driven by live GPU stageIbl & true world-up.
    float3 R = reflect(-V, N);
    float3 hemiSpecIbl;
    float3 diffuseIblMod;
    float sceneLightScale;
    float3 worldUpVec = float3(0, 1, 0);
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        worldUpVec = stageIblData.viewUpEye;
        float nUp = saturate(dot(N, worldUpVec) * 0.5 + 0.5);
        float3 nSky = evalStageHemisphereIbl(stageIblData, N);
        float nSkyL = dot(nSky, float3(0.2126, 0.7152, 0.0722));
        float3 skyChroma = nSkyL > 0.008 ? clamp(nSky / nSkyL, 0.74, 1.32) : float3(1.0, 1.0, 1.0);
        // Upward-facing hood/roof catch live sky hue & brightness; shaded lower curves keep rich paint saturation.
        diffuseIblMod = isScenery ? float3(1, 1, 1) : lerp(0.84, 1.38, smoothstep(0.12, 0.85, nUp)) * lerp(float3(1, 1, 1), skyChroma, 0.22 * stageIblData.liveValid);
        hemiSpecIbl = evalStageHemisphereIbl(stageIblData, R);
        float iblBrightness = max(stageIblData.skyLuma, stageIblData.horizonLuma);
        sceneLightScale = clamp(max(iblBrightness * 1.6, lerp(0.18, 0.90, stageIblData.sunStrength)), 0.16, 1.05);
    }
    else
#endif
    {
        float3 skyBase = any(fogRgb > 0.02) ? decodeSRGBFast(fogRgb) : float3(0.62, 0.68, 0.78);
        float skyL = dot(skyBase, float3(0.2126, 0.7152, 0.0722));
        float3 skyTint = lerp(float3(0.92, 0.94, 0.98), skyL > 0.01 ? skyBase / skyL * 0.95 : float3(0.92, 0.94, 0.98), 0.35);
        float3 groundTint = skyTint * 0.45;
        float3 horizonBand = skyTint * 1.25;
        float nUp = saturate(N.y * 0.5 + 0.5);
        diffuseIblMod = isScenery ? float3(1, 1, 1) : lerp(0.84, 1.38, smoothstep(0.12, 0.85, nUp));
        float rUp = saturate(R.y * 0.5 + 0.5);
        hemiSpecIbl = lerp(groundTint, lerp(horizonBand, skyTint * 1.15, smoothstep(0.45, 0.95, rUp)), smoothstep(0.22, 0.52, rUp));
        sceneLightScale = clamp(max(envLuma * 1.8, 0.50), 0.35, 1.0);
    }
    float baseReflOcc = max(baseBrdf.r, max(baseBrdf.g, baseBrdf.b)) * (1.0 - clearCoat * 0.85);
    float carAmbGain = isScenery ? 1.0 : lerp(1.52, 1.0, metallic);
    float3 ambientDiffuse = (baseAmb * texLin + indirectAmb) * carAmbGain * diffuseIblMod * lerp(1.0, 0.52, metallic) * (1.0 - baseReflOcc * 0.65) * coatTrans_v;
    // Soft sky-hemisphere basecoat fill on painted bodywork so dark colors (racing green, navy) stay rich & vivid.
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl && !isScenery && !isGlass && !isNightCourse)
    {
        float skyLiftW = (isCourseStage ? 0.22 : 0.12) * (1.0 - metallic);
        ambientDiffuse += surfaceColor * evalStageHemisphereIbl(stageIblData, N) * skyLiftW;
    }
#else
    if (!isScenery && !isGlass)
    {
        ambientDiffuse += surfaceColor * hemiSpecIbl * (0.14 * (1.0 - metallic));
    }
#endif

    float3 envRefl = 0;
    float3 ssrWeightRgb = 0;
    if (hasEnv)
    {
        float3 hiRawLin = decodeSRGBFast(hiCube);
        float hiLuma = dot(hiRawLin, float3(0.2126, 0.7152, 0.0722));
        float hiHot = smoothstep(0.54, 1.0, hiLuma);
        float3 hiLin = hiRawLin * (1.0 + 3.2 * hiHot * hiHot);
        bool coatedPaint = clearCoat > 0.05 && metallic < 0.5 && !isGlass;
        if (coatedPaint)
        {
            // Pure physical dielectric Fresnel clearcoat: straight-on views reveal deep saturated
            // paint basecoat, while curved rooflines/shoulders/fenders mirror crisp HDR sky ribbons.
            float sharpCoatW = saturate(coatBrdf * 1.25 * courseEnvScale);
            float3 coatRefl = envLin * sharpCoatW;
            float3 softBaseIbl = hasStageIbl ? hemiSpecIbl : hemiSpecIbl * max(envLuma * 1.5, 0.30);
            float3 baseRefl = softBaseIbl * baseBrdf * lerp(float3(1.0, 1.0, 1.0), max(surfaceColor * 1.4, float3(0.15, 0.15, 0.15)), 0.65) * coatTrans_v * lerp(0.55, 0.18, rough) * envMask * lerp(0.50, 1.20, courseEnvScale);
            // Specular highlight cubemap accent for crisp studio lamps & sun streaks on lacquer.
            float3 hiRefl = hiLin * (sharpCoatW * 0.75 + clearCoat * 0.016 * hiEnvScale) * hiEnvScale;
            envRefl = baseRefl + coatRefl + hiRefl;
            ssrWeightRgb = float3(sharpCoatW, sharpCoatW, sharpCoatW);
        }
        else
        {
            // Bare metal / chrome / glass / trim: sharp cubemap fades smoothly into hemisphere IBL with roughness.
            float nonPaintScale = isCourseStage
                ? (isNightCourse ? (metallic > 0.5 ? 0.40 : 0.30) : lerp(0.58, 1.15, courseEnvScale))
                : 1.15;
            float roughBlend = saturate(rough * rough * 1.35);
            float3 baseIbl = lerp(envLin, hemiSpecIbl * max(envLuma * 1.6, hasStageIbl ? 0.30 : 0.40), roughBlend);
            float baseEnvStrength = lerp(1.10, 0.42, rough * rough) * envMask * (isGlass ? 1.40 : 1.0) * nonPaintScale;
            float3 baseRefl = baseIbl * baseBrdf * coatTrans_v * baseEnvStrength;
            float3 coatRefl = envLin * coatBrdf * nonPaintScale;
            float3 hiRefl = hiLin * (baseBrdf * coatTrans_v * baseEnvStrength * 0.55 + coatBrdf * 0.55 * nonPaintScale) * (isGlass ? 1.05 : 0.70) * hiEnvScale;
            envRefl = baseRefl + coatRefl + hiRefl;
            ssrWeightRgb = saturate(baseBrdf * coatTrans_v * baseEnvStrength * (1.0 - roughBlend) + coatBrdf * nonPaintScale);
        }
    }
    else
    {
        // Energy-conserving outdoor/studio hemisphere IBL for non-cubemapped parts:
        // rough matte rubber stays deep matte while machined alloy rims and chrome gleam brightly.
        float roughAtten = pow(1.0 - saturate(rough), isScenery ? 2.0 : 1.5);
        float iblScale = hasStageIbl ? ((!isScenery && isNightCourse) ? 0.35 : 1.25) : max(sceneLightScale * 1.25, 0.65);
        if (isScenery && !isGlass && !isWater)
        {
            float localLit = dot(baseAmb * texLin + indirectAmb + directDiffuse, float3(0.2126, 0.7152, 0.0722));
            float skyVis = smoothstep(0.008, 0.09, localLit) * lerp(0.25, 1.0, saturate(dot(N, worldUpVec) * 0.5 + 0.5));
#ifdef XBOX_STAGE_IBL_BOUND
            float stageGate = hasStageIbl ? (stageIblIsNight(stageIblData) ? 0.18 : lerp(0.35, 0.85, stageIblData.sunStrength)) : 0.60;
#else
            float stageGate = 0.60;
#endif
            iblScale *= skyVis * stageGate;
        }
        float baseEnvStrength = (isScenery && metallic < 0.2 && !isGlass && !isWater)
            ? lerp(0.0, 0.55, roughAtten) * iblScale
            : lerp(0.04, 1.15, roughAtten) * iblScale;
        float3 baseW = baseBrdf * coatTrans_v * baseEnvStrength;
        float coatW = coatBrdf * iblScale * 1.15;
        envRefl = hemiSpecIbl * (baseW + coatW);
        if (isWheelAtlas && metallic > 0.15)
        {
            // Bright machined-rim studio/sky sheen so alloy spokes pop instead of turning dark grey.
            float rimHighlight = pow(saturate(dot(R, worldUpVec) * 0.5 + 0.5), 2.0);
            envRefl += surfaceColor * lerp(0.18, 0.52, rimHighlight) * metallic * iblScale;
        }
        bool allowSsrLit = !isScenery || isGlass || isWater || (metallic > 0.5 && rough < 0.35);
        ssrWeightRgb = allowSsrLit ? (baseW * (1.0 - saturate(rough * rough * 1.4)) + coatW) : float3(0, 0, 0);
    }

    float3 totalLin = max(ambientDiffuse + directDiffuse + envRefl + directSpec, 0);
    float specRough = max(lerp(rough, coatRough, clearCoat * 0.6), 0.04);
    gPbrSpecOut = float4(max(envRefl, 0), specRough);

    float ssrWeight = saturate(max(ssrWeightRgb.r, max(ssrWeightRgb.g, ssrWeightRgb.b)));
    float ssrRough = clearCoat > 0.35 ? coatRough : lerp(rough, coatRough, saturate(clearCoat * 0.85));
    gSsrSurfaceOut = float4(encodeOctNormal(N), ssrWeight, max(ssrRough, 0.02));
    return totalLin;
}

// Upgrades unlit baked track & showroom surfaces with world-locked procedural micro-detail,
// true directional sun/sky sculptural relighting, sunlit grazing asphalt sheen, and
// energy-conserving IBL/SSR scaled by surface roughness and lighting visibility.
float3 pbrShadeUnlit(float3 eyePos, float3 baseRgb, float3 texRgb, float2 surfUV, float3 fogRgb)
{
    float3 bakedLin = decodeSRGBFast(baseRgb);
    float dist = length(eyePos);
    // Smoothly fade out toward distant scenery so skybox domes and horizon backdrops stay untouched.
    float distFade = 1.0 - smoothstep(140.0, 260.0, dist);
    if (distFade <= 0.001) return bakedLin;

    float3 V = unitVector(-eyePos);
    float3 dPdx = ddx(eyePos), dPdy = ddy(eyePos);
    float3 N_flat = unitVector(cross(dPdx, dPdy));
    if (dot(N_flat, N_flat) < 0.001) return bakedLin;
    if (dot(N_flat, V) < 0) N_flat = -N_flat;

    bool isGlass = (lightingOptions.x & 256u) != 0u;
    bool isWater = (lightingOptions.x & 512u) != 0u;
    bool isAsphalt = (lightingOptions.x & 1024u) != 0u;
    bool smoothSurface = isGlass || isWater;
    float rough = clamp(pbr.x, 0.05, 0.96);
    float metallic = pbr.y;

    float NoV_flat = max(dot(N_flat, V), 0.001);
    float texLuma = dot(decodeSRGBFast(saturate(texRgb)), float3(0.2126, 0.7152, 0.0722));

    // Dual-scale world-locked UV micro-noise (mip-attenuated via fwidth so zero shimmering).
    float2 uvFw = fwidth(surfUV);
    float uvRate = max(uvFw.x, uvFw.y);
    float macroFade = 1.0 - smoothstep(0.035, 0.18, uvRate);
    float microFade = 1.0 - smoothstep(0.008, 0.055, uvRate);
    float macroNoise = 0.60 * procValueNoise(surfUV * (isAsphalt ? 3.5 : 4.5)) + 0.40 * procValueNoise(surfUV * (isAsphalt ? 11.0 : 12.0));
    float fineNoise = 0.55 * procValueNoise(surfUV * (isAsphalt ? 56.0 : 34.0)) + 0.45 * procValueNoise(surfUV * (isAsphalt ? 128.0 : 72.0));

    // Subtle procedural detail modulation (100% UV-locked) adds crisp high-frequency asphalt
    // aggregate & concrete grit over low-res 2002 textures, fading cleanly into the distance.
    float detailAlbedo = 1.0;
    if (isAsphalt)
    {
        float aggregate = saturate(0.55 * macroNoise + 0.45 * fineNoise);
        float texVar = smoothstep(0.04, 0.30, texLuma);
        rough = lerp(0.24, 0.72, saturate(aggregate * 0.70 + texVar * 0.30));
        float wearMod = 1.0 + (macroNoise - 0.5) * 0.16 * macroFade;
        float gritMod = 1.0 + (fineNoise - 0.5) * 0.16 * microFade;
        detailAlbedo = wearMod * gritMod;
    }
    else if (isGlass && !isWater && rough <= 0.14)
    {
        // Showroom tile floor: dark grout seams drop to matte while polished tiles stay crisp.
        float groutMask = 1.0 - smoothstep(0.015, 0.075, texLuma);
        rough = lerp(max(rough, 0.05) + (macroNoise - 0.5) * 0.03 * microFade, 0.58, groutMask);
    }
    else if (!smoothSurface && metallic < 0.2)
    {
        rough = clamp(rough - 0.14 + (macroNoise - 0.5) * 0.20 * macroFade, 0.48, 0.90);
        detailAlbedo = 1.0 + (fineNoise - 0.5) * 0.11 * microFade;
    }

    // Mikkelsen texture-luminance relief + UV-locked procedural micro-grain normal perturbation.
    float3 N = N_flat;
    if (!smoothSurface)
    {
        float detailHeight = texLuma + (isAsphalt ? 0.28 : 0.16) * (fineNoise - 0.5) * microFade;
        float dLdx = ddx(detailHeight), dLdy = ddy(detailHeight);
        float bumpFade = (1.0 - smoothstep(20.0, 90.0, dist)) * smoothstep(0.04, 0.28, NoV_flat);
        if (bumpFade > 0.001)
        {
            float3 r1 = cross(dPdy, N_flat), r2 = cross(N_flat, dPdx);
            float det = dot(dPdx, r1);
            float absDet = abs(det);
            if (absDet > 1e-7)
            {
                float3 grad = (sign(det) / absDet) * (dLdx * r1 + dLdy * r2);
                float gMag = length(grad);
                if (gMag > 1e-5)
                {
                    float gBounded = gMag / (1.0 + gMag * 0.95);
                    float bumpStrength = (isAsphalt ? 0.55 : lerp(0.24, 0.36, saturate(rough))) * bumpFade;
                    N = unitVector(N_flat - (bumpStrength * gBounded / gMag) * grad);
                }
            }
        }
    }

    float NoV = max(dot(N, V), 0.001);
    float dielectricF0 = isWater ? 0.02037 : (isAsphalt ? 0.045 : 0.04);
    float bPeak = max(bakedLin.r, max(bakedLin.g, bakedLin.b));
    float3 metalF0 = bPeak > 0.015 ? clamp(bakedLin * max(1.0, 0.78 / bPeak), 0.14, 0.94) : float3(0.65, 0.68, 0.72);
    float3 F0 = lerp(float3(dielectricF0, dielectricF0, dielectricF0), metalF0, metallic);

    float bakedLuma = dot(bakedLin, float3(0.2126, 0.7152, 0.0722));
    float bakedVis = smoothstep(0.012, 0.10, bakedLuma);

    // Macro directional sun/sky sculptural relighting + micro-normal relief + GGX sun sheen.
    float3 relightTint = float3(1.0, 1.0, 1.0);
    float3 specAdd = 0;
#ifdef XBOX_STAGE_IBL_BOUND
    StageIblData stageIblData = getStageIblCached();
    bool hasStageIbl = stageIblValid(stageIblData);
    bool isNightStage = hasStageIbl && stageIblIsNight(stageIblData);
#else
    bool hasStageIbl = false;
    bool isNightStage = false;
#endif
    float3 worldUp = float3(0, 1, 0);
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        worldUp = stageIblData.viewUpEye;
    }
#endif
    float3 sunDirVec = eyePosition.xyz;
    float sunActive = eyePosition.w;
    // sceneAmbient carries Bank 0 scenery diffuse (rgb) and Bank 0 scenery_strength (a).
    float sceneryStrength = saturate(sceneAmbient.a);
    float3 sceneryDiffLin = decodeSRGBFast(sceneAmbient.rgb);
    float3 sunLin = sceneryDiffLin * sceneryStrength;
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        sunDirVec = stageIblData.sunEyeDir;
        sunActive = stageIblData.directShare;
        if (!isNightStage && stageIblData.sunStrength > 0.05)
        {
            sunLin = max(sunLin, stageIblData.sunDiffuseLin * stageIblData.sunStrength);
        }
    }
#endif
    if (sunActive > 0 && sceneryStrength > 0.005)
    {
        float3 L = unitVector(sunDirVec);
        float NoL_raw = dot(N_flat, L);
        float NoL_flat = saturate(NoL_raw);
        float NoL = saturate(dot(N, L));

        if (!smoothSurface)
        {
            // Give flat unlit track walls, barriers, curbs, and terrain unmistakable 3D directional
            // warm sunlight vs. cool sky-shaded faces instead of uniform 2002 flat vertex shading.
            float dirWeight = (isNightStage ? 0.15 : 1.0) * sceneryStrength * saturate(sunActive * 1.4);
            float upDot = dot(N_flat, worldUp);
            float verticalness = 1.0 - smoothstep(0.65, 0.94, abs(upDot));
            float sunWarmAmt = smoothstep(0.12, 0.82, NoL_flat) * lerp(0.14, 0.34, verticalness);
            float shadowCoolAmt = smoothstep(0.28, -0.42, NoL_raw) * lerp(0.12, 0.34, verticalness);
            float underRoof = smoothstep(-0.10, -0.75, upDot);

            float3 sunChroma = float3(1.10, 1.02, 0.88);
            float3 skyChroma = float3(0.76, 0.90, 1.24);
#ifdef XBOX_STAGE_IBL_BOUND
            if (hasStageIbl && stageIblData.liveValid > 0.05)
            {
                float sL = dot(stageIblData.sunDiffuseLin, float3(0.2126, 0.7152, 0.0722));
                if (sL > 0.01) sunChroma = clamp(stageIblData.sunDiffuseLin / sL, 0.80, 1.22) * float3(1.03, 1.01, 0.95);
                float zL = dot(stageIblData.skyZenith, float3(0.2126, 0.7152, 0.0722));
                if (zL > 0.01) skyChroma = clamp(stageIblData.skyZenith / zL, 0.72, 1.32) * float3(0.92, 0.98, 1.12);
            }
#endif
            float3 macroMod = lerp(float3(1.0, 1.0, 1.0), sunChroma * (1.0 + sunWarmAmt), dirWeight * saturate(NoL_flat * 1.20));
            macroMod *= lerp(float3(1.0, 1.0, 1.0), skyChroma * (1.0 - shadowCoolAmt), dirWeight * smoothstep(0.32, -0.35, NoL_raw));
            macroMod *= lerp(1.0, 0.72, underRoof * dirWeight);

            float reliefGain = (isAsphalt ? 0.95 : 0.72) * sceneryStrength;
            float microRelief = clamp(1.0 + reliefGain * (NoL - NoL_flat), 0.68, 1.32);
            relightTint = macroMod * microRelief * detailAlbedo;
        }

        if (NoL > 0)
        {
            float3 H = unitVector(V + L);
            float NoH = saturate(dot(N, H));
            float VoH = saturate(dot(V, H));
            float3 F = fresnel(VoH, F0);
            float specRough = isAsphalt ? max(rough * 0.82, 0.22) : rough;
            float specRoughAtten = smoothSurface ? 1.35 : (isAsphalt ? lerp(0.95, 1.85, pow(1.0 - NoV, 1.8)) : lerp(pow(1.0 - rough, 1.1), 1.0, metallic));
            float specEnergy = isAsphalt ? 4.00 : (smoothSurface ? 1.60 : 1.35);
            specAdd = microfacet(NoV, NoL, NoH, specRough) * F * NoL * 3.14159265359 * sunLin * specRoughAtten * specEnergy * lerp(0.18, 1.0, bakedVis);
        }
    }

    // Physical split-sum environment BRDF on geometric/perturbed normal:
    // Dry worn asphalt picks up sunlit grazing sky sheen ahead of the car; polished showroom
    // floors and glass gleam crisply; vertical rough barriers stay clean and matte.
    float3 envN = isAsphalt ? normalize(lerp(N_flat, N, 0.50)) : N_flat;
    float envNoV = max(dot(envN, V), 0.001);
    float3 envBrdf = envBrdfApprox(envNoV, rough, F0);
    float3 R = reflect(-V, envN);
    float3 envSky;
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        envSky = evalStageHemisphereIbl(stageIblData, R);
    }
    else
#endif
    {
        float up = saturate(R.y * 0.5 + 0.5);
        float3 skyBase = any(fogRgb > 0.02) ? decodeSRGBFast(fogRgb) : float3(0.45, 0.55, 0.72);
        float skyL = dot(skyBase, float3(0.2126, 0.7152, 0.0722));
        float3 skyNorm = skyL > 0.01 ? skyBase * clamp(0.68 / skyL, 0.7, 2.2) : float3(0.55, 0.62, 0.75);
        envSky = lerp(skyNorm * 0.20, skyNorm * 1.15, up * up);
    }

    float envScale;
    if (smoothSurface)
    {
        envScale = 1.45;
    }
    else if (isAsphalt)
    {
        // Grazing sky sheen across sunlit tarmac — crisp modern racing look without wet mirrors.
        float skyFacing = saturate(dot(N_flat, worldUp));
        float nightGate = isNightStage ? 0.16 : lerp(0.48, 1.0, sceneryStrength);
        float grazing = pow(1.0 - envNoV, 2.0);
        envScale = lerp(0.24, 1.30, grazing) * (1.0 - rough * 0.45) * bakedVis * skyFacing * nightGate;
    }
    else
    {
        float skyFacing = lerp(0.20, 1.0, saturate(dot(N_flat, worldUp) * 0.5 + 0.5));
        float nightGate = isNightStage ? 0.20 : lerp(0.45, 1.0, sceneryStrength);
        float roughDielectric = pow(1.0 - rough, 1.8) * 0.58;
        float roughMetal = pow(1.0 - rough, 1.5) * 0.78;
        envScale = lerp(roughDielectric, roughMetal, metallic) * bakedVis * skyFacing * nightGate;
    }

    float3 envSheen = envSky * envBrdf * envScale;
    float3 shadedLin = max(bakedLin * relightTint * (1.0 - metallic * 0.25) + envSheen + specAdd, 0);
    gPbrSpecOut = float4(max((envSheen + specAdd * 0.45) * distFade, 0), max(rough, 0.04));
    bool allowSsrUnlit = smoothSurface || (metallic > 0.5 && rough < 0.35);
    float ssrWeightUnlit = allowSsrUnlit ? saturate(max(envBrdf.r, max(envBrdf.g, envBrdf.b)) * envScale * distFade) : 0.0;
    gSsrSurfaceOut = float4(encodeOctNormal(N_flat), ssrWeightUnlit, max(rough, 0.04));
    return lerp(bakedLin, shadedLin, distFade);
}
#endif
