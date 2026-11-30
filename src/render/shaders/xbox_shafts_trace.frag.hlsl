#include "xbox_shafts.hlsli"

Texture2D<float> sceneDepth : register(t0, space2);
Texture2D<float> sunShadow : register(t1, space2);
Texture2D<float> playerShadow : register(t2, space2);
SamplerState pointClamp : register(s0, space2);
SamplerComparisonState sunShadowSampler : register(s1, space2);
SamplerComparisonState playerShadowSampler : register(s2, space2);

float sampleCsmVolume(float3 worldPos, float eyeZ)
{
    int c = 0;
    if (eyeZ > sunDepthRanges[0].w)
    {
        c = (sunDepthRanges[1].w > sunDepthRanges[1].z && eyeZ <= sunDepthRanges[1].w) ? 1 : 2;
    }
    float4 origin = sunOrigins[c];
    float4 depthRange = sunDepthRanges[c];
    if (origin.w <= 0.0 || depthRange.y <= 0.0) return 1.0;

    float3 rel = worldPos - origin.xyz;
    float2 suv = float2(dot(rel, sunRight.xyz), -dot(rel, sunUp.xyz)) * origin.w * 0.5 + 0.5;
    float sdepth = (dot(rel, sunForward.xyz) - depthRange.x) * depthRange.y;
    if (any(suv <= 0.002) || any(suv >= 0.998) || sdepth <= 0.0 || sdepth >= 1.0)
        return 1.0;

    float bias = 0.0006;
    return sunShadow.SampleCmpLevelZero(sunShadowSampler, float2((suv.x + float(c)) / 3.0, suv.y), saturate(sdepth - bias));
}

float samplePlayerVolume(float3 worldPos)
{
    if (playerDepthRange.w <= 0.0 || playerOrigin.w <= 0.0) return 1.0;
    float3 rel = worldPos - playerOrigin.xyz;
    float2 suv = float2(dot(rel, sunRight.xyz), -dot(rel, sunUp.xyz)) * playerOrigin.w * 0.5 + 0.5;
    float sdepth = (dot(rel, sunForward.xyz) - playerDepthRange.x) * playerDepthRange.y;
    if (any(suv <= 0.002) || any(suv >= 0.998) || sdepth <= 0.0 || sdepth >= 1.0)
        return 1.0;

    return playerShadow.SampleCmpLevelZero(playerShadowSampler, suv, saturate(sdepth - 0.0005));
}

float sampleScreenSpaceOcclusion(float3 samplePos, float3 sunView, float z)
{
    [unroll] for (int j = 0; j < 6; ++j)
    {
        float3 probe = samplePos + sunView * (max(0.85, z * 0.018) * float(1u << j));
        if (probe.z <= 0.05) break;
        float2 tap = (probe.xy * focalOffset.xy / probe.z + focalOffset.zw) * float2(0.5, -0.5) + 0.5;
        if (any(tap < 0.0) || any(tap >= 1.0)) break;
        if (inShaftMirror(tap)) continue;
        float d = sceneDepth.SampleLevel(pointClamp, tap, 0);
        if (d > 0.0 && d < 0.9995 && shaftDepth(d) + max(0.12, probe.z * 0.006) < probe.z)
            return 0.0;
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

    // Non-uniform 32-step raymarch: finer spacing near bridges/cars/walls, wider in the distance.
    // Uses Interleaved Gradient Noise (IGN) denoised by the 5x5 bilateral composite pass.
    const int steps = 32;
    float jitter = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715))));
    float zMin = min(1.0, zEnd * 0.08);
    float zSpan = max(zEnd - zMin, 0.0);
    float baseHeight = camWorld.y - 4.0;
    float sunElev = saturate(sunViewDir.w);
    // Gentle tropospheric scale height (~120-220m) keeps shafts vivid past skyscrapers and hills
    // while still tapering naturally toward the upper zenith sky.
    float heightFalloff = lerp(0.0045, 0.0085, smoothstep(0.25, 0.72, sunElev));

    float mieAccum = 0.0;
    float skyAccum = 0.0;
    float blocked = 0.0;

    [loop] for (int i = 0; i < steps; ++i)
    {
        float u0 = float(i) / float(steps);
        float u1 = float(i + 1) / float(steps);
        float uMid = (float(i) + jitter) / float(steps);

        float t0 = u0 * (0.28 + 0.72 * u0);
        float t1 = u1 * (0.28 + 0.72 * u1);
        float tMid = uMid * (0.28 + 0.72 * uMid);

        float z = zMin + zSpan * tMid;
        float ds = zSpan * (t1 - t0) * rayLenPerZ;
        float distMeters = z * rayLenPerZ;

        float3 worldPos = camWorld + rayWorldStep * z;
        float visibility = 1.0;

        if (hasCSM)
        {
            visibility = sampleCsmVolume(worldPos, z);
            if (hasPlayer && z < 42.0)
                visibility = min(visibility, samplePlayerVolume(worldPos));
        }
        else
        {
            visibility = sampleScreenSpaceOcclusion(rayPosZ * z, sunView, z);
        }

        float hRel = max(0.0, worldPos.y - baseHeight);
        float density = exp(-hRel * heightFalloff);
        float transmittance = exp(-0.0026 * distMeters);

        blocked += (1.0 - visibility);
        // Keep the road immediately ahead of the car crystal clear; directional sunbeams
        // build smoothly past the foreground and only scatter in directly sunlit air.
        float mieRamp = smoothstep(5.0, 28.0, distMeters);
        mieAccum += visibility * mieRamp * density * transmittance * ds;
        // Skylight aerial haze ramps in past the foreground so nearby cars and shadow
        // canyons stay crisp and contrasty while mid/far distances gain subtle depth.
        float skyRamp = smoothstep(14.0, 64.0, distMeters);
        skyAccum += (0.18 + 0.82 * visibility) * skyRamp * density * transmittance * ds;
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

    float occFrac = saturate(blocked / float(steps));
    float rawSky = skyAccum * 0.0018;
    float skyOut = rawSky / (1.0 + rawSky * 1.25);

    // Output channels:
    //   R = Mie directional light-shaft inscatter (shadowed by 3D CSM + player shadow map)
    //   G = occluded ray sample fraction (0..1, verified by check_geometry)
    //   B = Skylight Rayleigh/aerial optical depth modulated by shadowed air column
    //   A = zEnd (view-space depth for edge-preserving bilateral upsample)
    return float4(mieOut, occFrac, skyOut, zEnd);
}
