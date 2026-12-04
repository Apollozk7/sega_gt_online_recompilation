// Motion-reprojected temporal filter with true sample-count convergence and
// motion-aware neighborhood clamping for CORTAO SSGI.
Texture2D<float4> current : register(t0, space2);
Texture2D<float4> history : register(t1, space2);
Texture2D<float4> velocity : register(t2, space2);
Texture2D<float4> geometry : register(t3, space2);
Texture2D<float4> oldGeometry : register(t4, space2);
SamplerState s0 : register(s0, space2);
SamplerState s1 : register(s1, space2);
SamplerState s2 : register(s2, space2);
SamplerState s3 : register(s3, space2);
SamplerState s4 : register(s4, space2);

cbuffer Settings : register(b0, space3)
{
    float4 projection, options, jitter, right, up, forward, oldRight, oldUp, oldForward, oldJitter;
};

float3 safeNormal(float3 n) { return n * rsqrt(max(dot(n, n), 1e-12)); }

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
    int2 size = int2(round(1.0 / options.xy));
    float4 now = current.Load(int3(pixel, 0));
    float4 geom = geometry.Load(int3(pixel, 0));
    if (options.z == 0 || geom.w >= 0.999999 || now.a <= 0.001) return now;

    float zNow = 1.0 / max(1.0 - geom.w, 1e-7);
    if (zNow >= 58.0) return now;
    float3 n = safeNormal(geom.xyz);
    float3 world = safeNormal(right.xyz * n.x + up.xyz * n.y + forward.xyz * n.z);

    uint vw, vh;
    velocity.GetDimensions(vw, vh);
    int2 velPixel = clamp(int2(position.xy * float2(vw, vh) * options.xy), int2(0, 0), int2(vw, vh) - 1);
    float4 motion = velocity.Load(int3(velPixel, 0));
    motion.z /= projection.w;
    if (motion.w == 0 && jitter.z > 0.5)
    {
        motion = float4(0, 0, zNow, 1);
    }
    float2 oldUV = uv - motion.xy + (oldJitter.xy - jitter.xy) * float2(0.5, -0.5);
    if (motion.w == 0 || any(oldUV < 0) || any(oldUV > 1)) return now;

    float2 coord = oldUV / options.xy - 0.5;
    int2 base = int2(floor(coord));
    float2 f = frac(coord);
    float3 oldSum = 0;
    float oldCount = 0;
    float total = 0;
    [unroll] for (int y = 0; y < 2; ++y)
    [unroll] for (int x = 0; x < 2; ++x)
    {
        int2 q = base + int2(x, y);
        if (any(q < 0) || any(q >= size)) continue;
        float4 oldG = oldGeometry.Load(int3(q, 0));
        if (oldG.w >= 0.999999) continue;
        float oldZ = 1.0 / max(1.0 - oldG.w, 1e-7);
        if (abs(oldZ - motion.z) > max(0.08, motion.z * 0.045)) continue;
        float3 oldWorld = safeNormal(oldRight.xyz * oldG.x + oldUp.xyz * oldG.y + oldForward.xyz * oldG.z);
        if (dot(oldWorld, world) < 0.84) continue;
        float4 tap = history.Load(int3(q, 0));
        if (tap.a <= 0.001) continue;
        float w = (x ? f.x : 1.0 - f.x) * (y ? f.y : 1.0 - f.y);
        oldSum += tap.rgb * w;
        oldCount += clamp(tap.a, 1.0, 256.0) * w;
        total += w;
    }
    if (total < 0.001) return now;

    float3 oldCol = oldSum / total;
    oldCount /= total;
    float3 m1 = now.rgb, m2 = now.rgb * now.rgb;
    float cnt = 1.0;
    float curZTol = max(0.08, zNow * 0.045);
    static const int2 kCross[4] = {int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
    [unroll] for (int ci = 0; ci < 4; ++ci)
    {
        int2 q = clamp(pixel + kCross[ci], 0, size - 1);
        float4 gq = geometry.Load(int3(q, 0));
        if (gq.w >= 0.999999) continue;
        float zq = 1.0 / max(1.0 - gq.w, 1e-7);
        if (abs(zq - zNow) > curZTol || dot(n, safeNormal(gq.xyz)) < 0.84) continue;
        float4 tap = current.Load(int3(q, 0));
        if (tap.a <= 0.001) continue;
        m1 += tap.rgb;
        m2 += tap.rgb * tap.rgb;
        cnt += 1.0;
    }

    float3 mean = cnt > 0.0 ? m1 / cnt : now.rgb;
    float3 sigma = cnt > 1.0 ? sqrt(max(m2 / cnt - mean * mean, 0.0)) : 0.0;
    float motionPx = length(motion.xy / options.xy);
    float motionFactor = smoothstep(0.5, 24.0, motionPx);
    float3 staticPad = max(4.0 * sigma, 0.45);
    float3 movingPad = max(3.0 * sigma, 0.16);
    float3 pad = lerp(staticPad, movingPad, motionFactor);
    float3 lo = max(mean - pad, 0.0);
    float3 hi = mean + pad;

    float3 clamped = clamp(oldCol, lo, hi);
    float excess = length(clamped - oldCol);
    float pull = smoothstep(0.03, 0.30, excess);
    float3 effectiveOld = lerp(oldCol, clamped, lerp(0.15, 0.45, motionFactor) * pull);
    oldCount = lerp(oldCount, min(oldCount, lerp(64.0, 24.0, motionFactor)), pull * 0.5);
    float maxCount = lerp(256.0, 48.0, motionFactor);
    float newCount = min(oldCount + 1.0, maxCount);
    float blend = 1.0 - 1.0 / newCount;
    return float4(lerp(now.rgb, effectiveOld, blend), newCount);
}
