Texture2D<float4> scene : register(t0, space2);
SamplerState sceneSampler : register(s0, space2);

cbuffer Settings : register(b0, space3)
{
    float2 texel;
    float hdr;
    float comparison;
};

struct Input
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float luminance(float3 rgb)
{
    float y = dot(max(rgb, 0), float3(0.299, 0.587, 0.114));
    // Perceptual edge detection without clipping HDR samples used for filtering.
    return hdr != 0 ? sqrt(y / (1 + y)) : y;
}

float sampleLuma(float2 uv)
{
    return luminance(scene.SampleLevel(sceneSampler, uv, 0).rgb);
}

float4 main(Input input) : SV_Target0
{
    float2 uv = input.uv;
    float4 center = scene.SampleLevel(sceneSampler, uv, 0);
    // Comparison copies without AA and confines the linear HDR surface to SDR range.
    if (comparison != 0)
        return float4(saturate(center.rgb), center.a);
    float m = luminance(center.rgb);
    float n = sampleLuma(uv - float2(0, texel.y));
    float s = sampleLuma(uv + float2(0, texel.y));
    float w = sampleLuma(uv - float2(texel.x, 0));
    float e = sampleLuma(uv + float2(texel.x, 0));
    float low = min(m, min(min(n, s), min(w, e)));
    float high = max(m, max(max(n, s), max(w, e)));
    float range = high - low;
    // High quality: low contrast threshold and full subpixel smoothing.
    if (range < max(0.015625, high * 0.0625))
        return center;
    float nw = sampleLuma(uv + texel * float2(-1, -1));
    float ne = sampleLuma(uv + texel * float2(1, -1));
    float sw = sampleLuma(uv + texel * float2(-1, 1));
    float se = sampleLuma(uv + texel * float2(1, 1));
    float horizontal = abs(nw + sw - 2 * w) + 2 * abs(n + s - 2 * m) + abs(ne + se - 2 * e);
    float vertical = abs(nw + ne - 2 * n) + 2 * abs(w + e - 2 * m) + abs(sw + se - 2 * s);
    bool alongX = horizontal >= vertical;
    float minusLuma = alongX ? n : w;
    float plusLuma = alongX ? s : e;
    float minusGradient = abs(minusLuma - m), plusGradient = abs(plusLuma - m);
    bool towardMinus = minusGradient >= plusGradient;
    float gradient = max(minusGradient, plusGradient);
    float boundaryLuma = 0.5 * (m + (towardMinus ? minusLuma : plusLuma));
    float2 across = alongX ? float2(0, texel.y) : float2(texel.x, 0);
    across *= towardMinus ? -1 : 1;
    float2 along = alongX ? float2(texel.x, 0) : float2(0, texel.y);
    float2 edge = uv + across * 0.5;
    float2 a = edge, b = edge;
    float la = 0, lb = 0;
    bool foundA = false, foundB = false;
    // Trace both ends of the edge; fine initial steps preserve small details.
    const float steps[12] = {1, 1, 1, 1, 1, 1.5, 2, 2, 2, 2, 4, 8};
    [unroll] for (int i = 0; i < 12; ++i)
    {
        if (!foundA)
        {
            a -= along * steps[i];
            la = sampleLuma(a) - boundaryLuma;
            foundA = abs(la) >= gradient * 0.25;
        }
        if (!foundB)
        {
            b += along * steps[i];
            lb = sampleLuma(b) - boundaryLuma;
            foundB = abs(lb) >= gradient * 0.25;
        }
        if (foundA && foundB)
            break;
    }
    float da = alongX ? uv.x - a.x : uv.y - a.y;
    float db = alongX ? b.x - uv.x : b.y - uv.y;
    bool nearestA = da < db;
    float edgeOffset = 0.5 - min(da, db) / max(da + db, 0.000001);
    bool correctSide = ((nearestA ? la : lb) < 0) != (m - boundaryLuma < 0);
    if (!correctSide)
        edgeOffset = 0;
    float neighborhood = (2 * (n + s + w + e) + nw + ne + sw + se) / 12;
    float subpixel = saturate(abs(neighborhood - m) / range);
    subpixel = subpixel * subpixel * (3 - 2 * subpixel);
    subpixel *= subpixel; // strength 1.0
    float3 result = scene.SampleLevel(sceneSampler, uv + across * max(edgeOffset, subpixel), 0).rgb;
    return float4(result, center.a);
}
