#include "microfacet.hlsli"

struct Light
{
    float4 ambient, diffuse, specular, direction, halfVector, position, attenuation;
};

Light loadLight(ByteAddressBuffer buf, uint idx)
{
    uint b = idx * 112u;
    Light l;
    l.ambient = asfloat(buf.Load4(b + 0u));
    l.diffuse = asfloat(buf.Load4(b + 16u));
    l.specular = asfloat(buf.Load4(b + 32u));
    l.direction = asfloat(buf.Load4(b + 48u));
    l.halfVector = asfloat(buf.Load4(b + 64u));
    l.position = asfloat(buf.Load4(b + 80u));
    l.attenuation = asfloat(buf.Load4(b + 96u));
    return l;
}

#ifdef XBOX_TEXTURE_TABLE
#include "xbox_draw_table.hlsli"
#ifdef XBOX_TRACK_LIGHTING
TextureCube<float4> stageEnvCube : register(t15, space2);
SamplerState stageEnvSampler : register(s15, space2);
ByteAddressBuffer drawTable : register(t16, space2);
ByteAddressBuffer drawLights : register(t17, space2);
ByteAddressBuffer stageIbl : register(t18, space2);
#include "xbox_stage_ibl.hlsli"
#define XBOX_STAGE_IBL_BOUND
#define XBOX_STAGE_ENV_CUBE_BOUND
#else
ByteAddressBuffer drawTable : register(t0, space0);
ByteAddressBuffer drawLights : register(t1, space0);
#endif
static DrawTableEntry dt;
#define XBOX_DT_BOUND
#elif defined(XBOX_REFLECTION_TABLE)
#include "xbox_draw_table.hlsli"
#ifdef XBOX_REFLECTION_MASK
ByteAddressBuffer drawTable : register(t4, space2);
ByteAddressBuffer drawLights : register(t5, space2);
ByteAddressBuffer stageIbl : register(t6, space2);
#else
ByteAddressBuffer drawTable : register(t3, space2);
ByteAddressBuffer drawLights : register(t4, space2);
ByteAddressBuffer stageIbl : register(t5, space2);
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
#define DRAW_LIGHT(i) loadLight(drawLights, dt.drawMeta.y + (i))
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

// Gently expand near-clipped 8-bit SDR highlights (sun disk, overhead lamps) into
// linear HDR without blowing up ordinary daytime skies or night scenes into mirror slabs.
float3 expandSdrEnv(float3 sdrRgb, float boost)
{
    float3 lin = decodeSRGBFast(sdrRgb);
    float luma = dot(lin, float3(0.2126, 0.7152, 0.0722));
    float hot = smoothstep(0.60, 1.0, luma);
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

// Resolve a smooth per-pixel shading normal without 180-degree flips on grazing curved silhouettes.
// Only genuinely back-facing double-sided triangles (normal opposite to geometric face normal) are
// inverted; smooth vertex normals that dip slightly past perpendicular to V bend gently toward V.
float3 smoothShadingNormal(float3 eyePos, float3 eyeNormal, float3 V)
{
    float3 N_geom = unitVector(cross(ddx(eyePos), ddy(eyePos)));
    bool hasGeom = dot(N_geom, N_geom) > 0.001;
    if (hasGeom && dot(N_geom, V) < 0.0) N_geom = -N_geom;
    float3 N = unitVector(eyeNormal);
    if (dot(N, N) < 0.001) return hasGeom ? N_geom : V;
    if (hasGeom && dot(N, N_geom) < -0.25) N = -N;
    float ndv = dot(N, V);
    if (ndv < 0.02) N = unitVector(N + (0.02 - ndv) * V);
    return N;
}

// Per-fragment optional HD PBR material maps populated by XBOX_TEXTURE_TABLE draws.
static bool gHasHdNormal = false;
static float2 gHdNormalXY = 0;
static float2 gHdUv = 0;
static bool gHasHdOrm = false;
static float3 gHdOrm = float3(1.0, 0.5, 0.0);

float3 applyHdNormalMap(float3 N_base, float3 eyePos, float3 V, float2 uv, float2 nxy, float strength)
{
    float3 dPdx = ddx(eyePos);
    float3 dPdy = ddy(eyePos);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);
    float det = duv1.x * duv2.y - duv1.y * duv2.x;
    if (abs(det) < 1e-10) return N_base;
    float invDet = 1.0 / det;
    float3 T = (dPdx * duv2.y - dPdy * duv1.y) * invDet;
    float3 B = (dPdy * duv1.x - dPdx * duv2.x) * invDet;
    T = T - N_base * dot(T, N_base);
    B = B - N_base * dot(B, N_base);
    float tLen2 = dot(T, T);
    float bLen2 = dot(B, B);
    if (tLen2 < 1e-10 || bLen2 < 1e-10) return N_base;
    T *= rsqrt(tLen2);
    B *= rsqrt(bLen2);
    // DirectX (+Y down) tangent normal maps: +X aligns with +U (T), +Y aligns with +V (B).
    float2 xy = nxy * strength;
    float nz = sqrt(saturate(1.0 - dot(nxy, nxy)));
    float3 N_out = unitVector(T * xy.x + B * xy.y + N_base * max(nz, 0.05));
    float ndv = dot(N_out, V);
    if (ndv < 0.02) N_out = unitVector(N_out + (0.02 - ndv) * V);
    return N_out;
}

