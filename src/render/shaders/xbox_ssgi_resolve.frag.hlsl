// Joint plane/depth/normal 5x5 bilateral spatial denoise and upsample for CORTAO SSGI.
Texture2D<float4> geometry : register(t0, space2);
Texture2D<float4> bounce : register(t1, space2);
SamplerState geomSampler : register(s0, space2);
SamplerState bounceSampler : register(s1, space2);

cbuffer Settings : register(b0, space3)
{
    float4 projection;   // focal x/y, near (1), radius
    float4 options;      // invFullW, invFullH, 0, 0
    float4 cameraJitter; // ndc offset xy, 0, 0
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    int2 pixel = int2(position.xy);
    float4 geom = geometry.Load(int3(pixel, 0));
    if (geom.w >= 0.999999 || dot(geom.xyz, geom.xyz) < 0.5)
        return 0;

    float z = 1.0 / max(1.0 - geom.w, 1e-7);
    if (z > 65.0) return 0;

    float3 n = normalize(geom.xyz);
    float3 p = float3((uv * float2(2, -2) + float2(-1, 1) - cameraJitter.xy) * z / projection.xy, z);
    float footprint = z * max(options.x / projection.x, options.y / projection.y);

    uint bw, bh;
    bounce.GetDimensions(bw, bh);
    int2 bSize = int2(bw, bh);
    int2 fullSize = int2(round(1.0 / options.xy));
    int2 center = pixel / 2;

    float3 sum = 0;
    float weights = 0;
    [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x)
    {
        int2 q = center + int2(x, y);
        if (any(q < 0) || any(q >= bSize)) continue;
        float4 tap = bounce.Load(int3(q, 0));
        if (tap.a <= 0.001) continue;

        int2 block = q * 2;
        int2 samplePixel = min(block, fullSize - 1);
        float bestD = 1.0;
        [unroll] for (int by = 0; by < 2; ++by)
        [unroll] for (int bx = 0; bx < 2; ++bx)
        {
            int2 p2 = min(block + int2(bx, by), fullSize - 1);
            float d2 = geometry.Load(int3(p2, 0)).w;
            if (d2 < bestD) { bestD = d2; samplePixel = p2; }
        }
        float4 tapGeom = geometry.Load(int3(samplePixel, 0));
        if (tapGeom.w >= 0.999999 || dot(tapGeom.xyz, tapGeom.xyz) < 0.5) continue;

        float tapZ = 1.0 / max(1.0 - tapGeom.w, 1e-7);
        float3 tapN = normalize(tapGeom.xyz);
        float normalWeight = pow(saturate(dot(n, tapN)), 10.0);

        float2 tapUV = (float2(samplePixel) + 0.5) * options.xy;
        float3 sampleP = float3((tapUV * float2(2, -2) + float2(-1, 1) - cameraJitter.xy) * tapZ / projection.xy, tapZ);
        float planeDist = abs(dot(sampleP - p, n));
        float depthWeight = exp(-planeDist / max(footprint * 2.0, max(0.015, min(projection.w * 0.04, z * 0.003))));
        depthWeight *= exp(-abs(tapZ - z) / max(projection.w * 0.25, z * 0.025));

        float2 offset = (float2(q * 2) + 1.0 - position.xy) * 0.5;
        float spatialWeight = exp(-dot(offset, offset) * 0.22);

        float w = normalWeight * depthWeight * spatialWeight;
        sum += tap.rgb * w;
        weights += w;
    }

    if (weights <= 1e-4) return 0;
    return float4(sum / weights, 1.0);
}
