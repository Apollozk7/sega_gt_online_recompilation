#include "srgb.hlsli"

Texture2D<float4> scene : register(t0, space2);
SamplerState sceneSampler : register(s0, space2);

cbuffer PhotoGradeSettings : register(b0, space3)
{
    float4 params0; // x: exposureMult, y: contrast, z: saturation, w: temperature (-1..+1)
    float4 params1; // x: vignette (0..1), y: grain (0..1), z: preset (0..6), w: grainSeed
    float4 params2; // x: letterboxAspect (0 = off), y: sceneAspect, z: extendedSrgb, w: hdrWhiteScale
};

float hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float3 apply_soft_shoulder(float3 c, float white)
{
    // Smooth highlight rolloff when pushing positive EV in SDR so sky and chrome stay photographic.
    float peak = max(c.r, max(c.g, c.b));
    if (peak <= white * 0.85)
    {
        return c;
    }
    float knee = white * 0.85;
    float over = peak - knee;
    float head = max(white - knee, 0.05);
    float compressed = knee + head * (over / (over + head));
    return c * (compressed / max(peak, 1e-5));
}

float3 apply_preset(float3 c, int preset, float luma)
{
    if (preset == 1)
    {
        // Cinematic: subtle teal shadows, warm golden highlights, punchy contrast.
        float shadow = 1.0 - smoothstep(0.05, 0.45, luma);
        float high = smoothstep(0.35, 0.90, luma);
        c *= lerp(float3(1.0, 1.0, 1.0), float3(0.90, 1.01, 1.12), shadow * 0.65);
        c *= lerp(float3(1.0, 1.0, 1.0), float3(1.08, 1.02, 0.92), high * 0.65);
        float m = 0.18;
        c = m * pow(max(c / m, 0.0), 1.10);
    }
    else if (preset == 2)
    {
        // Warm Sunset: golden-hour automotive editorial look.
        c *= float3(1.12, 1.01, 0.84);
        float shadow = 1.0 - smoothstep(0.0, 0.35, luma);
        c += float3(0.012, 0.005, 0.0) * shadow;
    }
    else if (preset == 3)
    {
        // Cool Drift: crisp Tokyo night / cyan-cobalt cool cast.
        c *= float3(0.88, 0.99, 1.14);
        float m = 0.18;
        c = m * pow(max(c / m, 0.0), 1.08);
    }
    else if (preset == 4)
    {
        // Classic Film: lifted matte shadows, gentle warm highlights, softer saturation.
        float l = dot(c, float3(0.2126, 0.7152, 0.0722));
        c = lerp(float3(l, l, l), c, 0.88);
        c *= float3(1.04, 1.01, 0.94);
        c = c * 0.94 + float3(0.016, 0.014, 0.012);
    }
    else if (preset == 5)
    {
        // B&W Noir: dramatic red-weighted panchromatic monochrome.
        float mono = dot(c, float3(0.32, 0.56, 0.12));
        float m = 0.18;
        mono = m * pow(max(mono / m, 0.0), 1.24);
        c = float3(mono, mono, mono);
    }
    else if (preset == 6)
    {
        // Vintage 2002: nostalgic warm midtones with gentle magenta-gold cast.
        float l = dot(c, float3(0.2126, 0.7152, 0.0722));
        c = lerp(float3(l, l, l), c, 0.82);
        c *= float3(1.07, 1.00, 0.89);
        c += float3(0.008, 0.004, 0.010);
    }
    return max(c, 0.0);
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    // Optional cinematic letterbox bars baked directly into the photo output.
    float targetAspect = params2.x;
    float sceneAspect = max(params2.y, 0.5);
    if (targetAspect > 0.1 && targetAspect > sceneAspect + 0.01)
    {
        float visibleFrac = sceneAspect / targetAspect;
        float barFrac = 0.5 * (1.0 - visibleFrac);
        if (uv.y < barFrac || uv.y > (1.0 - barFrac))
        {
            return float4(0.0, 0.0, 0.0, 1.0);
        }
    }

    float4 src = scene.Load(int3(int2(position.xy), 0));
    bool extendedSrgb = params2.z > 0.5;
    float white = max(params2.w, 1.0);
    float3 c = extendedSrgb ? decodeSRGBFastHdr(src.rgb) : max(src.rgb, 0.0);

    // 1. Photographic exposure (EV multiplier) with soft highlight shoulder.
    float exposureMult = max(params0.x, 0.01);
    if (abs(exposureMult - 1.0) > 1e-4)
    {
        c *= exposureMult;
        if (exposureMult > 1.0)
        {
            c = apply_soft_shoulder(c, white);
        }
    }

    // 2. Color temperature (warm amber <-> cool blue, luminance-balanced).
    float temp = clamp(params0.w, -1.0, 1.0);
    if (abs(temp) > 1e-4)
    {
        float3 wb = float3(1.0 + 0.24 * temp, 1.0 + 0.03 * temp, 1.0 - 0.24 * temp);
        float lBefore = dot(c, float3(0.2126, 0.7152, 0.0722));
        c *= max(wb, 0.25);
        float lAfter = dot(c, float3(0.2126, 0.7152, 0.0722));
        if (lAfter > 1e-5)
        {
            c *= lerp(1.0, lBefore / lAfter, 0.55);
        }
    }

    // 3. Contrast around photographic 18% middle grey.
    float contrast = clamp(params0.y, 0.3, 2.5);
    if (abs(contrast - 1.0) > 1e-4)
    {
        float mid = 0.18;
        c = mid * pow(max(c / mid, 0.0), contrast);
    }

    // 4. Saturation.
    float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
    float sat = clamp(params0.z, 0.0, 2.5);
    if (abs(sat - 1.0) > 1e-4)
    {
        c = max(lerp(float3(luma, luma, luma), c, sat), 0.0);
    }

    // 5. Color Filter Preset.
    int preset = int(params1.z + 0.5);
    if (preset > 0)
    {
        luma = dot(c, float3(0.2126, 0.7152, 0.0722));
        c = apply_preset(c, preset, luma);
    }

    // 6. Optical lens vignette (smooth cos^4 falloff).
    float vig = clamp(params1.x, 0.0, 1.0);
    if (vig > 1e-4)
    {
        float2 p = (uv - 0.5) * float2(1.0, 1.0);
        float r2 = dot(p, p) * 2.2;
        float cosTheta = rsqrt(1.0 + r2);
        float falloff = cosTheta * cosTheta * cosTheta * cosTheta;
        c *= lerp(1.0, falloff, vig * 0.92);
    }

    // 7. Organic film grain (stronger in midtones, gentle in shadows/highlights).
    float grain = clamp(params1.y, 0.0, 1.0);
    if (grain > 1e-4)
    {
        float n1 = hash12(position.xy + float2(params1.w * 17.3, params1.w * 31.7));
        float n2 = hash12(position.xy * 0.5 + float2(params1.w * 53.1, params1.w * 11.9));
        float g = (n1 + n2 - 1.0) * 0.5;
        float gLuma = dot(c, float3(0.2126, 0.7152, 0.0722));
        float midWeight = smoothstep(0.0, 0.06, gLuma) * (1.0 - 0.55 * smoothstep(0.5, 1.2, gLuma));
        c = max(c + g * grain * 0.14 * (0.35 + 0.65 * midWeight), 0.0);
    }

    if (extendedSrgb)
    {
        c = white > 1.001 ? encodeSRGBFastHdr(min(c, white)) : encodeSRGBFast(saturate(c));
    }
    else
    {
        c = saturate(c);
    }
    return float4(c, src.a);
}
