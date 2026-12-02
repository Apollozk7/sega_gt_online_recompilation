#include "srgb.hlsli"
#include "xbox_stage_ibl.hlsli"

Texture2D<float4> scene : register(t0, space2);
Texture2D<float> sceneDepth : register(t1, space2);
Texture2D<float4> surfaces : register(t2, space2);
Texture2D<float> headlightShadow : register(t3, space2);
Texture2D<float4> pbrSpec : register(t4, space2);
StructuredBuffer<float4> stageIbl : register(t5, space2);

SamplerState sceneSampler : register(s0, space2);
SamplerState depthSampler : register(s1, space2);
SamplerState surfaceSampler : register(s2, space2);
SamplerComparisonState headlightSampler : register(s3, space2);
SamplerState pbrSpecSampler : register(s4, space2);

cbuffer Settings : register(b0, space3)
{
    float4 options;      // x: beamScale, y: motionW, z: motionH, w: scale
    float4 clipZW;       // depth projection clip_z_w
    float4 focalOffset;  // focalX, focalY, offX, offY
    float4 viewSign;     // xyz: sign(proj m0, m5, m11), w: bit0=shadows, bit1=hasPbrSpec, bits4..7=lampCount
    float4 mirrorRect;   // normalized UV rect of rear-view mirror to exclude
    float4 invViewRow0;  // eye -> world row 0 (w = camWorld.x)
    float4 invViewRow1;  // eye -> world row 1 (w = camWorld.y)
    float4 invViewRow2;  // eye -> world row 2 (w = camWorld.z)
    float4 shadowProj;   // x: focalX, y: focalY, z: zNear, w: zFar
    float4 lampPos[6];   // xyz: world headlight midpoint, w: half lamp separation (m)
    float4 lampFwd[6];   // xyz: world unit beam forward, w: per-car intensity scale
    float4 lampRight[6]; // xyz: world unit beam right, w: atlas tile index (0..5)
    float4 lampUp[6];    // xyz: world unit beam up, w: unused
};

static const float2 kVogel8[8] = {
    float2( 0.2500,  0.0000),
    float2(-0.3193,  0.2923),
    float2( 0.0488, -0.5569),
    float2( 0.3712,  0.5469),
    float2(-0.7429, -0.1066),
    float2( 0.6731, -0.5313),
    float2(-0.1818,  0.9032),
    float2(-0.5698, -0.7931),
};

float headlightIGN(float2 p)
{
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float linearizeDepth(float depth)
{
    float denom = depth * clipZW.y - clipZW.x;
    return abs(denom) > 1e-6 ? abs((clipZW.z - depth * clipZW.w) / denom) : 0.0;
}

float3 reconstructViewPos(float2 uv, float eyeZ)
{
    return float3((uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - focalOffset.zw) * eyeZ / focalOffset.xy, eyeZ);
}

float sampleHeadlightShadow(float3 worldPos, float3 worldNormal, float NdotL, int idx, float ca, float sa)
{
    float3 delta = worldPos - lampPos[idx].xyz;
    float z0 = dot(delta, lampFwd[idx].xyz);
    if (z0 <= shadowProj.z || z0 >= shadowProj.w) return 1.0;

    float minFocal = min(shadowProj.x, shadowProj.y);
    float texelWorld = (2.0 * z0) / (1024.0 * max(minFocal, 0.25));
    float slope = saturate(1.0 - max(NdotL, 0.0));
    float3 biasedPos = worldPos + worldNormal * (texelWorld * (1.8 + 3.2 * slope));
    float3 bDelta = biasedPos - lampPos[idx].xyz;

    float lx = dot(bDelta, lampRight[idx].xyz);
    float ly = dot(bDelta, lampUp[idx].xyz);
    float lz = dot(bDelta, lampFwd[idx].xyz);
    if (lz <= shadowProj.z || lz >= shadowProj.w) return 1.0;

    float2 uv = float2(lx * shadowProj.x / lz, -ly * shadowProj.y / lz) * 0.5 + 0.5;
    if (any(uv <= 0.004) || any(uv >= 0.996)) return 1.0;

    float zNear = shadowProj.z;
    float zFar = shadowProj.w;
    float depth = (zFar / (zFar - zNear)) * (1.0 - zNear / lz);
    float dDepthDz = (zNear * zFar) / ((zFar - zNear) * lz * lz);
    float bias = clamp(dDepthDz * texelWorld * (1.35 + 1.6 * slope), 0.00004, 0.008);
    float reference = saturate(depth - bias);

    float tileIndex = lampRight[idx].w;
    float col = fmod(tileIndex, 3.0);
    float row = floor(tileIndex / 3.0);

    float pcfRadius = (1.65 + 1.15 * saturate(lz / 40.0)) * (1.0 / 1024.0);
    float vis = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        float2 v = kVogel8[i * 2];
        float2 o = float2(v.x * ca - v.y * sa, v.x * sa + v.y * ca);
        float2 q = clamp(uv + o * pcfRadius, 0.001, 0.999);
        float2 atlasUV = float2((col + q.x) * (1.0 / 3.0), (row + q.y) * 0.5);
        vis += headlightShadow.SampleCmpLevelZero(headlightSampler, atlasUV, reference);
    }
    return vis * 0.25;
}

