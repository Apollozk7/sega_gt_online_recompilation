Texture2D<float> depth : register(t0, space2);
Texture2D<float4> blurred : register(t1, space2);
Texture2D<float4> sharp : register(t2, space2);
SamplerState depthSampler : register(s0, space2);
SamplerState blurSampler : register(s1, space2);
SamplerState sharpSampler : register(s2, space2);
cbuffer Factors : register(b0, space3) { float4 factor[5]; }

// The Xbox samples D24S8 through a color view. Filter the individual
// depth bytes before the combiner, preserving carries between adjacent texels.
float2 depthBytes(int2 pixel, int2 dimensions)
{
    float z = depth.Load(int3(clamp(pixel, int2(0, 0), dimensions - 1), 0));
    if (factor[4].w > 0.0)
    {
        float zRev = factor[4].z > 0.5 ? z : (1.0 - z);
        z = (factor[4].w * (1.0 - zRev)) / max(factor[4].w + zRev, 1e-12);
    }
    else if (factor[4].z > 0.5)
    {
        z = 1.0 - z;
    }
    uint d = uint(round(saturate(z) * 16777215.0));
    return float2((d >> 8) & 255, d >> 16) / 255.0;
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0, float4 colorUV : TEXCOORD1) : SV_Target0
{
    if (factor[0].z > 0.5)
    {
        return float4(sharp.SampleLevel(sharpSampler, colorUV.zw, 0).rgb, 0);
    }
    uint w, h;
    depth.GetDimensions(w, h);
    int2 dims = int2(w, h);
    float2 coord = uv * dims - 0.5;
    int2 p = int2(floor(coord));
    float2 f = frac(coord);
    float2 bytes = lerp(lerp(depthBytes(p, dims), depthBytes(p + int2(1,0), dims), f.x),
                        lerp(depthBytes(p + int2(0,1), dims), depthBytes(p + 1, dims), f.x), f.y);
    float2 r0 = clamp(bytes - (2 * factor[0].xy - 1), -1, 1);
    float2 r1 = clamp(4 * factor[1].xy * r0, -1, 1);
    r1 = clamp(4 * (factor[2].xy * r0 + r1), -1, 1);
    r1 = clamp(factor[3].z * (factor[3].xy * r0 + r1), -1, 1);
    float gate = clamp(r1.y - factor[4].y, -1, 1);
    float value = 2 * saturate(r1.y + (gate >= .5 ? 0 : r1.x)) - 1;
    float3 rgb = lerp(sharp.SampleLevel(sharpSampler, colorUV.zw, 0).rgb,
                      blurred.SampleLevel(blurSampler, colorUV.xy, 0).rgb, value * value);
    return float4(rgb, 0);
}
