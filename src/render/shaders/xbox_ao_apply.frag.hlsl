#include "srgb.hlsli"
Texture2D<float4> scene : register(t0, space2);
#ifdef XBOX_CONTACT_SHADOWS
Texture2D<float> visibility : register(t1, space2);
Texture2D<float> sceneDepth : register(t2, space2);
Texture2D<float4> surfaces : register(t3, space2);
Texture2D<float> sunShadow : register(t4, space2);
Texture2D<float> playerShadow : register(t5, space2);
Texture2D<float4> pbrSpec : register(t6, space2);
Texture2D<float> pointShadow : register(t7, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState aoSampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
SamplerState surfaceSampler : register(s3, space2);
SamplerComparisonState sunSampler : register(s4, space2);
SamplerComparisonState playerShadowSampler : register(s5, space2);
SamplerState specSampler : register(s6, space2);
SamplerComparisonState pointShadowSampler : register(s7, space2);
#else
Texture2D<float4> visibility : register(t1, space2);
Texture2D<float> sceneDepth : register(t2, space2);
Texture2D<float4> surfaces : register(t3, space2);
Texture2D<float4> pbrSpec : register(t4, space2);
StructuredBuffer<float4> stageIbl : register(t5, space2);
SamplerState colorSampler : register(s0, space2);
SamplerState aoSampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
SamplerState surfaceSampler : register(s3, space2);
SamplerState specSampler : register(s4, space2);
#include "xbox_stage_ibl.hlsli"
#endif
cbuffer Settings : register(b0, space3)
{
    float4 options, clipZW, focalOffset;
#ifdef XBOX_CONTACT_SHADOWS
    float4 viewSign;          // xyz = sign of proj (m0, m5, m11), w = flags (bit0 CSM, bit1 player, bit2 SSS, bit3 pbrSpec, bit4 parked, bit5 pointShadow)
    float4 sunLightView;      // xyz = positive-Z view-space direction toward sun, w = SSS intensity
    float4 mirrorRect;        // normalized UV rect (x0, y0, x1, y1) of rear-view mirror to exclude
    float4 invViewRow0;       // eye -> world transform rows
    float4 invViewRow1;
    float4 invViewRow2;
    float4 sunRight;          // xyz = world light right, w = 1 / cascadeSize
    float4 sunUp;             // xyz = world light up, w = sun angular radius
    float4 sunForward;        // xyz = world light forward, w = max shadow distance
    float4 sunOrigins[3];     // xyz = cascade origin in world space, w = 1 / cascadeHalfExtent
    float4 sunDepthRanges[3]; // x = zNear, y = 1 / (zFar - zNear), z = splitNear, w = splitFar
    float4 playerOrigin;      // xyz = player shadow origin in world space, w = 1 / playerHalfExtent
    float4 playerDepthRange;  // x = zNear, y = 1 / (zFar - zNear), z = 1 / playerSize, w = enabled
    float4 pointLightPos;     // xyz = world position of local point light, w = range
    float4 pointLightColor;   // xyz = linear diffuse, w = shadow weight (0 = inactive)
    float4 pointLightAtten;   // x = att0, y = att1, z = att2, w = 1 / pointTileSize
    float4 pointShadowProj;   // x = zNear, y = zFar, z = physical light radius (m), w = dir shadow weight
#else
    float4 viewUp;     // xyz = world up in view space, w = direct sun share
    float4 sunLight;   // xyz = eye-space sun direction, w = bit0 bentNormals, bit1 pbrSpecValid
    float4 mirrorRect; // normalized UV rect (x0, y0, x1, y1) of rear-view mirror to exclude
#endif
};

float3 depthSurfaceAt(int2 coord, float2 invDepthSize)
{
    float d = sceneDepth.Load(int3(coord, 0));
    if (d <= 0.0 || d >= 1.0) return 0.0;
    float2 tapUV = (float2(coord) + 0.5) * invDepthSize;
    float z = abs((clipZW.z - d * clipZW.w) / (d * clipZW.y - clipZW.x));
    return float3((tapUV * float2(2.0, -2.0) + float2(-1.0, 1.0) - focalOffset.zw) * z / focalOffset.xy, z);
}

float3 depthDiff(float3 p, float3 minus, float3 plus)
{
    if (plus.z <= 0.0 || (minus.z > 0.0 && abs(p.z - minus.z) < abs(plus.z - p.z)))
        return minus.z > 0.0 ? p - minus : 0.0;
    return plus - p;
}

// Reconstruct surface normal at native depth-buffer resolution for silhouette
// fallback (e.g. tires on a garage floor) where 2x bilateral taps disagree.
float3 reconstructDepthNormal(float2 uv, float3 fallback)
{
    uint dw, dh;
    sceneDepth.GetDimensions(dw, dh);
    int2 depthSize = int2(dw, dh);
    float2 invDepthSize = 1.0 / float2(depthSize);
    int2 stepPx = max(int2(round(float2(depthSize) / max(options.yz, float2(1.0, 1.0)))), int2(2, 2));
    int2 c = clamp(int2(uv * float2(depthSize)), int2(0, 0), depthSize - 1);
    float3 p = depthSurfaceAt(c, invDepthSize);
    if (p.z <= 0.0) return fallback;
    int2 xm = int2(max(c.x - stepPx.x, 0), c.y);
    int2 xp = int2(min(c.x + stepPx.x, depthSize.x - 1), c.y);
    int2 ym = int2(c.x, max(c.y - stepPx.y, 0));
    int2 yp = int2(c.x, min(c.y + stepPx.y, depthSize.y - 1));
    float3 dx = depthDiff(p, depthSurfaceAt(xm, invDepthSize), depthSurfaceAt(xp, invDepthSize));
    float3 dy = depthDiff(p, depthSurfaceAt(ym, invDepthSize), depthSurfaceAt(yp, invDepthSize));
    float3 n = cross(dx, dy);
    float len2 = dot(n, n);
    if (len2 <= 1e-24) return fallback;
    n *= rsqrt(len2);
    return dot(n, p) > 0.0 ? -n : n;
}

#ifdef XBOX_CONTACT_SHADOWS
float shadowIGN(float2 p)
{
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float sampleSunCascade(float3 worldPos, float3 worldNormal, float slope, int cascade, float rotAngle)
{
    float4 origin = sunOrigins[cascade];
    float4 depthRange = sunDepthRanges[cascade];
    float texel = sunRight.w;
    float worldTexel = 2.0 * texel / origin.w;
    float3 biasedPos = worldPos + worldNormal * (worldTexel * (1.8 + 3.2 * slope));
    float3 rel = biasedPos - origin.xyz;
    float2 uv = float2(dot(rel, sunRight.xyz), -dot(rel, sunUp.xyz)) * origin.w * 0.5 + 0.5;
    float depth = (dot(rel, sunForward.xyz) - depthRange.x) * depthRange.y;
    if (any(uv <= 0.001) || any(uv >= 0.999) || depth <= 0.0 || depth >= 1.0)
        return 1.0;

    float bias = max(0.00025, worldTexel * (0.75 + 1.5 * slope) * depthRange.y);
    float reference = depth - bias;
    float angularRadius = sunUp.w;

    uint width, height;
    sunShadow.GetDimensions(width, height);
    float searchRadius = clamp(angularRadius * (1.0 / max(depthRange.y, 1e-4)) * origin.w * 0.12, texel * 1.5, 18.0 * texel);
    float blockers = 0.0;
    float blockerDepth = 0.0;
    [unroll] for (int i = 0; i < 8; ++i)
    {
        float angle = rotAngle + i * 2.39996323;
        float r = sqrt((i + 0.5) / 8.0) * searchRadius;
        float2 q = clamp(uv + float2(cos(angle), sin(angle)) * r, 0.5 * texel, 1.0 - 0.5 * texel);
        int2 px = min(int2(float2((q.x + cascade) / 3.0, q.y) * float2(width, height)), int2(width - 1, height - 1));
        float tap = sunShadow.Load(int3(px, 0));
        if (tap < reference)
        {
            blockerDepth += tap;
            blockers += 1.0;
        }
    }
    if (blockers <= 0.0) return 1.0;

    float avgBlocker = blockerDepth / blockers;
    float blockerRamp = smoothstep(0.0, 0.30, blockers / 8.0);
    float separation = max(0.0, (depth - avgBlocker) / depthRange.y);
    float radius = clamp(separation * angularRadius * origin.w * 0.55 * blockerRamp, 0.75 * texel, 18.0 * texel);
    float vis = 0.0;
    [unroll] for (int j = 0; j < 16; ++j)
    {
        float angle = rotAngle + j * 2.39996323;
        float r = sqrt((j + 0.5) / 16.0) * radius;
        float2 q = clamp(uv + float2(cos(angle), sin(angle)) * r, 0.5 * texel, 1.0 - 0.5 * texel);
        vis += sunShadow.SampleCmpLevelZero(sunSampler, float2((q.x + cascade) / 3.0, q.y), reference);
    }
    return vis / 16.0;
}

float samplePlayerShadow(float3 worldPos, float3 worldNormal, float slope, float rotAngle)
{
    if (playerDepthRange.w <= 0.0) return 1.0;
    float texel = playerDepthRange.z;
    float worldTexel = 2.0 * texel / playerOrigin.w;
    float3 biasedPos = worldPos + worldNormal * (worldTexel * (2.2 + 4.5 * slope));
    float3 rel = biasedPos - playerOrigin.xyz;
    float2 uv = float2(dot(rel, sunRight.xyz), -dot(rel, sunUp.xyz)) * playerOrigin.w * 0.5 + 0.5;
    float depth = (dot(rel, sunForward.xyz) - playerDepthRange.x) * playerDepthRange.y;
    if (any(uv <= 0.001) || any(uv >= 0.999) || depth <= 0.0 || depth >= 1.0)
        return 1.0;

    float bias = max(0.00018, worldTexel * (0.9 + 1.8 * slope) * playerDepthRange.y);
    float reference = depth - bias;
    float angularRadius = sunUp.w;

    uint width, height;
    playerShadow.GetDimensions(width, height);
    float searchRadius = clamp(angularRadius * (1.0 / max(playerDepthRange.y, 1e-4)) * playerOrigin.w * 0.18, texel * 1.5, 24.0 * texel);
    float blockers = 0.0;
    float blockerDepth = 0.0;
    [unroll] for (int i = 0; i < 12; ++i)
    {
        float angle = rotAngle + i * 2.39996323;
        float r = sqrt((i + 0.5) / 12.0) * searchRadius;
        float2 q = clamp(uv + float2(cos(angle), sin(angle)) * r, 0.5 * texel, 1.0 - 0.5 * texel);
        int2 px = min(int2(q * float2(width, height)), int2(width - 1, height - 1));
        float tap = playerShadow.Load(int3(px, 0));
        if (tap < reference)
        {
            blockerDepth += tap;
            blockers += 1.0;
        }
    }
    if (blockers <= 0.0) return 1.0;

    float avgBlocker = blockerDepth / blockers;
    float blockerRamp = smoothstep(0.0, 0.25, blockers / 12.0);
    float separation = max(0.0, (depth - avgBlocker) / playerDepthRange.y);
    float radius = clamp(separation * angularRadius * playerOrigin.w * 0.55 * blockerRamp, 0.65 * texel, 24.0 * texel);
    float vis = 0.0;
    [unroll] for (int j = 0; j < 24; ++j)
    {
        float angle = rotAngle + j * 2.39996323;
        float r = sqrt((j + 0.5) / 24.0) * radius;
        float2 q = clamp(uv + float2(cos(angle), sin(angle)) * r, 0.5 * texel, 1.0 - 0.5 * texel);
        vis += playerShadow.SampleCmpLevelZero(playerShadowSampler, q, reference);
    }
    vis /= 24.0;
    float2 edge = min(uv, 1.0 - uv);
    float borderFade = smoothstep(0.0, 0.03, min(edge.x, edge.y));
    return lerp(1.0, vis, borderFade);
}

void pointCubeFaceBasis(float3 delta, out int face, out float3 right, out float3 up, out float3 fwd)
{
    float3 ad = abs(delta);
    if (ad.x >= ad.y && ad.x >= ad.z)
    {
        if (delta.x >= 0.0)
        {
            face = 0; right = float3(0, 0, -1); up = float3(0, 1, 0); fwd = float3(1, 0, 0);
        }
        else
        {
            face = 1; right = float3(0, 0, 1); up = float3(0, 1, 0); fwd = float3(-1, 0, 0);
        }
    }
    else if (ad.y >= ad.x && ad.y >= ad.z)
    {
        if (delta.y >= 0.0)
        {
            face = 2; right = float3(1, 0, 0); up = float3(0, 0, -1); fwd = float3(0, 1, 0);
        }
        else
        {
            face = 3; right = float3(1, 0, 0); up = float3(0, 0, 1); fwd = float3(0, -1, 0);
        }
    }
    else
    {
        if (delta.z >= 0.0)
        {
            face = 4; right = float3(1, 0, 0); up = float3(0, 1, 0); fwd = float3(0, 0, 1);
        }
        else
        {
            face = 5; right = float3(-1, 0, 0); up = float3(0, 1, 0); fwd = float3(0, 0, -1);
        }
    }
}

float samplePointShadowPCSS(float3 worldPos, float3 worldNormal, float ptNdotL, float rotAngle)
{
    float3 delta0 = worldPos - pointLightPos.xyz;
    float dist0 = length(delta0);
    float zNear = pointShadowProj.x;
    float zFar = pointShadowProj.y;
    if (dist0 <= zNear || dist0 >= zFar) return 1.0;

    int face0;
    float3 r0, u0, f0;
    pointCubeFaceBasis(delta0, face0, r0, u0, f0);
    float lz0 = max(dot(delta0, f0), zNear);
    float texel = pointLightAtten.w;
    float texelWorld = 2.0 * lz0 * texel;
    float slope = saturate(1.0 - max(ptNdotL, 0.0));
    float3 biasedPos = worldPos + worldNormal * (texelWorld * (2.6 + 4.8 * slope));

    float3 bDelta = biasedPos - pointLightPos.xyz;
    int face;
    float3 right, up, fwd;
    pointCubeFaceBasis(bDelta, face, right, up, fwd);

    float lx = dot(bDelta, right);
    float ly = dot(bDelta, up);
    float lz = dot(bDelta, fwd);
    if (lz <= zNear || lz >= zFar) return 1.0;

    float2 uv = float2(lx / lz, -ly / lz) * 0.5 + 0.5;
    if (any(uv <= 0.0) || any(uv >= 1.0)) return 1.0;

    float depth = (zFar / (zFar - zNear)) * (1.0 - zNear / lz);
    float dDepthDz = (zNear * zFar) / ((zFar - zNear) * lz * lz);
    float bias = clamp(dDepthDz * texelWorld * (2.4 + 3.8 * slope), 0.00006, 0.010);
    float reference = saturate(depth - bias);

    float col = fmod((float)face, 3.0);
    float row = floor((float)face / 3.0);
    uint width, height;
    pointShadow.GetDimensions(width, height);
    float2 tileSize = float2((float)width / 3.0, (float)height * 0.5);
    int2 tileMin = int2((int)col * (int)tileSize.x, (int)row * (int)tileSize.y);
    int2 tileMax = tileMin + int2((int)tileSize.x - 1, (int)tileSize.y - 1);

    // PCSS blocker search driven by the physical size of the overhead light fixture.
    float lightRadius = pointShadowProj.z;
    float searchRadius = clamp(lightRadius * max(lz - zNear, 0.0) / max(lz * lz, 0.05) * 0.5, 1.5 * texel, 18.0 * texel);
    float blockers = 0.0;
    float blockerDepth = 0.0;
    [unroll] for (int i = 0; i < 12; ++i)
    {
        float angle = rotAngle + i * 2.39996323;
        float r = sqrt((i + 0.5) / 12.0) * searchRadius;
        float2 q = clamp(uv + float2(cos(angle), sin(angle)) * r, 0.5 * texel, 1.0 - 0.5 * texel);
        int2 px = clamp(tileMin + int2(q * tileSize), tileMin, tileMax);
        float tap = pointShadow.Load(int3(px, 0));
        if (tap < reference)
        {
            blockerDepth += tap;
            blockers += 1.0;
        }
    }
    if (blockers <= 0.0) return 1.0;

    float avgBlocker = blockerDepth / blockers;
    float blockerRamp = smoothstep(0.0, 0.30, blockers / 12.0);
    float blockerZ = (zNear * zFar) / max(zFar - avgBlocker * (zFar - zNear), 1e-4);
    float penumbraWorld = max(0.0, (lz - blockerZ) / max(blockerZ, 0.12)) * lightRadius * blockerRamp;
    float filterRadius = clamp((penumbraWorld * 0.5) / max(lz, 0.2), 0.70 * texel, 18.0 * texel);

    float vis = 0.0;
    [unroll] for (int j = 0; j < 16; ++j)
    {
        float angle = rotAngle + j * 2.39996323;
        float r = sqrt((j + 0.5) / 16.0) * filterRadius;
        float2 q = clamp(uv + float2(cos(angle), sin(angle)) * r, 0.5 * texel, 1.0 - 0.5 * texel);
        float2 atlasUV = float2((col + q.x) / 3.0, (row + q.y) * 0.5);
        vis += pointShadow.SampleCmpLevelZero(pointShadowSampler, atlasUV, reference);
    }
    return vis / 16.0;
}
#endif

#ifndef XBOX_CONTACT_SHADOWS
// Jimenez et al. (SIGGRAPH 2016) multi-bounce colored AO approximation:
// keeps cavities on painted cars and warm concrete saturated instead of muddy grey.
float3 gtaoMultiBounce(float vis, float3 albedo)
{
    float3 a =  2.0404 * albedo - 0.3324;
    float3 b = -4.7951 * albedo + 0.6417;
    float3 c =  2.7552 * albedo + 0.6903;
    return max(float3(vis, vis, vis), ((vis * a + b) * vis + c) * vis);
}
#endif

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
    float4 color = scene.SampleLevel(colorSampler, uv, 0);
#ifdef XBOX_CONTACT_SHADOWS
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw)) return color;
    float depth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    if (depth <= 0.0 || depth >= 1.0) return color;
    float eyeZ = abs((clipZW.z - depth * clipZW.w) / (depth * clipZW.y - clipZW.x));
    if (eyeZ <= 0.01 || eyeZ > sunForward.w) return color;

    float3 p = float3((uv * float2(2, -2) + float2(-1, 1) - focalOffset.zw) * eyeZ / focalOffset.xy, eyeZ);
    float3 V = normalize(-p);

    uint flags = uint(viewSign.w + 0.5);
    bool hasCSM = (flags & 1u) != 0u;
    bool hasPlayer = (flags & 2u) != 0u;
    bool hasSSS = (flags & 4u) != 0u;
    bool hasPbrSpec = (flags & 8u) != 0u;
    bool isParked = (flags & 16u) != 0u;
    bool hasPoint = (flags & 32u) != 0u && pointLightColor.w > 0.001;
    bool hasDir = (hasCSM || hasPlayer || hasSSS) && options.x > 0.001;

    // Use smooth bilateral-filtered ao_geometry normals on interior surfaces (free of
    // 1-texel D24 depth-quantization bands on walls/mountains), and fall back to
    // depth-derived normals at silhouettes (e.g. tires on a garage floor) so low-res
    // foreground normals never bleed onto the adjacent ground.
    float sssVis = 1.0;
    float3 N = V;
    if (hasSSS)
    {
        uint sw = 1u, sh = 1u;
        visibility.GetDimensions(sw, sh);
        int2 sssPx = clamp(int2(uv * float2(sw, sh)), int2(0, 0), int2(sw, sh) - 1);
        sssVis = visibility.Load(int3(sssPx, 0));
    }
    if (abs(options.w - 1.0) < 0.05)
    {
        float4 surf = surfaces.Load(int3(pixel, 0));
        if (surf.w < 1.0 && dot(surf.xyz, surf.xyz) > 1e-4)
        {
            float surfZ = 1.0 / (1.0 - surf.w);
            if (abs(surfZ - eyeZ) <= max(0.25, eyeZ * 0.02))
                N = surf.xyz;
            else
                N = reconstructDepthNormal(uv, V);
        }
        else
        {
            N = reconstructDepthNormal(uv, V);
        }
    }
    else
    {
        float2 coord = uv * options.yz - 0.5;
        int2 base = int2(floor(coord));
        float2 f = frac(coord);
        float weight = 0.0;
        float3 normSum = 0.0;
        [unroll] for (int y = 0; y < 2; ++y) [unroll] for (int x = 0; x < 2; ++x)
        {
            int2 q = base + int2(x, y);
            if (any(q < 0) || any(q >= int2(options.yz))) continue;
            float4 surface = surfaces.Load(int3(q, 0));
            if (surface.w >= 1.0) continue;
            float z = 1.0 / (1.0 - surface.w);
            float2 tapUV = (float2(q) + 0.5) / options.yz;
            float3 tap = float3((tapUV * float2(2, -2) + float2(-1, 1) - focalOffset.zw) * z / focalOffset.xy, z);
            float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
            w *= saturate(1.0 - abs(dot(tap - p, surface.xyz)) / max(0.012, eyeZ * 0.003));
            w *= saturate(1.0 - abs(z - eyeZ) / max(0.5, eyeZ * 0.025));
            normSum += w * surface.xyz;
            weight += w;
        }
        if (weight > 0.001 && dot(normSum, normSum) > 1e-4)
            N = normSum;
        else
            N = reconstructDepthNormal(uv, V);
    }
    N = normalize(N);
    if (dot(N, V) < 0.0) N = -N;

    float4 eyePos = float4(p * viewSign.xyz, 1.0);
    float3 worldPos = float3(dot(eyePos, invViewRow0), dot(eyePos, invViewRow1), dot(eyePos, invViewRow2));
    float3 N_eye = N * viewSign.xyz;
    float3 worldNormal = normalize(float3(dot(N_eye, invViewRow0.xyz), dot(N_eye, invViewRow1.xyz), dot(N_eye, invViewRow2.xyz)));

    float3 L_view = dot(sunLightView.xyz, sunLightView.xyz) > 1e-4 ? normalize(sunLightView.xyz) : float3(0, 1, 0);
    float NdotL = dot(N, L_view);
    float dirFacing = hasDir ? smoothstep(0.0, 0.16, NdotL) : 0.0;

    float3 toPoint = pointLightPos.xyz - worldPos;
    float ptDist = length(toPoint);
    float3 L_pt = ptDist > 1e-4 ? (toPoint / ptDist) : float3(0, 1, 0);
    float ptNdotL = dot(worldNormal, L_pt);
    float ptRangeFade = hasPoint ? saturate(1.0 - pow(saturate(ptDist / max(pointLightPos.w, 1.0)), 4.0)) : 0.0;
    float ptFacing = (hasPoint && ptRangeFade > 0.001) ? smoothstep(0.0, 0.16, ptNdotL) : 0.0;

    if (dirFacing <= 0.001 && ptFacing <= 0.001) return color;

    float rotAngle = shadowIGN(position.xy) * 6.2831853;

    // 1. Directional shadows (CSM + 4096x4096 player car + Bend SSS).
    float dirVis = 1.0;
    if (dirFacing > 0.001)
    {
        float slope = saturate(1.0 - max(NdotL, 0.0));
        float csmVis = 1.0;
        if (hasCSM)
        {
            if (eyeZ <= sunDepthRanges[0].w)
            {
                csmVis = sampleSunCascade(worldPos, worldNormal, slope, 0, rotAngle);
                if (sunDepthRanges[1].w > sunDepthRanges[1].z && eyeZ > sunDepthRanges[1].z)
                {
                    float blend = saturate((eyeZ - sunDepthRanges[1].z) / max(sunDepthRanges[0].w - sunDepthRanges[1].z, 0.01));
                    float v1 = sampleSunCascade(worldPos, worldNormal, slope, 1, rotAngle);
                    csmVis = lerp(csmVis, v1, blend);
                }
            }
            else if (sunDepthRanges[1].w > sunDepthRanges[1].z && eyeZ <= sunDepthRanges[1].w)
            {
                csmVis = sampleSunCascade(worldPos, worldNormal, slope, 1, rotAngle);
                if (sunDepthRanges[2].w > sunDepthRanges[2].z && eyeZ > sunDepthRanges[2].z)
                {
                    float blend = saturate((eyeZ - sunDepthRanges[2].z) / max(sunDepthRanges[1].w - sunDepthRanges[2].z, 0.01));
                    float v2 = sampleSunCascade(worldPos, worldNormal, slope, 2, rotAngle);
                    csmVis = lerp(csmVis, v2, blend);
                }
            }
            else if (sunDepthRanges[2].w > sunDepthRanges[2].z && eyeZ <= sunDepthRanges[2].w)
            {
                csmVis = sampleSunCascade(worldPos, worldNormal, slope, 2, rotAngle);
            }
            float farFade = smoothstep(sunForward.w, sunForward.w * 0.82, eyeZ);
            csmVis = lerp(1.0, csmVis, farFade);
        }

        float playerVis = hasPlayer ? samplePlayerShadow(worldPos, worldNormal, slope, rotAngle) : 1.0;

        if (hasSSS)
        {
            float sssFade = smoothstep(100.0, 45.0, eyeZ) * saturate(sunLightView.w);
            sssVis = lerp(1.0, saturate(sssVis), sssFade);
        }
        else
        {
            sssVis = 1.0;
        }
        dirVis = min(min(csmVis, playerVis), sssVis);
    }

    // 2. Local omni-directional point light shadows (6-face 1536x1536 PCSS cubemap).
    float ptVis = 1.0;
    if (ptFacing > 0.001)
    {
        ptVis = samplePointShadowPCSS(worldPos, worldNormal, ptNdotL, rotAngle);
    }

    float3 linColor = decodeSRGB(max(color.rgb, 0.0));
    float4 specBuf = hasPbrSpec ? pbrSpec.SampleLevel(specSampler, uv, 0) : float4(0, 0, 0, 0);
    float3 diffShadow = float3(1.0, 1.0, 1.0);
    float specShadow = 1.0;

    if (hasPoint)
    {
        // Physically-based multi-light transmittance ratio: each active light (directional +
        // overhead/local point light) modulates its own share of the surface irradiance so
        // overlapping lights produce natural penumbrae, warm/cool fill, and deep umbra where
        // all lights are blocked (e.g. directly beneath a parked car and its tires).
        float ptAtt = 1.0 / max(pointLightAtten.x + ptDist * (pointLightAtten.y + ptDist * pointLightAtten.z), 0.15);
        float dirE = hasDir ? max(pointShadowProj.w, options.x) * max(NdotL, 0.05) * dirFacing : 0.0;
        float ptE = pointLightColor.w * ptAtt * ptRangeFade * max(ptNdotL, 0.05) * ptFacing;
        float ambFloor = isParked ? 0.22 : 0.28;
        float unshadowed = ambFloor + dirE + ptE;
        float shadowed = ambFloor + dirE * dirVis + ptE * ptVis;
        float lightRatio = saturate(shadowed / max(unshadowed, 1e-4));
        float shadowFactor = saturate(1.0 - lightRatio);
        if (shadowFactor <= 0.0005) return color;

        float3 shadowTint = isParked ? float3(0.96, 0.97, 1.0) : float3(0.88, 0.94, 1.06);
        diffShadow = lerp(float3(1.0, 1.0, 1.0), shadowTint, shadowFactor) * lightRatio;
        specShadow = lerp(1.0, isParked ? 0.42 : 0.68, shadowFactor);
    }
    else
    {
        float shadowFactor = (1.0 - dirVis) * dirFacing;
        if (shadowFactor <= 0.0005) return color;

        float directDarken = isParked
            ? clamp(options.x * 1.15, 0.48, 0.72)
            : clamp(options.x * 1.45, 0.58, 0.85);
        float3 skyTint = isParked ? float3(1.0, 1.0, 1.0) : float3(0.88, 0.94, 1.06);
        diffShadow = lerp(float3(1.0, 1.0, 1.0), (1.0 - directDarken) * skyTint, shadowFactor);
        specShadow = lerp(1.0, 0.72, shadowFactor);
    }

    if (hasPbrSpec && specBuf.a > 0.001)
    {
        float3 specIbl = min(max(specBuf.rgb, 0.0), linColor);
        float3 diffusePart = max(linColor - specIbl, 0.0);
        float3 finalLin = min(diffusePart * diffShadow + specIbl * specShadow, linColor);
        color.rgb = encodeSRGB(max(finalLin, 0.0));
    }
    else
    {
        color.rgb = encodeSRGB(max(min(linColor * diffShadow, linColor), 0.0));
    }
    return color;