float evalHeadlightCookie(float3 delta, float3 right, float3 up, float3 fwd, float halfSep)
{
    float z = dot(delta, fwd);
    if (z <= 0.25) return 0.0;
    float2 tangent = float2(dot(delta, right), dot(delta, up)) / z;

    // Analytic low-beam cookie matching the twin-lobe preset: overlapping left/right lamps,
    // broad foreground spread, narrow distance lobe below a softened upper cutoff, plus
    // low-energy upper spill to reveal signs and rival bodywork above bumper height.
    float spot = 0.0;
    [unroll]
    for (int side = -1; side <= 1; side += 2)
    {
        float2 angle = tangent - float2((float)side * halfSep / z, 0.0);
        float2 core = (angle - float2(0.0, -0.012)) / float2(0.14, 0.048);
        float2 spread = (angle - float2(0.0, -0.088)) / float2(0.38, 0.14);
        spot += 0.5 * (exp(-dot(core, core)) + 0.30 * exp(-dot(spread, spread)));
    }
    spot *= 1.0 - smoothstep(0.008, 0.042, tangent.y);
    float2 spill = tangent / float2(0.32, 0.11);
    spot += 0.035 * exp(-dot(spill, spill)) * (1.0 - smoothstep(0.05, 0.14, tangent.y));
    return spot;
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float4 color = scene.SampleLevel(sceneSampler, uv, 0);
    if (mirrorRect.z > mirrorRect.x && uv.x >= mirrorRect.x && uv.x <= mirrorRect.z &&
        uv.y >= mirrorRect.y && uv.y <= mirrorRect.w)
        return color;

    uint flags = (uint)round(viewSign.w);
    uint lampCount = (flags >> 4u) & 15u;
    if (lampCount == 0u || options.x <= 0.001) return color;

    float depth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    if (depth <= 0.0 || depth >= 1.0) return color;
    float eyeZ = linearizeDepth(depth);
    // distFogFade reaches 0 at 78m; skip distant scenery and sky before normal/IBL/sRGB work.
    if (eyeZ <= 0.05 || eyeZ >= 78.0) return color;

    float3 p = reconstructViewPos(uv, eyeZ);
    float4 eyePos = float4(p * viewSign.xyz, 1.0);
    float3 worldPos = float3(dot(eyePos, invViewRow0), dot(eyePos, invViewRow1), dot(eyePos, invViewRow2));

    // Fast range + forward cone rejection BEFORE 4-tap bilateral normal reconstruction.
    float range = shadowProj.w;
    float rangeSq = range * range;
    bool anyLampNear = false;
    [loop]
    for (uint li = 0u; li < lampCount && li < 6u; ++li)
    {
        float3 d0 = worldPos - lampPos[li].xyz;
        float d2 = dot(d0, d0);
        if (d2 >= 0.0625 && d2 <= rangeSq)
        {
            float z0 = dot(d0, lampFwd[li].xyz);
            if (z0 > shadowProj.z && z0 < range)
            {
                float latX = abs(dot(d0, lampRight[li].xyz));
                float latY = abs(dot(d0, lampUp[li].xyz));
                if (latX <= z0 * 1.15 + lampPos[li].w && latY <= z0 * 0.65 + 0.5)
                {
                    anyLampNear = true;
                    break;
                }
            }
        }
    }
    if (!anyLampNear) return color;

    float3 V = normalize(-p);

    // Plane-aware normal reconstruction matching xbox_ao_apply / xbox_contact_apply.
    float3 N = float3(0.0, 0.0, -1.0);
    if (abs(options.w - 1.0) < 0.05)
    {
        float4 surf = surfaces.Load(int3(clamp(int2(position.xy), int2(0, 0), int2(options.yz) - 1), 0));
        if (dot(surf.xyz, surf.xyz) > 1e-4) N = surf.xyz;
    }
    else
    {
        float4 gW = surfaces.GatherAlpha(surfaceSampler, uv);
        float zTol = max(0.35, eyeZ * 0.02);
        float wMin = 1.0 - 1.0 / max(eyeZ - zTol, 0.01);
        float wMax = 1.0 - 1.0 / (eyeZ + zTol);
        bool fastN = false;
        if (all(gW < 0.999999) && all(gW >= wMin) && all(gW <= wMax))
        {
            float4 surfLin = surfaces.SampleLevel(surfaceSampler, uv, 0);
            if (dot(surfLin.xyz, surfLin.xyz) > 0.88)
            {
                N = surfLin.xyz;
                fastN = true;
            }
        }
        if (!fastN)
        {
        float2 lowPos = uv * options.yz - 0.5;
        int2 base = int2(floor(lowPos));
        float2 f = frac(lowPos);
        int2 lowMax = int2(options.yz) - 1;
        float3 nSum = 0.0;
        float wSum = 0.0;
        [unroll]
        for (int dy = 0; dy <= 1; ++dy)
        {
            [unroll]
            for (int dx = 0; dx <= 1; ++dx)
            {
                int2 tap = clamp(base + int2(dx, dy), int2(0, 0), lowMax);
                float4 surf = surfaces.Load(int3(tap, 0));
                if (surf.w >= 1.0 || dot(surf.xyz, surf.xyz) <= 1e-4) continue;
                float tapZ = 1.0 / (1.0 - surf.w);
                float2 tapUv = (float2(tap) + 0.5) / options.yz;
                float3 tapP = reconstructViewPos(tapUv, tapZ);
                float w = (dx == 0 ? 1.0 - f.x : f.x) * (dy == 0 ? 1.0 - f.y : f.y);
                w *= saturate(1.0 - abs(dot(tapP - p, surf.xyz)) / max(0.008, eyeZ * 0.002));
                w *= saturate(1.0 - abs(tapZ - eyeZ) / max(0.5, eyeZ * 0.02));
                nSum += surf.xyz * w;
                wSum += w;
            }
        }
        if (wSum > 1e-4)
        {
            N = nSum / wSum;
        }
        else
        {
            int2 nearest = clamp(int2(uv * options.yz), int2(0, 0), int2(options.yz) - 1);
            float4 surf = surfaces.Load(int3(nearest, 0));
            if (dot(surf.xyz, surf.xyz) > 1e-4) N = surf.xyz;
        }
        }
    }
    N = normalize(N);
    if (dot(N, V) < 0.0) N = -N;

    float3 N_eye = N * viewSign.xyz;
    float3 worldNormal = normalize(float3(dot(N_eye, invViewRow0.xyz), dot(N_eye, invViewRow1.xyz), dot(N_eye, invViewRow2.xyz)));
    float3 camWorldPos = float3(invViewRow0.w, invViewRow1.w, invViewRow2.w);
    float3 worldV = normalize(camWorldPos - worldPos);

    bool hasShadows = (flags & 1u) != 0u;
    bool hasPbrSpec = (flags & 2u) != 0u;

    // Fade headlight contribution smoothly into stage distance fog so distant fogged cliffs stay natural.
    float distFogFade = 1.0 - smoothstep(38.0, 78.0, eyeZ);

    float rotAngle = headlightIGN(position.xy) * 6.2831853;
    float sa, ca;
    sincos(rotAngle, sa, ca);
    float NoV = max(dot(worldNormal, worldV), 0.02);

    // Lazily decode scene sRGB, pbrSpec, and StageIbl only if at least one lamp hits this pixel.
    bool surfaceReady = false;
    float3 linColor = 0.0;
    float3 albedoEst = 0.0;
    float roughness = 0.72;
    float specScale = 0.08;
    float a2 = 0.2687;
    float k = 0.3698;
    float gv = 0.0;

    float3 addedLight = 0.0;
    [loop]
    for (uint i = 0u; i < lampCount && i < 6u; ++i)
    {
        float3 delta = worldPos - lampPos[i].xyz;
        float distSq = dot(delta, delta);
        if (distSq < 0.0625 || distSq > rangeSq) continue;
        float z = dot(delta, lampFwd[i].xyz);
        if (z <= shadowProj.z || z >= range) continue;

        float invDist = rsqrt(distSq);
        float dist = distSq * invDist;
        float3 L = -delta * invDist;
        float NdotL = dot(worldNormal, L);
        if (NdotL <= 0.0005) continue;

        float cookie = evalHeadlightCookie(delta, lampRight[i].xyz, lampUp[i].xyz, lampFwd[i].xyz, lampPos[i].w);
        if (cookie <= 0.0005) continue;

        float rangeFade = 1.0 - smoothstep(range * 0.65, range, dist);
        float atten = 1250.0 * cookie * rangeFade * distFogFade * options.x * lampFwd[i].w / (distSq + 28.0);
        if (atten <= 0.0005) continue;

        if (hasShadows)
        {
            float shadowVis = sampleHeadlightShadow(worldPos, worldNormal, NdotL, (int)i, ca, sa);
            atten *= shadowVis;
            if (atten <= 0.0005) continue;
        }

        if (!surfaceReady)
        {
            surfaceReady = true;
            linColor = decodeSRGBFastHdr(max(color.rgb, 0.0));
            float3 diffuseLit = linColor;
            if (hasPbrSpec)
            {
                float4 specBuf = pbrSpec.SampleLevel(pbrSpecSampler, uv, 0);
                if (specBuf.a > 0.001)
                {
                    diffuseLit = max(linColor - specBuf.rgb, 0.0);
                    roughness = clamp(specBuf.a, 0.08, 0.95);
                    specScale = lerp(0.45, 0.06, roughness);
                }
            }
            StageIblData ibl = loadStageIbl(stageIbl);
            float stageFloor = 0.42;
            if (stageIblValid(ibl))
            {
                float3 amb = lerp(ibl.skyGround, ibl.skyHorizon, 0.5) + ibl.sunDiffuseLin * (0.25 + 0.35 * max(worldNormal.y, 0.0));
                float ambLuma = dot(amb, float3(0.2126, 0.7152, 0.0722));
                stageFloor = clamp(ambLuma * 0.55 + 0.30, 0.30, 0.68);
            }
            float3 rawAlbedo = diffuseLit / stageFloor;
            float maxRawAlbedo = max(rawAlbedo.r, max(rawAlbedo.g, rawAlbedo.b));
            albedoEst = maxRawAlbedo > 1e-5 ? rawAlbedo * (0.85 / (0.85 + maxRawAlbedo)) : float3(0.0, 0.0, 0.0);
            float r2 = roughness * roughness;
            a2 = max(r2 * r2, 0.002);
            k = (roughness + 1.0) * (roughness + 1.0) * 0.125;
            gv = NoV / (NoV * (1.0 - k) + k);
        }

        // Warm halogen lamp color (approx. 3800K).
        float3 lampRgb = float3(1.0, 0.80, 0.56) * atten;

        // Physically normalized Lambertian diffuse (1/pi) with rough-asphalt grazing retro-reflection
        // so shallow road angles receive clean illumination without over-driving vertical surfaces.
        float retro = saturate(dot(L, worldV)) * roughness;
        float effectiveNdotL = lerp(NdotL, sqrt(NdotL), 0.55 * retro);
        float diffFactor = effectiveNdotL * 0.31830989;

        // Controlled GGX microfacet specular (crisp glints on rival paint/glass without milky road washout).
        float3 H = normalize(L + worldV);
        float NoH = saturate(dot(worldNormal, H));
        float VoH = saturate(dot(worldV, H));
        float dDen = NoH * NoH * (a2 - 1.0) + 1.0;
        float D = a2 / max(3.14159265 * dDen * dDen, 1e-5);
        float gl = NdotL / (NdotL * (1.0 - k) + k);
        float u = 1.0 - VoH;
        float u2 = u * u;
        float F = 0.04 + 0.96 * (u2 * u2 * u);
        float spec = min((D * gl * gv * F) / max(4.0 * NoV * NdotL, 0.001), 1.5) * NdotL * specScale * 0.22;

        addedLight += (albedoEst * diffFactor + spec) * lampRgb;
    }

    if (!surfaceReady) return color;

    // Scene-aware, hue-preserving highlight compression so bright snow banks, signs,
    // and evening rival cars keep full surface detail and warm halogen tint instead of
    // clipping to an opaque white wash or triggering bloom fog.
    float linLuma = dot(linColor, float3(0.2126, 0.7152, 0.0722));
    addedLight *= 1.0 / (1.0 + 0.65 * linLuma);
    float peak = max(addedLight.r, max(addedLight.g, addedLight.b));
    addedLight *= 1.0 / (1.0 + 0.90 * peak);

    float3 outLin = linColor + addedLight;
    return float4(encodeSRGBFastHdr(max(outLin, 0.0)), color.a);
}
