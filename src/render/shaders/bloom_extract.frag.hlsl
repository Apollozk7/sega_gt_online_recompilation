Texture2D<float4> scene : register(t0, space2);
Texture2D<float> exposure : register(t1, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState exposureSampler : register(s1, space2);
cbuffer Settings : register(b0, space3) { float4 settings; }
float3 decode(float3 x) { x = max(x, 0); return lerp(x/12.92, pow((x+.055)/1.055,2.4), step(.04045,x)); }
float3 extract(float3 color, float expScale)
{
    color = (settings.w != 0 ? max(color, 0) : decode(color)) * expScale;
    // Soft photographic knee: diffuse midtones and overcast skies stay crisp while
    // HDR specular glints, sun reflections, headlights, tail lights and studio lamps glow cleanly.
    float brightness = max(color.r, max(color.g, color.b));
    float knee = clamp(brightness - 0.62, 0.0, 0.50);
    float excess = max(brightness - 0.87, knee * knee / 1.0);
    return min(color, 18.0) * excess / max(brightness, 1e-5);
}
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
    float expScale = settings.z > 0.5 ? exposure.Load(int3(0, 0, 0)) : 1.0;
    float3 light = 0;
    [unroll] for (int y = -1; y <= 1; y += 2)
    [unroll] for (int x = -1; x <= 1; x += 2)
        light += extract(scene.SampleLevel(sceneSampler, uv + float2(x,y)*settings.xy*.5, 0).rgb, expScale);
    return float4(light * .25, 1);
}
