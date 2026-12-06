Texture2D<float> sceneDepth : register(t0, space2);
Texture2D<float4> ssrSurface : register(t1, space2);
SamplerState pointClamp : register(s0, space2);
SamplerState surfacePoint : register(s1, space2);
cbuffer Settings : register(b0, space3) { float4 clipZW, focalOffset, texel, viewSign; };

float3 decodeOctNormal(float2 e)
{
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
        v.xy = (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    return normalize(v);
}

float3 surfaceAt(int2 coord, float2 invDepthSize)
{
    float d = sceneDepth.Load(int3(coord, 0));
    if (d <= 0 || d >= 1) return 0;
    float2 uv = (float2(coord) + 0.5) * invDepthSize;
    float z = abs((clipZW.z - d * clipZW.w) / (d * clipZW.y - clipZW.x));
    return float3((uv * float2(2, -2) + float2(-1, 1) - focalOffset.zw) * z / focalOffset.xy, z);
}

// Choose the neighbor closest in depth so a silhouette does not tilt the receiver plane.
float3 difference(float3 p, float3 minus, float3 plus)
{
    if (plus.z <= 0 || (minus.z > 0 && abs(p.z - minus.z) < abs(plus.z - p.z)))
        return minus.z > 0 ? p - minus : 0;
    return plus - p;
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    uint dw, dh;
    sceneDepth.GetDimensions(dw, dh);
    int2 depthSize = int2(dw, dh);
    float2 invDepthSize = 1.0 / float2(depthSize);
    // Center-aligned mapping into the full-resolution depth buffer supports both
    // integer and fractional scale ratios (e.g. 5x depth -> 2x AO geometry) and
    // matches (q + 0.5) / aoSize in all downstream bilateral upsamplers.
    int2 stepPx = max(int2(round(float2(depthSize) * texel.xy)), int2(1, 1));
    int2 c = clamp(int2(position.xy * float2(depthSize) * texel.xy), int2(0, 0), depthSize - 1);
    float3 p = surfaceAt(c, invDepthSize);
    if (p.z <= 0) return float4(0, 0, 0, 1);
    int2 xm = int2(max(c.x - stepPx.x, 0), c.y);
    int2 xp = int2(min(c.x + stepPx.x, depthSize.x - 1), c.y);
    int2 ym = int2(c.x, max(c.y - stepPx.y, 0));
    int2 yp = int2(c.x, min(c.y + stepPx.y, depthSize.y - 1));
    float3 dx = difference(p, surfaceAt(xm, invDepthSize), surfaceAt(xp, invDepthSize));
    float3 dy = difference(p, surfaceAt(ym, invDepthSize), surfaceAt(yp, invDepthSize));
    float3 nGeom = cross(dx, dy);
    nGeom *= rsqrt(max(dot(nGeom, nGeom), 1e-30));
    nGeom = dot(nGeom, p) > 0 ? -nGeom : nGeom;
    if (viewSign.w > 0.5)
    {
        float4 surf = ssrSurface.Load(int3(c, 0));
        if (surf.a > 0.001)
        {
            float3 V = normalize(-p);
            float3 n = normalize(decodeOctNormal(surf.rg) * viewSign.xyz);
            float ndv = dot(n, V);
            if (ndv < 0.02) n = normalize(n + (0.02 - ndv) * V);
            // Reject stale background normals that disagree sharply with the actual depth surface.
            if (dot(n, nGeom) > 0.35)
                return float4(n, 1 - 1 / p.z);
        }
    }
    return float4(nGeom, 1 - 1 / p.z);
}
