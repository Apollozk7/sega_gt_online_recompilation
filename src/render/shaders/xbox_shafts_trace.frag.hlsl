#include "xbox_shafts.hlsli"

Texture2D<float> sceneDepth : register(t0, space2);
Texture2D<float> sunShadow : register(t1, space2);
Texture2D<float> playerShadow : register(t2, space2);
SamplerState pointClamp : register(s0, space2);
SamplerComparisonState sunShadowSampler : register(s1, space2);
SamplerComparisonState playerShadowSampler : register(s2, space2);

float sampleCsmVolumeSun(float3 camRelOrigin[4], float3 offsetSun)
{
    [unroll] for (int c = 0; c < 4; ++c)
    {
        float4 origin = sunOrigins[c];
        float4 depthRange = sunDepthRanges[c];
        if (origin.w <= 0.0 || depthRange.y <= 0.0 || depthRange.w <= depthRange.z) continue;
        float3 rel = camRelOrigin[c] + offsetSun;
        float2 suv = float2(rel.x, -rel.y) * origin.w * 0.5 + 0.5;
        float sdepth = (rel.z - depthRange.x) * depthRange.y;
        if (all(suv > 0.005) && all(suv < 0.995) && sdepth > 0.002 && sdepth < 0.998)
        {
            float2 atlasUV = (suv + float2(float(c & 1), float(c >> 1))) * 0.5;
            float bias = 0.0004;
            return sunShadow.SampleCmpLevelZero(sunShadowSampler, atlasUV, saturate(sdepth - bias));
        }
    }
    return 1.0;
}

float samplePlayerVolumeSun(float3 rel)
{
    if (playerDepthRange.w <= 0.0 || playerOrigin.w <= 0.0) return 1.0;
    float2 suv = float2(rel.x, -rel.y) * playerOrigin.w * 0.5 + 0.5;
    float sdepth = (rel.z - playerDepthRange.x) * playerDepthRange.y;
    if (any(suv <= 0.002) || any(suv >= 0.998) || sdepth <= 0.0 || sdepth >= 1.0)
        return 1.0;

    return playerShadow.SampleCmpLevelZero(playerShadowSampler, suv, saturate(sdepth - 0.0005));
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
    // 64 exponential steps with early-out at zEnd keep thin tree/pillar shadows continuous.
    const int steps = 64;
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

    // Pre-project (camWorld - origin) and ray step into sun basis once per pixel
    // to avoid per-step 3D dot products and far-from-origin float cancellation.
    float3 stepSun = float3(dot(rayWorldStep, sunRight.xyz), dot(rayWorldStep, sunUp.xyz), dot(rayWorldStep, sunForward.xyz));
    float3 camRelOrigin[4];
    [unroll] for (int oc = 0; oc < 4; ++oc)
    {
        float3 d = camWorld - sunOrigins[oc].xyz;
        camRelOrigin[oc] = float3(dot(d, sunRight.xyz), dot(d, sunUp.xyz), dot(d, sunForward.xyz));
    }
    float3 dPlayer = camWorld - playerOrigin.xyz;
    float3 camRelPlayer = float3(dot(dPlayer, sunRight.xyz), dot(dPlayer, sunUp.xyz), dot(dPlayer, sunForward.xyz));

    float z0 = zNearGrid;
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
            float3 offsetSun = stepSun * z;
            visibility = sampleCsmVolumeSun(camRelOrigin, offsetSun);
            if (hasPlayer && z < 42.0)
                visibility = min(visibility, samplePlayerVolumeSun(camRelPlayer + offsetSun));
        }
        else
        {
            visibility = sampleScreenSpaceOcclusion(rayPosZ * z, sunView, z, jitter);
        }

        float hRel = max(0.0, worldY - baseHeight);
        float weight = exp(-(hRel * heightFalloff + 0.0026 * distMeters)) * ds;

        blocked += (1.0 - visibility);
        stepCount += 1.0;
        // Keep the road immediately ahead of the car crystal clear; directional sunbeams
        // build smoothly past the foreground and only scatter in directly sunlit air.
        float mieRamp = smoothstep(5.0, 28.0, distMeters);
        mieAccum += visibility * mieRamp * weight;
        // Skylight aerial haze ramps in past the foreground so nearby cars and shadow
        // canyons stay crisp and contrasty while mid/far distances gain subtle depth.
        float skyRamp = smoothstep(14.0, 64.0, distMeters);
        skyAccum += (0.18 + 0.82 * visibility) * skyRamp * weight;

        z0 = z1;
    }

    // Two-lobe Henyey-Greenstein phase function in true world space:
    // gentle forward crepuscular sunbeams + subtle broad aerosol scatter so 3D shadows
    // carve visible shafts without blinding the player when driving directly toward the sun.
    float cosTheta = dot(rayDirWorld, sunWorld);
    const float gSharp = 0.65;
    const float gWide = 0.16;
    float phaseSharp = (1.0 - gSharp * gSharp) / pow(max(0.03, 1.0 + gSharp * gSharp - 2.0 * gSharp * cosTheta), 1.5);
    float phaseWide = (1.0 - gWide * gWide) / pow(max(0.03, 1.0 + gWide * gWide - 2.0 * gWide * cosTheta), 1.5);
    float phase = min(2.4, 0.34 * phaseSharp + 0.66 * phaseWide);

    float rawMie = mieAccum * 0.0028 * phase;
    // Soft shoulder keeps forward sunbeams rich and subtle without washing out the track.
    float mieOut = rawMie / (1.0 + rawMie * 1.25);

    float occFrac = stepCount > 0.0 ? saturate(blocked / stepCount) : 0.0;
    float rawSky = skyAccum * 0.0018;
    float skyOut = rawSky / (1.0 + rawSky * 1.25);

    // Output channels:
    //   R = Mie directional light-shaft inscatter (shadowed by 3D CSM + player shadow map)
    //   G = occluded ray sample fraction (0..1, verified by check_geometry)
    //   B = Skylight Rayleigh/aerial optical depth modulated by shadowed air column
    //   A = zEnd (view-space depth for edge-preserving bilateral upsample)
    return float4(mieOut, occFrac, skyOut, zEnd);
}
