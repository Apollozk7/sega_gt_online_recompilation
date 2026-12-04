/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// ==============================================================================================
// gran turismo 7 tone mapper implementation
// port of the c++ siggraph 2025 presentation code
// ==============================================================================================

// The GT7 core takes framebuffer units, with 1.0 = 100 display nits.
// in gran turismo, 1.0 in linear frame-buffer space = REFERENCE_LUMINANCE cd/m^2 (100 nits)
// sdr paper white defines the target luminance for sdr tone mapping (250 nits)
static const float gt7_sdr_paper_white = 250.0f; // cd/m^2
static const float gt7_ref_luminance   = 100.0f; // cd/m^2 <-> 1.0f

static const float3x3 gt7_rec709_to_rec2020 =
{
    { 0.6274040f, 0.3292820f, 0.0433136f },
    { 0.0690970f, 0.9195400f, 0.0113612f },
    { 0.0163916f, 0.0880132f, 0.8955950f }
};

static const float3x3 gt7_rec2020_to_rec709 =
{
    { 1.6604910f, -0.5876411f, -0.0728499f },
    { -0.1245505f, 1.1328999f, -0.0083494f },
    { -0.0181508f, -0.1005789f, 1.1187297f }
};

// helper: GT7 framebuffer units -> display nits for PQ math
float gt7_fb_to_nits(float fb_value)
{
    return fb_value * gt7_ref_luminance;
}

// helper: display nits -> GT7 framebuffer units
float gt7_nits_to_fb(float physical)
{
    return physical / gt7_ref_luminance;
}

float3 gt7_to_rec2020(float3 color)
{
    return mul(gt7_rec709_to_rec2020, color);
}

float3 gt7_to_rec709(float3 color)
{
    return mul(gt7_rec2020_to_rec709, color);
}

// standard smoothstep for blending
float gt7_smooth_step(float x, float edge0, float edge1)
{
    float t = saturate((x - edge0) / (edge1 - edge0));
    return t * t * (3.0f - 2.0f * t);
}

// ----------------------------------------------------------------------------------------------
// color space helpers: st-2084 (pq)
// ----------------------------------------------------------------------------------------------

// inverse eotf: linear light (nits) -> perceptual signal (0-1)
float gt7_inverse_eotf(float v)
{
    const float m1  = 0.1593017578125f;
    const float m2  = 78.84375f;
    const float c1  = 0.8359375f;
    const float c2  = 18.8515625f;
    const float c3  = 18.6875f;

    float ym = v > 0.0f ? exp2(m1 * log2(v * 0.01f)) : 0.0f;
    return exp2(m2 * log2((c1 + c2 * ym) / (1.0f + c3 * ym)));
}

float2 gt7_inverse_eotf2(float2 v)
{
    const float m1  = 0.1593017578125f;
    const float m2  = 78.84375f;
    const float c1  = 0.8359375f;
    const float c2  = 18.8515625f;
    const float c3  = 18.6875f;

    float2 ym = float2(v > 0.0f) * exp2(m1 * log2(max(v * 0.01f, 1e-30f)));
    return exp2(m2 * log2((c1 + c2 * ym) / (1.0f + c3 * ym)));
}

float3 gt7_inverse_eotf3(float3 v)
{
    const float m1  = 0.1593017578125f;
    const float m2  = 78.84375f;
    const float c1  = 0.8359375f;
    const float c2  = 18.8515625f;
    const float c3  = 18.6875f;

    float3 ym = float3(v > 0.0f) * exp2(m1 * log2(max(v * 0.01f, 1e-30f)));
    return exp2(m2 * log2((c1 + c2 * ym) / (1.0f + c3 * ym)));
}