// Fragment-stage physically based lighting in linear light.
// lightingOptions.x bits: 32 = per-pixel lit PBR, 64 = wheel atlas split,
// 128 = unlit track specular, 256 = glass, 512 = water, 1024 = asphalt, 2048 = lit scenery.
float3 pbrShadeLit(float3 eyePos, float3 eyeNormal, float4 vColor, float4 vSecondary,
                   float3 texRgb, bool hasTex, float3 envCube, float3 hiCube, bool hasEnv,
                   float envMask, float3 fogRgb, out float outAlpha)
{
    float3 V = unitVector(-eyePos);
    float3 N = smoothShadingNormal(eyePos, eyeNormal, V);
    if (gHasHdNormal)
    {
        N = applyHdNormalMap(N, eyePos, V, gHdUv, gHdNormalXY, 0.85);
    }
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
    float clearCoat = hasEnv ? pbr.z * lerp(0.65, 1.0, envMask) : pbr.z * envMask;
    float coatRough = min(pbr.w, 0.075);
    if (gHasHdOrm)
    {
        rough = clamp(gHdOrm.g, 0.06, 0.96);
        metallic = saturate(gHdOrm.b);
        if (isWheelAtlas || (rough > 0.45 && metallic < 0.1))
            clearCoat = 0.0;
    }
    else if (isWheelAtlas && hasTex)
    {
        float wheelLuma = dot(texLin, float3(0.2126, 0.7152, 0.0722));
        float metalMask = smoothstep(0.035, 0.22, wheelLuma);
        // Painted/machined alloy rims retain bright metallic-silver scatter while rubber tread stays deep matte.
        metallic = metalMask * 0.75;
        rough = lerp(0.88, 0.24, metalMask);
        clearCoat = metalMask * 0.35;
        coatRough = 0.10;
    }
    else if (hasTex && metallic > 0.01)
    {
        // Textured metallic car assets (emblems, wheels, grilles, exhausts) mix bright metal with
        // dark non-metallic backing, lug wells, or recessed voids; keep dark pixels matte dielectric.
        float texLuma = dot(texLin, float3(0.2126, 0.7152, 0.0722));
        float texMetalMask = smoothstep(0.025, 0.18, texLuma);
        metallic *= texMetalMask;
        rough = lerp(max(rough, 0.72), rough, texMetalMask);
    }
    else if (hasEnv && !isScenery && !isGlass && !isWater && clearCoat <= 0.05 && metallic < 0.15 && rough > 0.35)
    {
        // Cubemapped car parts without an explicit reflection role (e.g. showroom alloy wheels,
        // chrome trim, headlamp reflectors) still carry authored cubemap reflections on Xbox.
        float texLuma = hasTex ? dot(texLin, float3(0.2126, 0.7152, 0.0722)) : 1.0;
        float texMetalMask = hasTex ? smoothstep(0.03, 0.22, texLuma) : 1.0;
        metallic = max(metallic, 0.65 * texMetalMask * saturate(envMask));
        rough = lerp(rough, min(rough, 0.22), texMetalMask);
    }
    if (!hasEnv && hasTex && metallic > 0.01)
    {
        // Without a 360-degree cubemap, razor-sharp mirror roughness hides direct highlights on flat faces.
        rough = max(rough, 0.22);
    }
    {
        float rC = clamp(rough, 0.05, 0.96);
        float r2 = rC * rC;
        rough = sqrt(sqrt(saturate(r2 * r2 + aaKernel)));
        if (clearCoat > 0.001)
        {
            float crC = clamp(coatRough, 0.04, 0.7);
            float cr2 = crC * crC;
            coatRough = sqrt(sqrt(saturate(cr2 * cr2 + aaKernel)));
        }
    }

    uint sources = lightingOptions.z;
    uint e = sources & 3u, a = (sources >> 2) & 3u, d = (sources >> 4) & 3u;
    float3 vertAmbSrgb = saturate(a == 1u ? vColor.rgb : a == 2u ? vSecondary.rgb : 1);
    float3 vertDiff = decodeSRGBFast(saturate(d == 1u ? vColor.rgb : d == 2u ? vSecondary.rgb : 1));
#ifdef XBOX_REFLECTION_TABLE
    float4 matParam = dt.material;
#else
    float4 matParam = material;
#endif
    // Accumulate ambient in sRGB before decoding so multi-light scenes preserve authored Xbox ambient energy,
    // and keep self-emissive light separate so PBR shading never darkens glowing surfaces.
    float3 totalAmbSrgb = max(sceneAmbient.rgb, 0);
    float3 emissiveSrgb = 0;
    if (e != 0u && a != 0u)
    {
        emissiveSrgb = saturate(e == 1u ? vColor.rgb : e == 2u ? vSecondary.rgb : 1);
        totalAmbSrgb = vertAmbSrgb * max(matParam.rgb, 0);
    }
    else if (e != 0u)
    {
        emissiveSrgb = saturate(e == 1u ? vColor.rgb : e == 2u ? vSecondary.rgb : 1) * max(matParam.rgb, 0);
    }
    else if (a != 0u)
    {
        totalAmbSrgb += vertAmbSrgb * max(matParam.rgb, 0);
    }
    else
    {
        // When e == 0 && a == 0, CPU splits material.Emissive into matParam.rgb for PBR draws.
        emissiveSrgb = max(matParam.rgb, 0);
    }
    outAlpha = saturate(d != 0u ? (d == 1u ? vColor.a : vSecondary.a) : matParam.a);

    // Recover linear surface hue for conductor F0 (Xbox premultiplies material.Diffuse into lights when d == 0).
    float dielectricF0 = isWater ? 0.02037 : 0.04;
    float3 paintFlakeF0 = float3(dielectricF0, dielectricF0, dielectricF0);
    if (metallic > 0.001 || clearCoat > 0.001)
    {
        float3 surfaceColor = texLin * vertDiff;
        if (!hasTex && d == 0u && lightingOptions.w > 0u)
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
        float scPeak = max(surfaceColor.r, max(surfaceColor.g, surfaceColor.b));
        // Preserve authored texture contrast on textured metals; only lift untextured chrome bumpers/trim.
        float3 metalF0 = hasTex
            ? clamp(surfaceColor, 0.04, 0.96)
            : (scPeak > 0.015 ? clamp(surfaceColor * max(1.0, 0.78 / scPeak), 0.10, 0.96)
                              : (hasEnv ? float3(0.76, 0.78, 0.82) : float3(0.04, 0.04, 0.04)));
        float3 F0 = lerp(float3(dielectricF0, dielectricF0, dielectricF0), metalF0, metallic);
        // Metallic-flake automotive paint basecoat tint for clearcoated car bodies.
        paintFlakeF0 = lerp(F0, max(surfaceColor * 0.35, float3(0.05, 0.05, 0.05)), clearCoat * (1.0 - metallic) * 0.35);
    }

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
    // while car diffuse drops 5-10x at night; scale course environment & SSR reflections
    // with daylight energy so night cars keep natural dark lacquer instead of chrome mirrors.
#ifdef XBOX_STAGE_IBL_BOUND
    float sunStrS1 = sqrt(max(stageIblData.sunStrength, 0.0));
    float courseEnvScale = isCourseStage
        ? (isNightCourse ? 0.52 : lerp(0.55, 1.0, sunStrS1 * sqrt(sunStrS1)))
        : 1.0;
    float envHotBoost = isCourseStage
        ? (isNightCourse ? 0.20 : lerp(0.15, 0.55, stageIblData.sunStrength))
        : 1.75;
    float hiEnvScale = isCourseStage
        ? (isNightCourse ? 0.42 : lerp(0.45, 1.0, stageIblData.sunStrength))
        : 1.0;
#else
    float courseEnvScale = 1.0;
    float envHotBoost = 1.75;
    float hiEnvScale = 1.0;
#endif

    float3 envBaseLin = hasEnv ? decodeSRGBFast(envCube) : 0;
    float3 baseAmbGuess = decodeSRGBFast(totalAmbSrgb);
    float envLuma = hasEnv ? dot(envBaseLin, float3(0.2126, 0.7152, 0.0722))
                           : dot(baseAmbGuess, float3(0.2126, 0.7152, 0.0722));
    float envHot = hasEnv ? smoothstep(isCourseStage ? 0.60 : 0.42, 1.0, envLuma) : 0.0;
    float3 envLin = hasEnv ? envBaseLin * (1.0 + envHotBoost * envHot * envHot) : 0;
    float3 directDiffuse = 0, directSpec = 0;
    float3 peakRawDiffLin = 0;
    float peakRawDiffMax = 0;
    float diffMetallic = hasEnv ? metallic : metallic * (hasTex ? 0.50 : 0.70);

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

        totalAmbSrgb += attenuation * max(light.ambient.rgb, 0) * vertAmbSrgb;

        float3 rawDiffLin = decodeSRGBFast(light.diffuse.rgb);
        float rawDiffMax = max(rawDiffLin.r, max(rawDiffLin.g, rawDiffLin.b));
        if (!positional && rawDiffMax > peakRawDiffMax)
        {
            peakRawDiffMax = rawDiffMax;
            peakRawDiffLin = rawDiffLin;
        }

        float NoL = saturate(dot(N, L));
        if (NoL > 0.0)
        {
            float3 lightDiffLin = rawDiffLin * vertDiff * texLin;
            float3 authSpecLin = decodeSRGBFast(light.specular.rgb);
            float authSpecMax = max(authSpecLin.r, max(authSpecLin.g, authSpecLin.b));
            float3 specLight;
            // Pitch-black shadow/interior void materials (zero diffuse, zero specular, no clearcoat, no cubemap)
            // must not invent a bright synthetic specular floor.
            if (rawDiffMax < 0.005 && authSpecMax < 0.005 && clearCoat < 0.01 && !hasEnv)
            {
                specLight = 0;
            }
#ifdef XBOX_STAGE_IBL_BOUND
            else if (isScenery)
            {
                // Lit track scenery uses Bank 0 lights directly; never inject Bank 1 car sun specular.
                specLight = max(authSpecLin * 1.4, rawDiffLin * 0.65);
            }
            else if (!positional && i == 0u && hasStageIbl)
            {
                // Use authoritative un-premultiplied stage sun specular/diffuse so dark car paint
                // or night courses never get a fake bright warm-yellow specular floor.
                float3 stageSpecBase = max(stageIblData.sunSpecularLin, stageIblData.sunDiffuseLin * 0.72);
                float stageScale = lerp(isNightCourse ? 0.28 : 0.35, 1.45, stageIblData.sunStrength);
                specLight = max(authSpecLin * 1.8, stageSpecBase * stageScale);
            }
            else
#else
            else
#endif
            {
                float sunScale = (!positional && i == 0u) ? clamp(max(rawDiffMax * 1.4, envLuma * 2.2), 0.45, 2.4) : rawDiffMax * 0.7;
                specLight = isScenery ? max(authSpecLin * 1.4, rawDiffLin * 0.65) : max(authSpecLin * 1.8, float3(1.0, 0.95, 0.88) * sunScale * 1.45);
            }

            float3 H = unitVector(V + L);
            float NoH = saturate(dot(N, H));
            float VoH = saturate(dot(V, H));
            float3 F = fresnel(VoH, paintFlakeF0);
            float coatF = clearCoat > 0.001 ? (clearCoat * fresnel(VoH, 0.04).r) : 0.0;
            float coatTrans = (1.0 - coatF) * (1.0 - coatF);

            // Preserve rich diffuse contrast in linear light; non-cubemapped metals retain readable diffuse fill.
            directDiffuse += attenuation * lightDiffLin * (isScenery ? 1.0 : 1.25) * (1.0 - diffMetallic) * (1.0 - F) * coatTrans * NoL;
            float3 lobe = microfacet(NoV, NoL, NoH, rough) * F * coatTrans;
            if (coatF > 0.0) lobe += microfacet(NoV, NoL, NoH, coatRough) * coatF * 1.35;
            directSpec += attenuation * lobe * NoL * 3.14159265359 * specLight;
        }
    }

    float3 totalAmbLin = decodeSRGBFast(totalAmbSrgb) * texLin;
    float3 emissiveLin = decodeSRGBFast(emissiveSrgb) * texLin;

    // Split-sum environment BRDF for basecoat/metal and automotive clearcoat (physical polyurethane IOR ~1.5 => F0 = 0.04).
    float3 baseBrdf = envBrdfApprox(NoV, rough, paintFlakeF0);
    float coatBrdf = clearCoat > 0.001 ? (clearCoat * envBrdfApprox(NoV, coatRough, float3(0.04, 0.04, 0.04)).r) : 0.0;
    float coatTrans_v = 1.0 - coatBrdf;

    // Hemisphere sky/horizon/ground IBL irradiance driven by live GPU stageIbl & true world-up.
    float3 R = reflect(-V, N);
    float3 hemiSpecIbl;
    float3 diffuseIblMod;
    float3 hemiIrradiance = 0;
    float nUpFactor = 0.5;
    float sceneLightScale;
    float3 worldUpVec = float3(0, 1, 0);
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        worldUpVec = stageIblData.viewUpEye;
        nUpFactor = saturate(dot(N, worldUpVec) * 0.5 + 0.5);
        float3 nSky = evalStageHemisphereIbl(stageIblData, N);
        float nSkyL = dot(nSky, float3(0.2126, 0.7152, 0.0722));
        float3 skyChroma = nSkyL > 0.008 ? clamp(nSky / nSkyL, 0.72, 1.35) : float3(1.0, 1.0, 1.0);
        // Upward-facing surfaces catch live sky hue & brightness; downward surfaces fall into ground bounce.
        diffuseIblMod = isScenery
            ? lerp(0.86, 1.12, smoothstep(0.15, 0.85, nUpFactor)) * lerp(float3(1, 1, 1), skyChroma, 0.18 * stageIblData.liveValid)
            : lerp(0.72, 1.24, smoothstep(0.15, 0.85, nUpFactor)) * lerp(float3(1, 1, 1), skyChroma, 0.25 * stageIblData.liveValid);
        hemiIrradiance = nSky;
        hemiSpecIbl = evalStageHemisphereIbl(stageIblData, R);
        if (!hasEnv && metallic > 0.1)
            hemiSpecIbl = lerp(hemiSpecIbl, max(hemiSpecIbl, nSky), 0.35 * metallic);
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
        nUpFactor = saturate(N.y * 0.5 + 0.5);
        diffuseIblMod = isScenery ? float3(1, 1, 1) : lerp(0.72, 1.24, smoothstep(0.15, 0.85, nUpFactor));
        hemiIrradiance = lerp(groundTint, skyTint, smoothstep(0.15, 0.85, nUpFactor));
        float rUp = saturate(R.y * 0.5 + 0.5);
        hemiSpecIbl = lerp(groundTint, lerp(horizonBand, skyTint * 1.15, smoothstep(0.45, 0.95, rUp)), smoothstep(0.22, 0.52, rUp));
        sceneLightScale = clamp(max(envLuma * 1.8, 0.50), 0.35, 1.0);
    }
    float baseReflOcc = max(baseBrdf.r, max(baseBrdf.g, baseBrdf.b)) * (1.0 - clearCoat * 0.85);
    float ambMetalKeep = hasEnv ? lerp(1.0, 0.35, metallic) : lerp(1.0, 0.60, diffMetallic);
    float ambOcc = hasEnv ? baseReflOcc : baseReflOcc * 0.40;
    float3 ambientDiffuse = totalAmbLin * diffuseIblMod * ambMetalKeep * (1.0 - ambOcc) * coatTrans_v;

    // Recover true diffuse surface albedo so physical hemisphere sky IBL fills starved
    // night/shadowed surfaces without turning intentionally black voids or tires gray.
    float3 albedoEst = texLin * vertDiff;
    if (!hasTex && d == 0u)
    {
        float3 ambGuess = decodeSRGBFast(totalAmbSrgb);
#ifdef XBOX_STAGE_IBL_BOUND
        float sunRefPeak = hasStageIbl ? max(stageIblData.sunDiffuseLin.r, max(stageIblData.sunDiffuseLin.g, stageIblData.sunDiffuseLin.b)) : 0.0;
        if (sunRefPeak > 0.015 && peakRawDiffMax > 0.002)
            albedoEst = clamp(peakRawDiffLin / sunRefPeak, 0.0, 0.90);
        else
            albedoEst = clamp(max(peakRawDiffLin, ambGuess) * 2.2, 0.0, 0.78);
#else
        albedoEst = clamp(max(peakRawDiffLin, ambGuess) * 2.2, 0.0, 0.78);
#endif
    }
    float3 hemiDiffFloor = 0;
    if (isNightCourse)
    {
        // Moonlit / floodlit stadium sky dome provides soft cool-neutral hemisphere irradiance
        // so night cars and shadowed grandstands retain readable 3D form and color instead of black voids.
        float3 nightSkyMin = lerp(float3(0.022, 0.026, 0.036), float3(0.062, 0.074, 0.102), smoothstep(0.12, 0.88, nUpFactor));
        float3 nightIrr = max(hemiIrradiance * 0.48, nightSkyMin) * (isScenery ? 0.70 : 1.0);
        hemiDiffFloor = albedoEst * nightIrr * ambMetalKeep * (1.0 - ambOcc) * coatTrans_v;
        ambientDiffuse = max(ambientDiffuse, hemiDiffFloor) + hemiDiffFloor * 0.25;
    }
    else
    {
        // Subtle sky-hemisphere diffuse bounce prevents shadowed car sides on sunset/garage stages from crushing.
        float bounceScale = isScenery ? 0.05 : 0.12;
        hemiDiffFloor = albedoEst * hemiIrradiance * bounceScale * ambMetalKeep * (1.0 - ambOcc) * coatTrans_v;
        ambientDiffuse = max(ambientDiffuse, hemiDiffFloor);
    }

    float3 envRefl = 0;
    float3 ssrWeightRgb = 0;
    if (hasEnv)
    {
        float3 hiLin = decodeSRGBFast(hiCube);
        bool coatedPaint = clearCoat > 0.05 && metallic < 0.5 && !isGlass;
        if (coatedPaint)
        {
            // Automotive clearcoat: physical dielectric Fresnel curve scaled by stage illumination,
            // plus metallic-flake basecoat sheen and studio softbox highlights from the authored cubemaps.
            float sharpCoatW = isCourseStage
                ? saturate(coatBrdf * 1.45 * courseEnvScale)
                : saturate((coatBrdf * 2.15 + clearCoat * 0.09) * courseEnvScale);
            float3 coatRefl = envLin * sharpCoatW;
            float3 softBaseIbl = hasStageIbl ? hemiSpecIbl : hemiSpecIbl * max(envLuma * 1.4, 0.25);
            float3 baseEnv = lerp(softBaseIbl, envLin, isCourseStage ? 0.42 : 0.72);
            float3 baseRefl = baseEnv * baseBrdf * coatTrans_v * lerp(isCourseStage ? 0.42 : 0.68, 0.14, rough) * envMask * lerp(0.35, 1.0, courseEnvScale);
            // Specular highlight cubemap accent for studio lamps / sky glints on lacquer.
            float hiFloor = clearCoat * (isCourseStage ? 0.10 : 0.28) * hiEnvScale;
            float3 hiRefl = hiLin * (sharpCoatW * (isCourseStage ? 0.70 : 0.90) + hiFloor) * hiEnvScale;
            envRefl = baseRefl + coatRefl + hiRefl;
            ssrWeightRgb = float3(sharpCoatW, sharpCoatW, sharpCoatW);
            if (!isCourseStage)
            {
                // Conserve energy under stronger showroom clearcoat so dark floor/wall reflections deepen lacquer contrast.
                float coatDiffKeep = 1.0 - sharpCoatW * 0.45;
                ambientDiffuse *= coatDiffKeep;
                directDiffuse *= coatDiffKeep;
            }
        }
        else
        {
            // Bare metal / chrome / glass / trim: sharp cubemap fades smoothly into hemisphere IBL with roughness.
            float nonPaintScale = isCourseStage
                ? (isNightCourse ? (metallic > 0.5 ? 0.58 : 0.44) : lerp(0.55, 1.0, courseEnvScale))
                : 1.0;
            float roughBlend = saturate(rough * rough * 1.4);
            float3 baseIbl = lerp(envLin, hemiSpecIbl * max(envLuma * 1.5, hasStageIbl ? 0.25 : 0.35), roughBlend);
            float baseEnvStrength = lerp(1.0, 0.35, rough * rough) * envMask * (isGlass ? 1.25 : 1.0) * nonPaintScale;
            float3 baseRefl = baseIbl * baseBrdf * coatTrans_v * baseEnvStrength;
            float3 coatRefl = envLin * coatBrdf * nonPaintScale;
            float3 hiRefl = hiLin * (baseBrdf * coatTrans_v * baseEnvStrength * 0.45 + coatBrdf * 0.45 * nonPaintScale) * (isGlass ? 0.85 : 0.55) * hiEnvScale;
            envRefl = baseRefl + coatRefl + hiRefl;
            ssrWeightRgb = saturate(baseBrdf * coatTrans_v * baseEnvStrength * (1.0 - roughBlend) + coatBrdf * nonPaintScale);
        }
    }
    else
    {
        // Live 360-degree stage environment cubemap blended smoothly into prefiltered hemisphere IBL
        // by roughness: non-cubemapped car parts (AI LODs, wheels, trim, vents) and reflective lit
        // scenery (glass, metal, painted structures) receive crisp world reflections matching the
        // player car while rough matte surfaces (asphalt, concrete, rubber) stay naturally matte.
        float3 specEnv = hemiSpecIbl;
#ifdef XBOX_STAGE_ENV_CUBE_BOUND
        if (hasStageIbl && stageIblData.hasEnvCube > 0.5)
        {
            float3 cubeDirW = eyeDirToWorldCube(stageIblData, R);
            float3 stageCubeRaw = decodeSRGBFast(saturate(stageEnvCube.SampleLevel(stageEnvSampler, cubeDirW, 0).rgb));
            float stageCubeLuma = dot(stageCubeRaw, float3(0.2126, 0.7152, 0.0722));
            float stageCubeHot = smoothstep(0.60, 1.0, stageCubeLuma);
            float3 stageCubeLin = stageCubeRaw * (1.0 + envHotBoost * stageCubeHot * stageCubeHot) * courseEnvScale;
            float cubeRoughBlend = saturate(rough * rough * 1.4);
            specEnv = lerp(stageCubeLin, hemiSpecIbl, cubeRoughBlend);
        }
#endif
        float roughAtten = pow(1.0 - saturate(rough), 1.8);
        float iblScale = hasStageIbl ? ((!isScenery && isNightCourse) ? 0.55 : 1.0) : sceneLightScale;
        if (isScenery && !isGlass && !isWater)
        {
            float localLit = dot(totalAmbLin + directDiffuse, float3(0.2126, 0.7152, 0.0722));
            float skyVis = smoothstep(0.006, 0.08, localLit) * lerp(0.32, 1.0, saturate(dot(N, worldUpVec) * 0.5 + 0.5));
#ifdef XBOX_STAGE_IBL_BOUND
            float stageGate = hasStageIbl ? (isNightCourse ? 0.25 : lerp(0.45, 0.90, stageIblData.sunStrength)) : 0.65;
#else
            float stageGate = 0.65;
#endif
            iblScale *= skyVis * stageGate;
        }
        float baseEnvStrength = (isScenery && metallic < 0.2 && !isGlass && !isWater)
            ? lerp(0.02, 0.72, roughAtten) * iblScale
            : lerp(0.03, 0.95, roughAtten) * iblScale;
        float3 baseW = baseBrdf * coatTrans_v * baseEnvStrength;
        float coatW = coatBrdf * iblScale;
        envRefl = specEnv * (baseW + coatW);
        float ssrRoughKeep = 1.0 - saturate(rough * rough * 1.4);
        ssrWeightRgb = baseW * ssrRoughKeep + coatW;
    }

    float3 totalLin = max(ambientDiffuse + directDiffuse + envRefl + directSpec + emissiveLin, 0);
    float specRough = max(lerp(rough, coatRough, clearCoat * 0.6), 0.04);
    gPbrSpecOut = float4(max(envRefl, 0), specRough);

    float ssrWeight = saturate(max(ssrWeightRgb.r, max(ssrWeightRgb.g, ssrWeightRgb.b)));
    float ssrRough = clearCoat > 0.35 ? coatRough : lerp(rough, coatRough, saturate(clearCoat * 0.85));
    gSsrSurfaceOut = float4(encodeOctNormal(N), ssrWeight, max(ssrRough, 0.02));
    return totalLin;
}