#else
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw)) return color;
    float depth = sceneDepth.SampleLevel(depthSampler, uv, 0);
    if (depth <= 0 || depth >= 1) return color;
    float eyeZ = abs((clipZW.z - depth * clipZW.w) / (depth * clipZW.y - clipZW.x));
    float distFade = 1.0 - smoothstep(100.0, 180.0, eyeZ);
    if (distFade <= 0.001) return color;

    float3 p = float3((uv * float2(2,-2) + float2(-1,1) - focalOffset.zw) * eyeZ / focalOffset.xy, eyeZ);
    float3 V = normalize(-p);

    float ao = 1;
    float3 B = 0;
    float3 N = 0;
    if (abs(options.w - 1.0) < 0.05)
    {
        float4 vis = visibility.Load(int3(pixel, 0));
        float4 surf = surfaces.Load(int3(pixel, 0));
        ao = vis.x;
        B = vis.yzw;
        N = surf.xyz;
    }
    else
    {
        // Joint plane/depth bilateral upsample for both AO visibility and view-space bent normal,
        // with closest-depth fallback so tire/silhouette boundaries never flash to unoccluded 1.0.
        float2 coord = uv * options.yz - .5;
        int2 base = int2(floor(coord));
        float2 f = frac(coord);
        float weight = 0, aoSum = 0;
        float3 bentSum = 0, normSum = 0;
        float bestDepthDiff = 1e20;
        float bestAo = 1.0;
        float3 bestBent = 0;
        [unroll] for (int y = 0; y < 2; ++y) [unroll] for (int x = 0; x < 2; ++x)
        {
            int2 q = base + int2(x, y);
            if (any(q < 0) || any(q >= int2(options.yz))) continue;
            float4 surface = surfaces.Load(int3(q, 0));
            if (surface.w >= 1) continue;
            float z = 1 / (1 - surface.w);
            float4 vis = visibility.Load(int3(q, 0));
            float bentLen = length(vis.yzw);
            float3 tapBent = (all(isfinite(vis.yzw)) && bentLen > 0.5) ? (vis.yzw / bentLen) : surface.xyz;
            float dz = abs(z - eyeZ);
            if (dz < bestDepthDiff)
            {
                bestDepthDiff = dz;
                bestAo = vis.x;
                bestBent = tapBent;
            }
            float2 tapUV = (float2(q) + 0.5) / options.yz;
            float3 tap = float3((tapUV * float2(2,-2) + float2(-1,1) - focalOffset.zw) * z / focalOffset.xy, z);
            float w = (x ? f.x : 1 - f.x) * (y ? f.y : 1 - f.y);
            w *= saturate(1 - abs(dot(tap - p, surface.xyz)) / max(.012, eyeZ * .003));
            w *= saturate(1 - dz / max(.5, eyeZ * .025));
            aoSum += w * vis.x;
            if (all(isfinite(vis.yzw)) && bentLen > 0.5) bentSum += w * tapBent;
            normSum += w * surface.xyz;
            weight += w;
        }
        if (weight > .001)
        {
            ao = aoSum / weight;
            B = bentSum;
            N = normSum;
        }
        else if (bestDepthDiff < 1e19)
        {
            ao = bestAo;
            B = bestBent;
            N = reconstructDepthNormal(uv, V);
        }
        else
        {
            return color;
        }
    }

    if (dot(N, N) < 1e-4) return color;
    N = normalize(N);
    if (dot(N, V) < 0) N = -N;
    B = (all(isfinite(B)) && dot(B, B) > 1e-4) ? normalize(B) : N;
    if (dot(B, N) <= 0) B = N;

    ao = lerp(1.0, saturate(ao), distFade);
    B = normalize(lerp(N, B, distFade));
    if (ao >= 0.999) return color;

    float aoVis = pow(ao, options.x);
    float occAmount = saturate(1.0 - aoVis);
    uint flags = uint(sunLight.w + 0.5);
    bool bentEnabled = (flags & 1u) != 0u;
    bool hasSpecBuf = (flags & 2u) != 0u;

    float NoV = max(dot(N, V), 0.001);
    float3 R = reflect(-V, N);

    // Bent-normal sky/hemisphere directional diffuse IBL modulation:
    // uses live GPU stageIbl sky-to-ground luminance ratio so sunny blue-sky stages
    // cast deeper sky-occlusion contrast under overhangs than dark overcast/night stages.
    StageIblData ibl = loadStageIbl(stageIbl);
    float3 skyUp = dot(viewUp.xyz, viewUp.xyz) > 0.25 ? normalize(viewUp.xyz) : float3(0, 1, 0);
    float groundLuma = dot(ibl.skyGround, float3(0.2126, 0.7152, 0.0722));
    float skyLuma = max(ibl.skyLuma, ibl.horizonLuma);
    float hemiFloor = stageIblValid(ibl) ? clamp(groundLuma / max(skyLuma, 0.025), 0.22, 0.62) : 0.32;
    float hemiN = lerp(hemiFloor, 1.0, saturate(dot(N, skyUp) * 0.5 + 0.5));
    float hemiB = lerp(hemiFloor, 1.0, saturate(dot(B, skyUp) * 0.5 + 0.5));
    float bentDiffShift = bentEnabled ? clamp(hemiB / max(hemiN, 0.12), 0.50, 1.0) : 1.0;

    float3 linColor = decodeSRGB(max(color.rgb, 0));
    float4 specBuf = hasSpecBuf ? pbrSpec.SampleLevel(specSampler, uv, 0) : float4(0, 0, 0, 0);
    float rough = specBuf.a;

    if (rough > 0.001)
    {
        // Exact PBR+IBL separation: modulate diffuse with multi-bounce AO + bent-normal sky shift,
        // and crush false specular/IBL reflections with bent-normal cone-intersection specular occlusion.
        float3 specIbl = min(max(specBuf.rgb, 0), linColor);
        float3 diffusePart = max(linColor - specIbl, 0);

        float sunProtect = 0;
        float sunShare = saturate(viewUp.w);
        if (sunShare > 0.01 && dot(sunLight.xyz, sunLight.xyz) > 0.25)
        {
            float3 L = normalize(sunLight.xyz);
            float NoL = saturate(dot(N, L));
            float BoL = bentEnabled ? saturate(dot(B, L)) : NoL;
            // Preserve open sunlit diffuse, but let deep contact occlusion under cars and tires stay dark.
            sunProtect = sunShare * NoL * lerp(1.0, saturate(BoL / max(NoL, 0.05)), 0.5) * 0.35 * smoothstep(0.15, 0.72, aoVis);
        }

        float3 multiBounce = lerp(float3(aoVis, aoVis, aoVis), gtaoMultiBounce(aoVis, saturate(diffusePart * 1.35)), 0.50);
        float3 diffFactor = lerp(multiBounce * bentDiffShift, float3(1, 1, 1), sunProtect);

        // Lagarde specular occlusion baseline + Jimenez/Gotanda bent-normal reflection cone intersection.
        float specOccBase = saturate(pow(NoV + aoVis, exp2(-16.0 * rough - 1.0)) - 1.0 + aoVis);
        float specOcc = specOccBase;
        if (bentEnabled)
        {
            float cosAperture = sqrt(saturate(1.0 - aoVis));
            float lobeWidth = lerp(0.05, 0.42, rough * rough);
            float coneAlign = saturate((dot(R, B) - cosAperture + lobeWidth) / max(1.0 - cosAperture + lobeWidth, 0.08));
            float bentWeight = smoothstep(0.02, 0.28, occAmount);
            specOcc = lerp(specOccBase, specOccBase * lerp(0.05, 1.0, coneAlign), bentWeight);
        }

        float3 finalLin = min(diffusePart * diffFactor + specIbl * specOcc, linColor);
        color.rgb = encodeSRGB(max(finalLin, 0));
    }
    else
    {
        // Non-PBR or non-table meshes (e.g. pbr=false, or non-table reflective wheels):
        // multi-bounce colored AO + bent-normal sky shift + grazing Fresnel specular cone occlusion.
        float3 multiBounce = lerp(float3(aoVis, aoVis, aoVis), gtaoMultiBounce(aoVis, saturate(linColor * 1.25)), 0.50);
        float bentFactor = bentDiffShift;
        if (bentEnabled)
        {
            float cosAperture = sqrt(saturate(1.0 - aoVis));
            float coneAlign = saturate((dot(R, B) - cosAperture + 0.16) / max(1.0 - cosAperture + 0.16, 0.1));
            float bentWeight = smoothstep(0.04, 0.32, occAmount);
            float grazing = pow(1.0 - NoV, 3.0) * 0.45;
            bentFactor *= lerp(1.0, lerp(0.42, 1.0, coneAlign), bentWeight * (0.35 + grazing));
        }
        float3 finalLin = min(linColor * multiBounce * bentFactor, linColor);
        color.rgb = encodeSRGB(max(finalLin, 0));
    }
    return color;
#endif
}
