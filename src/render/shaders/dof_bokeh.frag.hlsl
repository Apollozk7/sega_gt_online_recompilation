#include "dof_common.hlsli"

Texture2D<float4> farPreTex : register(t0, space2);
Texture2D<float4> nearPreTex : register(t1, space2);
Texture2D<float2> dilatedCocTex : register(t2, space2);
SamplerState farPreSampler : register(s0, space2);
SamplerState nearPreSampler : register(s1, space2);
SamplerState dilatedSampler : register(s2, space2);

struct Output
{
    float4 farBokeh : SV_Target0;
    float4 nearBokeh : SV_Target1;
};

static const float kTwoPi = 6.28318530718;

Output main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    Output o;
    o.farBokeh = 0.0;
    o.nearBokeh = 0.0;

    float2 dilated = dilatedCocTex.SampleLevel(dilatedSampler, uv, 0);
    if (dilated.x < 0.004 && dilated.y < 0.004)
    {
        return o;
    }

    float maxR = focusParams.z;
    float2 invHalf = 1.0 / max(dimensions.zw, 1.0);
    // Subtle per-pixel angular jitter eliminates concentric ring stepping while staying smooth after tent post-filter.
    float baseAngle = (dofIgn(position.xy) - 0.5) * (kTwoPi / 24.0);

    int2 centerPx = int2(position.xy);
    float4 centerFar = farPreTex.Load(int3(centerPx, 0));
    float4 centerNear = nearPreTex.Load(int3(centerPx, 0));

    // --- Far-field concentric circular bokeh gather (4 rings: 1 + 6 + 12 + 18 + 24 = 61 taps) ---
    if (centerFar.a > 0.004)
    {
        float gatherR = centerFar.a * maxR;
        float3 accColor = centerFar.rgb;
        float accWeight = 1.0;

        [unroll] for (int ring = 1; ring <= 4; ++ring)
        {
            float ringFrac = float(ring) * 0.25;
            float tapDist = ringFrac * gatherR;
            int ringCount = ring * 6;
            float angleStep = kTwoPi / float(ringCount);
            float ringAngle0 = baseAngle + float(ring) * 0.52359877;
            // Subtle optical aperture disc edge (creamy yet clearly circular).
            float discEdge = lerp(1.0, 0.88, ringFrac * ringFrac * ringFrac);

            [loop] for (int k = 0; k < ringCount; ++k)
            {
                float a = ringAngle0 + float(k) * angleStep;
                float2 dir = float2(cos(a), sin(a));
                float2 sampleUV = saturate(uv + dir * tapDist * invHalf);
                float4 s = farPreTex.SampleLevel(farPreSampler, sampleUV, 0);
                float sR = s.a * maxR;
                // Only accept samples whose CoC reaches the center AND isn't a sharp foreground silhouette.
                float overlap = saturate((sR - tapDist + 0.85) / 1.5);
                float bgGuard = smoothstep(centerFar.a * 0.35, centerFar.a * 0.75, s.a);
                float w = overlap * bgGuard * discEdge;
                // Preserve luminous HDR highlights naturally in bokeh discs.
                float luma = dot(s.rgb, float3(0.2126, 0.7152, 0.0722));
                w *= (1.0 + 0.12 * saturate(luma - 0.9));
                accColor += s.rgb * w;
                accWeight += w;
            }
        }

        o.farBokeh = float4(accColor / max(accWeight, 1e-4), saturate(centerFar.a * 10.0));
    }

    // --- Near-field concentric circular bokeh gather (soft foreground bleed over sharp subjects) ---
    if (dilated.x > 0.004)
    {
        float nearGatherR = dilated.x * maxR;
        float3 accColor = 0.0;
        float accWeight = 0.0;
        float centerW = centerNear.a > 0.004 ? 1.0 : 0.0;
        accColor += centerNear.rgb * centerW;
        accWeight += centerW;

        [unroll] for (int ring = 1; ring <= 4; ++ring)
        {
            float ringFrac = float(ring) * 0.25;
            float tapDist = ringFrac * nearGatherR;
            int ringCount = ring * 6;
            float angleStep = kTwoPi / float(ringCount);
            float ringAngle0 = baseAngle + float(ring) * 0.52359877;
            float discEdge = lerp(1.0, 0.88, ringFrac * ringFrac * ringFrac);

            [loop] for (int k = 0; k < ringCount; ++k)
            {
                float a = ringAngle0 + float(k) * angleStep;
                float2 dir = float2(cos(a), sin(a));
                float2 sampleUV = saturate(uv + dir * tapDist * invHalf);
                float4 s = nearPreTex.SampleLevel(nearPreSampler, sampleUV, 0);
                float sR = s.a * maxR;
                float overlap = saturate((sR - tapDist + 0.95) / 1.5) * smoothstep(0.002, 0.04, s.a);
                float w = overlap * discEdge;
                accColor += s.rgb * w;
                accWeight += w;
            }
        }

        // Physical coverage fraction across the 61-tap aperture disc: ~0.5 at silhouette edges, 1.0 inside.
        float coverage = saturate((accWeight / 61.0) * 1.25);
        float interior = smoothstep(0.015, 0.16, centerNear.a);
        float nearAlpha = max(coverage, interior);
        if (accWeight > 1e-4)
        {
            o.nearBokeh = float4(accColor / accWeight, nearAlpha);
        }
    }

    return o;
}
