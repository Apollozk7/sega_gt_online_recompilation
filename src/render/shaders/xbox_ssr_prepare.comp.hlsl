// Prepares full-resolution Xbox scene buffers for AMD FidelityFX SSSR + Reflection Denoiser.
// Converts Xbox finite-far depth to infinite-far (1 - near / z), decodes smooth view-space
// normals (with depth-derived fallback for background geometry), packs physical Fresnel
// reflection weight + roughness, and clamps the linear cubemap fallback to scene radiance.
#include "srgb.hlsli"

Texture2D<float> sceneDepth : register(t0, space0);
Texture2D<float4> pbrSpec : register(t1, space0);
Texture2D<float4> ssrSurface : register(t2, space0);
Texture2D<float4> baseline : register(t3, space0);
Texture2D<float4> geometry : register(t4, space0);
Texture2D<float4> sceneColor : register(t5, space0);

SamplerState pointClamp : register(s0, space0);
SamplerState specSampler : register(s1, space0);
SamplerState surfaceSampler : register(s2, space0);
SamplerState baselineSampler : register(s3, space0);
SamplerState geomSampler : register(s4, space0);
SamplerState colorSampler : register(s5, space0);

RWTexture2D<float> outDepth : register(u0, space1);
RWTexture2D<float4> outNormals : register(u1, space1);
RWTexture2D<float4> outMaterial : register(u2, space1);
RWTexture2D<float4> outBaseline : register(u3, space1);

cbuffer PrepareConstants : register(b0, space2)
{
    float4 clipZW;
    float4 focalOffset;   // focal.x, focal.y, offset.x, offset.y
    float4 viewSignFlags; // sx, sy, sz, flags (1=ssrSurface, 2=baseline, 4=hdr, 8=parked)
    float4 frameInfo;     // width, height, invW, invH
    float4 mirrorRect;    // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
    float4 nearParams;    // nearZ, 0, 0, 0
};

float linearDepth(float rawDepth)
{
    if (rawDepth <= 0.0 || rawDepth >= 1.0) return 0.0;
    return abs((clipZW.z - rawDepth * clipZW.w) / (rawDepth * clipZW.y - clipZW.x));
}

float3 viewPositionAtUV(float2 uv, int2 fullDims)
{
    int2 c = clamp(int2(uv * float2(fullDims)), int2(0, 0), fullDims - 1);
    float z = linearDepth(sceneDepth.Load(int3(c, 0)));
    if (z <= 0.0) return 0.0;
    return float3((uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - focalOffset.zw) * z / focalOffset.xy, z);
}

float3 closestDiff(float3 p, float3 minus, float3 plus)
{
    if (plus.z <= 0.0 || (minus.z > 0.0 && abs(p.z - minus.z) < abs(plus.z - p.z)))
        return minus.z > 0.0 ? p - minus : 0.0;
    return plus - p;
}