// Preserves baked diffuse lighting on unlit course surfaces while adding subtle bounded
// micro-normal relief, physically rough GGX sun response, and energy-conserving IBL/SSR
// only where the material roughness and surface visibility physically warrant it.
float3 pbrShadeUnlit(float3 eyePos, float3 baseRgb, float3 texRgb, float3 fogRgb)
{
    float3 bakedLin = decodeSRGBFast(baseRgb);
    float dist = length(eyePos);
    // Smoothly fade out toward distant scenery so skybox domes and horizon backdrops stay untouched.
    float distFade = 1.0 - smoothstep(110.0, 240.0, dist);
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
    bool polishedFloor = !smoothSurface && pbr.z > 0.05;
    float rough = clamp(gHasHdOrm ? gHdOrm.g : pbr.x, 0.06, 0.96);
    float metallic = gHasHdOrm ? saturate(gHdOrm.b) : pbr.y;

    float NoV_flat = max(dot(N_flat, V), 0.001);

    // Use authored HD tangent normal map when bound; otherwise bounded Mikkelsen luminance relief.
    float3 N = N_flat;
    if (gHasHdNormal && !smoothSurface)
    {
        float nFade = 1.0 - smoothstep(35.0, 120.0, dist);
        float nStrength = (polishedFloor ? 0.65 : isAsphalt ? 0.55 : 0.75) * nFade;
        if (nStrength > 0.01)
            N = applyHdNormalMap(N_flat, eyePos, V, gHdUv, gHdNormalXY, nStrength);
    }
    else if (!smoothSurface && !polishedFloor)
    {
        float bumpFade = (1.0 - smoothstep(12.0, 55.0, dist)) * smoothstep(0.08, 0.35, NoV_flat);
        if (bumpFade > 0.001)
        {
            float3 texSat = saturate(texRgb);
            float texLuma = dot(texSat * texSat, float3(0.2126, 0.7152, 0.0722));
            float dLdx = ddx(texLuma), dLdy = ddy(texLuma);
            float3 r1 = cross(dPdy, N_flat), r2 = cross(N_flat, dPdx);
            float det = dot(dPdx, r1);
            float absDet = abs(det);
            if (absDet > 1e-7)
            {
                float3 grad = (sign(det) / absDet) * (dLdx * r1 + dLdy * r2);
                float gMag = length(grad);
                if (gMag > 1e-5)
                {
                    float gBounded = gMag / (1.0 + gMag * 1.5);
                    float bumpStrength = (isAsphalt ? 0.14 : lerp(0.08, 0.14, saturate(rough))) * bumpFade;
                    N = unitVector(N_flat - (bumpStrength * gBounded / gMag) * grad);
                }
            }
        }
    }

    float NoV = max(dot(N, V), 0.001);
    float dielectricF0 = isWater ? 0.02037 : 0.04;
    float3 metalF0 = clamp(bakedLin, 0.04, 0.94);
    float3 F0 = lerp(float3(dielectricF0, dielectricF0, dielectricF0), metalF0, metallic);

    float bakedLuma = dot(bakedLin, float3(0.2126, 0.7152, 0.0722));
    float bakedVis = smoothstep(0.015, 0.12, bakedLuma);

    // Directional sun micro-normal shading relief + GGX specular from Bank 0 scenery lighting.
    float microRelief = 1.0;
    float3 specAdd = 0;
#ifdef XBOX_STAGE_IBL_BOUND
    StageIblData stageIblData = getStageIblCached();
    bool hasStageIbl = stageIblValid(stageIblData);
    bool isNightStage = hasStageIbl && stageIblIsCourse(stageIblData) && stageIblIsNight(stageIblData);
#else
    bool hasStageIbl = false;
    bool isNightStage = false;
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
    }
