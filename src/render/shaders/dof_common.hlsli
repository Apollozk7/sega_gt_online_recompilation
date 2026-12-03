#ifndef SGT_DOF_COMMON_HLSLI
#define SGT_DOF_COMMON_HLSLI

cbuffer DofParams : register(b0, space3)
{
    float4 dimensions;   // x: fullW, y: fullH, z: halfW, w: halfH
    float4 focusParams;  // x: invFocus, y: invRange, z: maxHalfRadius, w: halfH / halfW
    float4 projection;   // Xbox depth projection (m10, m11, m14, m15)
    float4 jitterAndDir; // xy: depth jitterUV, zw: dilate step / pass mode
};

float dofLinearDepth(Texture2D<float> depthTex, SamplerState samp, float2 uv)
{
    float d = depthTex.SampleLevel(samp, uv + jitterAndDir.xy, 0);
    if (d <= 0.0 || d >= 1.0)
    {
        return 1e5;
    }
    float denom = d * projection.y - projection.x;
    float z = abs(denom) > 1e-8 ? abs((projection.z - d * projection.w) / denom) : 1e5;
    return isfinite(z) ? min(z, 1e5) : 1e5;
}

// Signed physical thin-lens Circle of Confusion in [-1, +1].
// Negative = foreground (closer than focus), 0 = tack sharp, positive = background (farther than focus).
float dofSignedCoC(float z)
{
    float invZ = 1.0 / max(z, 0.05);
    float raw = (focusParams.x - invZ) / max(focusParams.y, 1e-5);
    float mag = abs(raw);
    // Honor the full [near_focus, far_focus] sharp band (|raw| <= 1.0) with zero blur,
    // then ramp the optical circle of confusion smoothly beyond the depth of field.
    float softMag = max(mag - 1.0, 0.0);
    float normalized = saturate((softMag * softMag) / (softMag * 2.60 + 0.85));
    return raw < 0.0 ? -(normalized * jitterAndDir.z) : normalized;
}

float dofIgn(float2 pixel)
{
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

#endif