// eotf: perceptual signal (0-1) -> linear light (nits)
float3 gt7_eotf3(float3 n)
{
    const float inv_m1 = 1.0f / 0.1593017578125f;
    const float inv_m2 = 1.0f / 78.84375f;
    const float c1     = 0.8359375f;
    const float c2     = 18.8515625f;
    const float c3     = 18.6875f;

    float3 ns = saturate(n);
    float3 np = float3(ns > 0.0f) * exp2(inv_m2 * log2(max(ns, 1e-30f)));
    float3 l  = max(np - c1, 0.0f) / (c2 - c3 * np);
    return float3(l > 0.0f) * exp2(inv_m1 * log2(max(l, 1e-30f))) * 100.0f;
}

// ----------------------------------------------------------------------------------------------
// color space: ictcp (rec.2020)
// separates intensity (i) from chroma (ct, cp) to prevent hue shifts
// ----------------------------------------------------------------------------------------------

void gt7_rgb_to_ictcp(float3 rgb, out float3 ictcp)
{
    // rgb to lms (cone response)
    float3 lms = float3(
        (rgb.r * 1688.0f + rgb.g * 2146.0f + rgb.b * 262.0f) * (1.0f / 4096.0f),
        (rgb.r * 683.0f  + rgb.g * 2951.0f + rgb.b * 462.0f) * (1.0f / 4096.0f),
        (rgb.r * 99.0f   + rgb.g * 309.0f  + rgb.b * 3688.0f) * (1.0f / 4096.0f));

    // apply pq non-linearity (vectorized)
    float3 pq = gt7_inverse_eotf3(lms);

    // lms to ictcp
    ictcp.x = 0.5f * (pq.x + pq.y); // intensity
    ictcp.y = (6610.0f * pq.x - 13613.0f * pq.y + 7003.0f * pq.z) * (1.0f / 4096.0f); // chroma ct
    ictcp.z = (17933.0f * pq.x - 17390.0f * pq.y - 543.0f * pq.z) * (1.0f / 4096.0f); // chroma cp
}

void gt7_ictcp_to_rgb(float3 ictcp, out float3 rgb)
{
    // inverse ictcp to lms
    float3 lms_pq = float3(
        ictcp.x + 0.00860904f * ictcp.y + 0.11103f * ictcp.z,
        ictcp.x - 0.00860904f * ictcp.y - 0.11103f * ictcp.z,
        ictcp.x + 0.560031f * ictcp.y - 0.320627f * ictcp.z);

    // inverse pq (vectorized)
    float3 lms = gt7_eotf3(lms_pq);

    // lms to linear rgb
    rgb.r = max(3.43661f * lms.x - 2.50645f * lms.y + 0.0698454f * lms.z, 0.0f);
    rgb.g = max(-0.79133f * lms.x + 1.9836f * lms.y - 0.192271f * lms.z, 0.0f);
    rgb.b = max(-0.0259499f * lms.x - 0.0989137f * lms.y + 1.12486f * lms.z, 0.0f);
}

// ----------------------------------------------------------------------------------------------
// the s-curve
// ----------------------------------------------------------------------------------------------

// precomputed gt7 curve constants, built once per dispatch and reused per channel
struct gt7_curve
{
    float peak_intensity;
    float mid_point;
    float toe_strength;
    float ka;
    float kb;
    float kc;
    float shoulder_threshold;
};

gt7_curve gt7_make_curve(float peak_intensity, float mid_point, float toe_strength)
{
    const float alpha          = 0.25f;
    const float linear_section = 0.444f;

    const float k = (linear_section - 1.0f) / (alpha - 1.0f);
    // exp(0.444 / 0.74133333) is a fixed constant of the GT7 S-curve.
    const float exp_linear_over_k = 1.8201441f;

    gt7_curve c;
    c.peak_intensity     = peak_intensity;
    c.mid_point          = mid_point;
    c.toe_strength       = toe_strength;
    c.ka                 = peak_intensity * linear_section + peak_intensity * k;
    c.kb                 = -peak_intensity * k * exp_linear_over_k;
    c.kc                 = -1.0f / (k * peak_intensity);
    c.shoulder_threshold = linear_section * peak_intensity;
    return c;
}