#endif
    if (sunActive > 0 && sceneryStrength > 0.005)
    {
        float3 L = unitVector(sunDirVec);
        float NoL_flat = saturate(dot(N_flat, L));
        float NoL = saturate(dot(N, L));
        if (!smoothSurface)
        {
            float reliefGain = (isAsphalt ? 0.45 : 0.35) * sceneryStrength;
            microRelief = clamp(1.0 + reliefGain * (NoL - NoL_flat), 0.88, 1.12);
        }

        if (NoL > 0)
        {
            float3 H = unitVector(V + L);
            float NoH = saturate(dot(N, H));
            float VoH = saturate(dot(V, H));
            float3 F = fresnel(VoH, F0);
            float omr = max(1.0 - rough, 1e-4);
            float specRoughAtten = smoothSurface ? 1.0 : lerp(omr * sqrt(sqrt(omr)), 1.0, metallic);
            specAdd = microfacet(NoV, NoL, NoH, rough) * F * NoL * 3.14159265359 * sunLin * specRoughAtten * lerp(0.15, 1.0, bakedVis);
        }
    }

    // Physical split-sum environment BRDF on smooth geometric normal N_flat (or HD normal N when bound).
    // Baked unlit Xbox surfaces already contain diffuse sky ambient, so matte dielectrics
    // (dry asphalt rough=0.94, concrete 0.85, stone 0.82) attenuate strongly with roughness
    // and stay dark under shadowed overhangs or at night; glass, water, and polished floors gleam.
    float3 N_env = gHasHdNormal ? N : N_flat;
    float NoV_env = gHasHdNormal ? NoV : NoV_flat;
    float3 envBrdf = envBrdfApprox(NoV_env, rough, F0);
    float3 R = reflect(-V, N_env);
    float3 envSky;
    float3 worldUp = float3(0, 1, 0);
