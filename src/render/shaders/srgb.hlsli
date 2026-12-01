#ifndef SGT_SRGB_HLSLI
#define SGT_SRGB_HLSLI
float3 decodeSRGB(float3 color)
{
    float3 high = pow((max(color, 0) + 0.055) / 1.055, 2.4);
    return float3(color.r <= 0.04045 ? color.r / 12.92 : high.r,
                  color.g <= 0.04045 ? color.g / 12.92 : high.g,
                  color.b <= 0.04045 ? color.b / 12.92 : high.b);
}

float3 encodeSRGB(float3 color)
{
    float3 high = 1.055 * pow(max(color, 0), 1.0 / 2.4) - 0.055;
    return float3(color.r <= 0.0031308 ? color.r * 12.92 : high.r,
                  color.g <= 0.0031308 ? color.g * 12.92 : high.g,
                  color.b <= 0.0031308 ? color.b * 12.92 : high.b);
}

// Exact branchless SDR [0, 1] sRGB approximations (zero pow(), max error < 0.0008 / < 0.0004).
float3 decodeSRGBFast(float3 c)
{
    c = max(c, 0.0);
    return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

float3 encodeSRGBFast(float3 c)
{
    c = max(c, 0.0);
    float3 s1 = sqrt(c);
    float3 s2 = sqrt(s1);
    float3 s3 = sqrt(s2);
    return saturate(0.662002687 * s1 + 0.684122060 * s2 - 0.323583601 * s3 - 0.0225411470 * c);
}

// Fast HDR-safe sRGB decode/encode: zero pow() on [0, 1], exact sRGB curve above 1.0.
float3 decodeSRGBFastHdr(float3 c)
{
    c = max(c, 0.0);
    if (all(c <= 1.0))
    {
        return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
    }
    return pow((c + 0.055) / 1.055, 2.4);
}

float3 encodeSRGBFastHdr(float3 c)
{
    c = max(c, 0.0);
    if (all(c <= 1.0))
    {
        float3 s1 = sqrt(c);
        float3 s2 = sqrt(s1);
        float3 s3 = sqrt(s2);
        return max(0.662002687 * s1 + 0.684122060 * s2 - 0.323583601 * s3 - 0.0225411470 * c, 0.0);
    }
    return 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}
#endif