float3 gt7_evaluate_curve3(float3 x, gt7_curve c)
{
    float3 pos = max(x, 0.0f);
    float3 res = pos;
    if (any(pos < c.mid_point))
    {
        float3 t = saturate(pos / c.mid_point);
        float3 weight_linear = t * t * (3.0f - 2.0f * t);
        float3 toe_mapped = c.mid_point * (float3(t > 0.0f) * exp2(c.toe_strength * log2(max(t, 1e-30f))));
        float3 toe_res = lerp(toe_mapped, pos, weight_linear);
        res = lerp(res, toe_res, float3(pos < c.mid_point));
    }
    if (any(pos >= c.shoulder_threshold))
    {
        float3 shoulder_res = c.ka + c.kb * exp2(pos * (c.kc * 1.44269504f));
        res = lerp(res, shoulder_res, float3(pos >= c.shoulder_threshold));
    }
    return res;
}

// ----------------------------------------------------------------------------------------------
// main algorithm
// ----------------------------------------------------------------------------------------------
float3 gran_turismo_7(float3 rgb, float max_display_nits, bool is_hdr)
{
    float3 rgb_rec2020 = gt7_to_rec2020(rgb);

    // determine target peak luminance, the curve tunings assume sdr paper white = 250 nits
    // so peak below 250 is undefined per the polyphony digital reference
    float target_nits = is_hdr ? clamp(max_display_nits, 250.0f, 10000.0f) : gt7_sdr_paper_white;
    float fb_target   = gt7_nits_to_fb(target_nits);

    // official gt7 curve and blend tunings from polyphony digital
    gt7_curve curve         = gt7_make_curve(fb_target, 0.538f, 1.280f);
    const float blend_ratio = 0.6f;
    const float fade_start  = 0.98f;
    const float fade_end    = 1.16f;

    // For neutral grey (fb_target, fb_target, fb_target), LMS == fb_target so I == inverse_eotf(fb_target).
    float ucs_target_lum = is_hdr ? gt7_inverse_eotf(fb_target) : 0.585122381f;

    // analyze brightness using ictcp
    float3 ucs;
    gt7_rgb_to_ictcp(rgb_rec2020, ucs);

    // path 1, per-channel mapping, preserves saturation but can shift hue
    float3 skewed_rgb = gt7_evaluate_curve3(rgb_rec2020, curve);

    // Only intensity I (0.5 * (lpq + mpq)) is needed for skewed_ucs.x; skip the unused S cone PQ.
    float2 skewed_lm = float2(
        (skewed_rgb.r * 1688.0f + skewed_rgb.g * 2146.0f + skewed_rgb.b * 262.0f) * (1.0f / 4096.0f),
        (skewed_rgb.r * 683.0f  + skewed_rgb.g * 2951.0f + skewed_rgb.b * 462.0f) * (1.0f / 4096.0f));
    float2 skewed_pq = gt7_inverse_eotf2(skewed_lm);
    float skewed_i = 0.5f * (skewed_pq.x + skewed_pq.y);

    // path 2, luminance mapping, preserves hue but desaturates highlights
    float chroma_scale = 1.0f - gt7_smooth_step(ucs.x / ucs_target_lum, fade_start, fade_end);
    float3 scaled_ucs  = float3(skewed_i, ucs.y * chroma_scale, ucs.z * chroma_scale);
    float3 scaled_rgb;
    gt7_ictcp_to_rgb(scaled_ucs, scaled_rgb);

    // blend paths, clamp to display peak, then apply sdr correction
    float3 out_rgb       = (1.0f - blend_ratio) * skewed_rgb + blend_ratio * scaled_rgb;
    float sdr_correction = is_hdr ? 1.0f : (1.0f / gt7_nits_to_fb(gt7_sdr_paper_white));
    out_rgb              = sdr_correction * min(out_rgb, fb_target);

    if (is_hdr)
    {
        return max(out_rgb, 0.0f);
    }

    return max(gt7_to_rec709(out_rgb), 0.0f);
}