#ifdef XBOX_STAGE_IBL_BOUND
    if (hasStageIbl)
    {
        worldUp = stageIblData.viewUpEye;
        envSky = evalStageHemisphereIbl(stageIblData, R);
#ifdef XBOX_STAGE_ENV_CUBE_BOUND
        if (stageIblData.hasEnvCube > 0.5)
        {
            float3 cubeDirW = eyeDirToWorldCube(stageIblData, R);
            float3 stageCubeRaw = decodeSRGBFast(saturate(stageEnvCube.SampleLevel(stageEnvSampler, cubeDirW, 0).rgb));
            float stageCubeLuma = dot(stageCubeRaw, float3(0.2126, 0.7152, 0.0722));
            float stageCubeHot = smoothstep(0.60, 1.0, stageCubeLuma);
            float unlitHotBoost = isNightStage ? 0.20 : lerp(0.15, 0.55, stageIblData.sunStrength);
            float unlitCubeScale = isNightStage ? 0.52 : lerp(0.55, 1.0, sqrt(max(stageIblData.sunStrength, 0.0)));
            float3 stageCubeLin = stageCubeRaw * (1.0 + unlitHotBoost * stageCubeHot * stageCubeHot) * unlitCubeScale;
            float cubeRoughBlend = saturate(rough * rough * 1.4);
            envSky = lerp(stageCubeLin, envSky, cubeRoughBlend);
        }
#endif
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
        envScale = 1.25;
    }
    else if (polishedFloor)
    {
        envScale = saturate(pbr.z);
    }
    else
    {
        float skyFacing = lerp(0.20, 1.0, saturate(dot(N_flat, worldUp) * 0.5 + 0.5));
        float nightGate = isNightStage ? 0.35 : lerp(0.45, 1.0, sceneryStrength);
        float oneMinusR = max(1.0 - rough, 1e-4);
        float omrSqrt = sqrt(oneMinusR);
        float omr22 = oneMinusR * oneMinusR * sqrt(omrSqrt);
        float roughFactor = metallic > 0.001
            ? lerp(omr22 * 0.55, (oneMinusR * omrSqrt) * 0.70, metallic)
            : (omr22 * 0.55);
        float unlitVis = isNightStage ? smoothstep(0.003, 0.05, bakedLuma) : bakedVis;
        envScale = roughFactor * unlitVis * skyFacing * nightGate;
    }

    // Subtle texture-respecting moonlit hemisphere fill on starved night track walls/grandstands
    // so painted sponsor boards, fences, and shadowed terrain retain legible form instead of crushing to pure black.
    float3 nightAmbFill = 0;
    if (isNightStage)
    {
        float3 texLinUnlit = decodeSRGBFast(saturate(texRgb));
        float nUpUnlit = saturate(dot(N_flat, worldUp) * 0.5 + 0.5);
        float3 nightSkyUnlit = lerp(float3(0.011, 0.014, 0.020), float3(0.028, 0.035, 0.050), smoothstep(0.15, 0.85, nUpUnlit));
#ifdef XBOX_STAGE_IBL_BOUND
        if (hasStageIbl)
            nightSkyUnlit = max(nightSkyUnlit, evalStageHemisphereIbl(stageIblData, N_flat) * 0.28);
#endif
        float starveMask = smoothstep(0.0003, 0.0035, bakedLuma) * (1.0 - smoothstep(0.025, 0.085, bakedLuma));
        nightAmbFill = texLinUnlit * nightSkyUnlit * 0.72 * starveMask * (1.0 - metallic * 0.30);
    }

    float3 envSheen = envSky * envBrdf * envScale;
    float3 shadedLin = max((bakedLin + nightAmbFill) * microRelief * (1.0 - metallic * 0.25) + envSheen + specAdd, 0);
    gPbrSpecOut = float4(max((envSheen + specAdd * 0.35) * distFade, 0), max(rough, 0.04));
    bool allowSsrUnlit = smoothSurface || polishedFloor || (rough < 0.48);
    float ssrWeightUnlit = allowSsrUnlit ? saturate(max(envBrdf.r, max(envBrdf.g, envBrdf.b)) * envScale * distFade) : 0.0;
    // Negative alpha distinguishes flat unlit baked geometry from positive smooth lit vertex normals
    // for downstream shadow/AO passes while SSR uses abs(alpha) as roughness.
    gSsrSurfaceOut = float4(encodeOctNormal(gHasHdNormal ? N : N_flat), ssrWeightUnlit, -max(rough, 0.04));
    return lerp(bakedLin, shadedLin, distFade);
}
#endif