float3 decodeOctNormal(float2 e)
{
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
        v.xy = (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return normalize(v);
}

[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
    int2 dims = int2(frameInfo.xy + 0.5);
    if (any(int2(pixel) >= dims)) return;

    float2 uv = (float2(pixel) + 0.5) * frameInfo.zw;
    bool inMirror = mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw);

    uint fw, fh;
    sceneDepth.GetDimensions(fw, fh);
    int2 fullDims = int2(fw, fh);
    int2 fullPx = (fw == uint(dims.x) && fh == uint(dims.y))
        ? int2(pixel)
        : clamp(int2(uv * float2(fullDims)), int2(0, 0), fullDims - 1);

    float rawDepth = sceneDepth.Load(int3(fullPx, 0));
    float z = inMirror ? 0.0 : linearDepth(rawDepth);
    if (z <= 0.0)
    {
        outDepth[pixel] = 1.0;
        outNormals[pixel] = float4(0.0, 0.0, -1.0, 0.0);
        outMaterial[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        outBaseline[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float nearZ = max(nearParams.x, 0.01);
    float infDepth = saturate(1.0 - nearZ / max(z, nearZ));
    outDepth[pixel] = infDepth;

    uint flags = uint(viewSignFlags.w + 0.5);
    bool hasSsrSurface = (flags & 1u) != 0u;
    bool hasBaseline = (flags & 2u) != 0u;
    bool parked = (flags & 8u) != 0u;

    float3 p = float3((uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - focalOffset.zw) * z / focalOffset.xy, z);
    float3 viewDir = normalize(p);

    float3 N = 0.0;
    float ssrWeight = 0.0;
    float ssrRough = 1.0;
    float3 fallbackRefl = 0.0;
    bool gotNormal = false;
    bool gotMaterial = false;

    if (hasSsrSurface)
    {
        float4 surf = ssrSurface.Load(int3(fullPx, 0));
        float rawRough = abs(surf.a);
        if (rawRough > 0.001)
        {
            float3 eyeN = decodeOctNormal(surf.rg);
            N = normalize(eyeN * viewSignFlags.xyz);
            float ndv = dot(N, -viewDir);
            if (ndv < 0.02) N = normalize(N + (0.02 - ndv) * (-viewDir));
            gotNormal = true;
            if (surf.b > 0.004 && rawRough < 0.55)
            {
                ssrWeight = surf.b;
                ssrRough = rawRough;
                fallbackRefl = max(pbrSpec.Load(int3(fullPx, 0)).rgb, 0.0);
                gotMaterial = true;
            }
        }
    }

    if (!gotMaterial && hasBaseline)
    {
        float4 car = baseline.Load(int3(fullPx, 0));
        if (car.a >= 0.0 && abs(car.a - rawDepth) <= max(1e-6, rawDepth * 1e-3))
        {
            float strength = saturate(max(car.r, max(car.g, car.b)));
            if (strength >= 0.01)
            {
                float4 g = geometry.SampleLevel(geomSampler, uv, 0);
                if (g.a < 1.0 && dot(g.xyz, g.xyz) >= 0.25)
                {
                    N = normalize(g.xyz);
                    if (dot(N, viewDir) > 0.0) N = -N;
                    gotNormal = true;
                }
                ssrWeight = saturate(max(strength, 0.28));
                ssrRough = 0.08;
                fallbackRefl = max(car.rgb, 0.0);
                gotMaterial = true;
            }
        }
    }

    // Reconstruct a view-space surface normal from depth for non-reflective scene
    // receivers (walls, ceiling, pillars, terrain) so FFX_SSSR_ValidateHit can
    // reject back-face hits accurately anywhere on screen.
    if (!gotNormal)
    {
        float3 dx = closestDiff(p, viewPositionAtUV(uv - float2(frameInfo.z, 0.0), fullDims),
                                   viewPositionAtUV(uv + float2(frameInfo.z, 0.0), fullDims));
        float3 dy = closestDiff(p, viewPositionAtUV(uv - float2(0.0, frameInfo.w), fullDims),
                                   viewPositionAtUV(uv + float2(0.0, frameInfo.w), fullDims));
        float3 gn = cross(dx, dy);
        float len2 = dot(gn, gn);
        if (len2 > 1e-20)
        {
            N = gn * rsqrt(len2);
            if (dot(N, viewDir) > 0.0) N = -N;
        }
        else
        {
            N = -viewDir;
        }
    }

    // Distance and roughness attenuation so distant geometry and matte surfaces stay on cubemap/IBL.
    float roughFade = 1.0 - smoothstep(0.32, 0.55, ssrRough);
    float distFade = parked ? 1.0 : (1.0 - smoothstep(45.0, 95.0, z));
    ssrWeight *= roughFade * distFade;

    outNormals[pixel] = float4(N, 0.0);
    if (!gotMaterial || ssrWeight <= 0.004 || ssrRough >= 0.55)
    {
        outMaterial[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        outBaseline[pixel] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 sceneLin = decodeSRGB(max(sceneColor.SampleLevel(colorSampler, uv, 0).rgb, 0.0));
    // Preserve baseline IBL hue when AO, contact shadows, or alpha blending attenuate sceneColor
    // below pre-AO pbrSpec: scale uniformly instead of per-channel min(), which crushes minor
    // channels (e.g. green on red/purple surfaces) to zero and hyper-saturates SSR composites.
    float fbMax = max(fallbackRefl.r, max(fallbackRefl.g, fallbackRefl.b));
    float fbScale = 1.0;
    if (fbMax > 1e-4)
    {
        float3 ratios = float3(
            fallbackRefl.r > 1e-4 ? sceneLin.r / fallbackRefl.r : 1.0,
            fallbackRefl.g > 1e-4 ? sceneLin.g / fallbackRefl.g : 1.0,
            fallbackRefl.b > 1e-4 ? sceneLin.b / fallbackRefl.b : 1.0);
        fbScale = saturate(min(ratios.r, min(ratios.g, ratios.b)));
    }
    float ssrOcc = lerp(1.0, fbScale, smoothstep(0.01, 0.08, fbMax));
    float effWeight = ssrWeight * ssrOcc;
    outMaterial[pixel] = float4(effWeight, effWeight, effWeight, clamp(ssrRough, 0.015, 0.55));
    outBaseline[pixel] = float4(fallbackRefl * fbScale, 0.0);
}
