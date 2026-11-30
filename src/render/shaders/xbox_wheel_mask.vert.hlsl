// Common prefix of the original fixed-function draw constants plus raster origin and jitter.
cbuffer DrawConstants : register(b0, space1)
{
    float4 sizeScale, bias, composite[4], viewportOffset, fixedTransform, rasterOrigin, motionJitter;
};

struct Output
{
    float4 position : SV_Position;
    float2 plane : TEXCOORD0;
};

Output main(float4 p : TEXCOORD0)
{
    Output o;
    float4 clip = float4(dot(p, composite[0]), dot(p, composite[1]),
                         dot(p, composite[2]), dot(p, composite[3]));
    float w = clip.w == 0 ? 1e-20 : clip.w;
    float2 rawScreen = clip.xy / w + viewportOffset.xy;
    float2 screen = motionJitter.z != 0 ? rawScreen : trunc(rawScreen * 16) / 16;
    o.position = float4((screen / sizeScale.xy * float2(2, -2) + float2(-1, 1)) * w,
                        clip.z / fixedTransform.y, w);
    o.position.xy -= rasterOrigin.xy * o.position.w;
    o.position.xy += motionJitter.xy * o.position.w;
    o.plane = p.yz;
    return o;
}
