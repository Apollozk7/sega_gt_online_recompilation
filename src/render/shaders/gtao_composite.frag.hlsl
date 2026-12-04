// Joint depth/normal bilateral denoise and reconstruction to full resolution.
// R stores ambient visibility; GBA stores the filtered view-space bent normal.
Texture2D<float4> sceneNormals : register(t0, space2);
#ifdef XBOX_AO
Texture2D<float4> sceneDepth : register(t1, space2);
#define SURFACE_DEPTH(pixel) sceneDepth.Load(int3(pixel, 0)).w
#else
Texture2D<float> sceneDepth : register(t1, space2);
#define SURFACE_DEPTH(pixel) sceneDepth.Load(int3(pixel, 0))
#endif
Texture2D<float4> visibility : register(t2, space2);
Texture2D<float4> bentDirections : register(t3, space2);
SamplerState bentSampler : register(s3, space2);
SamplerState normalSampler : register(s0, space2);
SamplerState depthSampler : register(s1, space2);
SamplerState aoSampler : register(s2, space2);

cbuffer Settings : register(b0, space3)
{
    float4 projection;
    float4 options;
    float4 cameraJitter;
};

struct Input
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float3 unpackNormal(float2 p)
{
    float3 n = float3(p, 1 - abs(p.x) - abs(p.y));
    float t = saturate(-n.z);
    n.xy += float2(n.x >= 0 ? -t : t, n.y >= 0 ? -t : t);
    return normalize(n);
}

float4 main(Input input) : SV_Target0
{
    int2 pixel = int2(input.position.xy);
#ifdef XBOX_AO
    float4 centerSurf = sceneNormals.Load(int3(pixel, 0));
    float depth = centerSurf.w;
    if (depth >= 0.999999)
        return float4(1, 0, 0, 0);
    float z = projection.z / max(1 - depth, 1e-7);
    float3 n = centerSurf.xyz;
#else
    float depth = SURFACE_DEPTH(pixel);
    if (depth >= 0.999999)
        return float4(1, 0, 0, 0);
    float z = projection.z / max(1 - depth, 1e-7);
    float3 n = sceneNormals.Load(int3(pixel, 0)).xyz;
#endif
    n *= rsqrt(max(dot(n, n), 1e-12));
    if (z > 185.0)
        return float4(1, n);
    uint w, h;
    visibility.GetDimensions(w, h);
    int2 size = int2(w, h), center = pixel / 2;
    float weighted = 0, weights = 0;
    float3 bent = 0;
    float bestScore = 1e20;
    float bestAo = 1;
    float3 bestBent = n;
    // Sloping surfaces can legitimately change depth across the filter. Measure
    // separation along the receiver's plane, rather than rejecting road slopes.
    float2 invFocal = 1.0 / projection.xy;
    float3 p = float3((input.uv * float2(2, -2) + float2(-1, 1) - cameraJitter.xy) * z * invFocal, z);
    float footprint = z * max(options.x * invFocal.x, options.y * invFocal.y);
    float invPlaneDenom = 1.0 / max(footprint * 1.5, max(0.015, min(projection.w * 0.05, z * 0.006)));
    float invDepthDenom = 1.0 / max(projection.w * 0.5, z * 0.02);
    float invScoreZ = 1.0 / max(z, 0.25);
    bool useBent = options.z != 0;
    [unroll] for (int y = -1; y <= 1; ++y)[unroll] for (int x = -1; x <= 1; ++x)
    {
        int2 q = center + int2(x, y);
        if (any(q < 0) || any(q >= size))
            continue;
        float4 tap = visibility.Load(int3(q, 0));
        if (tap.y <= 0)
            continue;
        float3 tapNormal = unpackNormal(tap.zw);
        float normalDot = saturate(dot(n, tapNormal));
        float nd2 = normalDot * normalDot;
        float normalWeight = nd2 * nd2 * nd2;
        // The selected texel lies within half a pixel of the block center.
        // Account for that footprint in the plane threshold, avoiding four
        // extra full-resolution depth reads per tap.
        float2 uv = (q * 2 + 1.0) * options.xy;
        float3 sampleP =
            float3((uv * float2(2, -2) + float2(-1, 1) - cameraJitter.xy) * tap.y * invFocal, tap.y);
        float planeDistance = abs(dot(sampleP - p, n));
        float depthDiff = abs(tap.y - z);
        float2 offset = (q * 2 + 1.0 - input.position.xy) * 0.5;
        float offsetSq = dot(offset, offset);
        float weight = normalWeight * exp(-(planeDistance * invPlaneDenom + depthDiff * invDepthDenom + offsetSq * 0.14));
        float score = depthDiff * invScoreZ + (1.0 - normalDot) * 0.5 + offsetSq * 0.02;
        float3 tapBent = n;
        bool tapBentValid = false;
        if (useBent)
        {
            float3 tb = bentDirections.Load(int3(q, 0)).xyz;
            tapBentValid = all(isfinite(tb)) && dot(tb, tb) > 0.25;
            if (tapBentValid)
            {
                tapBent = tb;
                bent += tb * weight;
            }
        }
        if (score < bestScore)
        {
            bestScore = score;
            bestAo = tap.x;
            if (useBent)
                bestBent = tapBent;
        }
        weighted += tap.x * weight;
        weights += weight;
    }
    float3 direction = weights > 1e-4 ? (dot(bent, bent) > 1e-8 ? normalize(bent) : n) : normalize(bestBent);
    if (dot(direction, n) <= 0)
        direction = n;
    float ao = weights > 1e-4 ? saturate(weighted / weights) : saturate(bestAo);
    // An unoccluded surface must keep its geometric normal, including at zero intensity.
    direction = normalize(lerp(n, direction, saturate((1 - ao) * 4)));
    return float4(ao, direction);
}
