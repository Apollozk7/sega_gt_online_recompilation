#include "xbox_shafts.hlsli"

Texture2D<float> sceneDepth : register(t0, space2);
Texture2D<float> sunShadow : register(t1, space2);
Texture2D<float> playerShadow : register(t2, space2);
SamplerState pointClamp : register(s0, space2);
SamplerComparisonState sunShadowSampler : register(s1, space2);
SamplerComparisonState playerShadowSampler : register(s2, space2);

float sampleCsmVolumeSunFast(float3 cOriginUVZ[4], float3 cStepUVZ[4], bool cValid[4], float z, inout int activeCascade)
{
    [unroll] for (int c = 0; c < 4; ++c)
    {
        if (c < activeCascade || !cValid[c]) continue;
        float3 uvd = cOriginUVZ[c] + cStepUVZ[c] * z;
        if (all(uvd.xy > 0.005) && all(uvd.xy < 0.995) && uvd.z > 0.002 && uvd.z < 0.998)
        {
            activeCascade = c;
            float2 atlasUV = (uvd.xy + float2(float(c & 1), float(c >> 1))) * 0.5;
            return sunShadow.SampleCmpLevelZero(sunShadowSampler, atlasUV, saturate(uvd.z - 0.0004));
        }
    }
    return 1.0;
}

float samplePlayerVolumeSunFast(float3 pOriginUVZ, float3 pStepUVZ, float z)
{
    float3 uvd = pOriginUVZ + pStepUVZ * z;
    if (any(uvd.xy <= 0.002) || any(uvd.xy >= 0.998) || uvd.z <= 0.0 || uvd.z >= 1.0)
        return 1.0;
    return playerShadow.SampleCmpLevelZero(playerShadowSampler, uvd.xy, saturate(uvd.z - 0.0005));
}

