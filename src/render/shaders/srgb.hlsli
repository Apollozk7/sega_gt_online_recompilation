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