float sampleScreenSpaceOcclusion(float3 samplePos, float3 sunView, float z, float jitter)
{
    // Continuous jittered linear screen-space raymarch fallback when CSM is unavailable,
    // avoiding powers-of-two jumps that would stamp disconnected slices of occluders.
    const int ssSteps = 12;
    float maxDist = clamp(z * 0.35, 6.0, 32.0);
    float dt = maxDist / float(ssSteps);
    [unroll] for (int j = 0; j < ssSteps; ++j)
    {
        float3 probe = samplePos + sunView * ((float(j) + jitter) * dt);
        if (probe.z <= 0.05) break;
        float2 tap = (probe.xy * focalOffset.xy / probe.z + focalOffset.zw) * float2(0.5, -0.5) + 0.5;
        if (any(tap < 0.0) || any(tap >= 1.0)) break;
        if (inShaftMirror(tap)) continue;
        float d = sceneDepth.SampleLevel(pointClamp, tap, 0);
        if (d > 0.0 && d < 1.0)
        {
            float surfaceZ = shaftDepth(d);
            float thickness = max(0.35, probe.z * 0.035);
            if (surfaceZ + max(0.12, probe.z * 0.006) < probe.z && probe.z - surfaceZ < thickness)
                return 0.0;
        }
    }
    return 1.0;
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float rawDepth = sceneDepth.SampleLevel(pointClamp, uv, 0);
    float zEnd = shaftDepth(rawDepth);
    if (inShaftMirror(uv)) return float4(0, 0, 0, zEnd);

    float worldMag = dot(sunWorldDir.xyz, sunWorldDir.xyz);
    float viewMag = dot(sunViewDir.xyz, sunViewDir.xyz);
    if (worldMag < 1e-8 || viewMag < 1e-8) return float4(0, 0, 0, zEnd);

    float3 sunWorld = sunWorldDir.xyz * rsqrt(worldMag);
    float3 sunView = sunViewDir.xyz * rsqrt(viewMag);

    uint flags = uint(viewSign.w + 0.5);
    bool hasCSM = (flags & 1u) != 0u;
    bool hasPlayer = (flags & 2u) != 0u;

    // Reconstruct positive-Z view ray and exact world-space ray matching contact_apply.
    float3 rayPosZ = float3((uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - focalOffset.zw) / focalOffset.xy, 1.0);
    float3 rayEye = rayPosZ * viewSign.xyz;
    float3 rayWorldStep = float3(dot(rayEye, invViewRow0.xyz), dot(rayEye, invViewRow1.xyz), dot(rayEye, invViewRow2.xyz));
    float rayLenPerZ = max(length(rayWorldStep), 1e-4);
    float3 camWorld = float3(invViewRow0.w, invViewRow1.w, invViewRow2.w);
    float3 rayDirWorld = rayWorldStep / rayLenPerZ;

    // Fixed camera-space exponential depth grid independent of scene zEnd so background depth
    // discontinuities and camera motion never stretch, shift, or slice volumetric shafts.
    // 28 exponential steps with IGN jitter and bilateral upsample keep shafts smooth and fast.
    const int steps = 28;
    const float maxRange = sunUp.w > 1.0 ? sunUp.w : shaftRange;
    const float zNearGrid = 1.0;
    const float stepScale = exp(log(max(maxRange / zNearGrid, 1.01)) / float(steps));
    float jitter = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
    float baseHeight = camWorld.y - 4.0;
    float sunElev = saturate(sunViewDir.w);
    // Gentle tropospheric scale height (~120-220m) keeps shafts vivid past skyscrapers and hills
    // while still tapering naturally toward the upper zenith sky.
    float heightFalloff = lerp(0.0045, 0.0085, smoothstep(0.25, 0.72, sunElev));

    float mieAccum = 0.0;
    float skyAccum = 0.0;
    float blocked = 0.0;
    float stepCount = 0.0;

    // Pre-project (camWorld - origin) and ray step directly into cascade/player UV+depth space
    // once per pixel so each raymarch step reduces to a single FMA per cascade.
    float3 stepSun = float3(dot(rayWorldStep, sunRight.xyz), dot(rayWorldStep, sunUp.xyz), dot(rayWorldStep, sunForward.xyz));
    float3 cOriginUVZ[4];
    float3 cStepUVZ[4];
    bool cValid[4];
    [unroll] for (int oc = 0; oc < 4; ++oc)
    {
        float4 origin = sunOrigins[oc];
        float4 depthRange = sunDepthRanges[oc];
        cValid[oc] = origin.w > 0.0 && depthRange.y > 0.0 && depthRange.w > depthRange.z;
        if (cValid[oc])
        {
            float3 d = camWorld - origin.xyz;
            float3 rel = float3(dot(d, sunRight.xyz), dot(d, sunUp.xyz), dot(d, sunForward.xyz));
            float halfScale = origin.w * 0.5;
            cOriginUVZ[oc] = float3(rel.x * halfScale + 0.5, -rel.y * halfScale + 0.5, (rel.z - depthRange.x) * depthRange.y);
            cStepUVZ[oc] = float3(stepSun.x * halfScale, -stepSun.y * halfScale, stepSun.z * depthRange.y);
        }
        else
        {
            cOriginUVZ[oc] = 0.0;
            cStepUVZ[oc] = 0.0;
        }
    }
    bool playerValid = hasPlayer && playerDepthRange.w > 0.0 && playerOrigin.w > 0.0;
    float3 pOriginUVZ = 0.0;
    float3 pStepUVZ = 0.0;
    if (playerValid)
    {
        float3 dPlayer = camWorld - playerOrigin.xyz;
        float3 relP = float3(dot(dPlayer, sunRight.xyz), dot(dPlayer, sunUp.xyz), dot(dPlayer, sunForward.xyz));
        float pHalfScale = playerOrigin.w * 0.5;
        pOriginUVZ = float3(relP.x * pHalfScale + 0.5, -relP.y * pHalfScale + 0.5, (relP.z - playerDepthRange.x) * playerDepthRange.y);
        pStepUVZ = float3(stepSun.x * pHalfScale, -stepSun.y * pHalfScale, stepSun.z * playerDepthRange.y);
    }

    float z0 = zNearGrid;
    int activeCascade = 0;
    [loop] for (int i = 0; i < steps; ++i)
    {
        if (z0 >= zEnd) break;
        float z1 = min(z0 * stepScale, zEnd);
        float z = lerp(z0, z1, jitter);
        float ds = (z1 - z0) * rayLenPerZ;
        float distMeters = z * rayLenPerZ;

        float worldY = camWorld.y + rayWorldStep.y * z;
        float visibility = 1.0;

        if (hasCSM)
        {
            visibility = sampleCsmVolumeSunFast(cOriginUVZ, cStepUVZ, cValid, z, activeCascade);
            if (playerValid && z < 42.0)
                visibility = min(visibility, samplePlayerVolumeSunFast(pOriginUVZ, pStepUVZ, z));
        }
        else
        {
            visibility = sampleScreenSpaceOcclusion(rayPosZ * z, sunView, z, jitter);
        }

        float hRel = max(0.0, worldY - baseHeight);
        float weight = exp2(-(hRel * heightFalloff + 0.0020 * distMeters) * 1.44269504) * ds;

        blocked += (1.0 - visibility);
        stepCount += 1.0;
        // Keep the immediate road and cars right in front of the camera crisp and clear;
        // directional sunbeams ramp in cleanly past the foreground so bridges, gantries,
        // and trackside trees carve unmistakable 3D shadow volumes through lit air.
        // Smoothly taper the integrand to zero at maxRange so distant terrain beyond maxRange
        // lands seamlessly with C1 continuity into the horizon haze plateau.
        float farTaper = 1.0 - smoothstep(maxRange * 0.68, maxRange, z);
        float mieRamp = smoothstep(10.0, 36.0, distMeters) * farTaper;
        mieAccum += visibility * mieRamp * weight;
        // Skylight Rayleigh / aerial perspective builds smoothly with distance toward the
        // horizon, illuminated by the whole sky dome with subtle contrast in deep shadows.
        float skyRamp = smoothstep(22.0, 95.0, distMeters) * farTaper;
        skyAccum += (0.55 + 0.45 * visibility) * skyRamp * weight;

        z0 = z1;
    }

    // Physically forward-peaked two-lobe Henyey-Greenstein Mie phase in true world space:
    // crisp crepuscular sunbeams toward the sun while dropping off sharply sideways and
    // away from the sun so non-sun directions stay clear and sky-tinted instead of yellow.
    float cosTheta = dot(rayDirWorld, sunWorld);
    const float gSharp = 0.82;
    const float gMid = 0.45;
    float phaseSharp = (1.0 - gSharp * gSharp) / pow(max(0.022, 1.0 + gSharp * gSharp - 2.0 * gSharp * cosTheta), 1.5);
    float phaseMid = (1.0 - gMid * gMid) / pow(max(0.03, 1.0 + gMid * gMid - 2.0 * gMid * cosTheta), 1.5);
    // Strong forward sunbeam cone, minimal back/side scatter (~0.06 opposite the sun).
    float miePhase = min(3.2, 0.34 * phaseSharp + 0.16 * phaseMid);

    float rawMie = mieAccum * 0.0028 * miePhase;
    // Soft shoulder keeps forward sunbeams airy and readable without blowing out exposure.
    float mieOut = rawMie / (1.0 + rawMie * 1.10);

    float occFrac = stepCount > 0.0 ? saturate(blocked / stepCount) : 0.0;
    // Rayleigh molecular scatter is nearly isotropic with mild (1 + cos^2) lobe.
    float rayleighPhase = 0.85 + 0.15 * cosTheta * cosTheta;
    float rawSky = skyAccum * 0.00160 * rayleighPhase;
    float skyOut = rawSky / (1.0 + rawSky * 0.55);

    // Output channels:
    //   R = Mie directional light-shaft inscatter (shadowed by 3D CSM + player shadow map)
    //   G = occluded ray sample fraction (0..1, verified by check_geometry)
    //   B = Skylight Rayleigh/aerial perspective optical depth (distance-ramped to horizon)
    //   A = zEnd (view-space depth for edge-preserving bilateral upsample)
    return float4(mieOut, occFrac, skyOut, zEnd);
}
