
Texture2D<float> luminance:register(t0,space2);
Texture2D<float> previous:register(t1,space2);
SamplerState luminanceSampler:register(s0,space2);
SamplerState previousSampler:register(s1,space2);
cbuffer Settings:register(b0,space3) { float4 settings; float4 extra; }
float main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target0
{
    // Stage-calibrated reflected-light target key so bright midday tracks pull down cleanly,
    // dusk/overcast tracks stay rich, and night tracks retain nocturnal mood without black-crush.
    float key = extra.x > 0.0 ? extra.x : 0.13;
    float target = clamp(log2(key) - luminance.Load(int3(0, 0, 0)), log2(settings.z), log2(settings.w));
    if (settings.y == 0) return exp2(target);
    float old = log2(max(previous.Load(int3(0, 0, 0)), 1e-5));
    // Adapt in exposure stops: faster on entering light, slower on entering shade.
    float rate = target < old ? 3.0 : 1.25;
    return exp2(lerp(old, target, 1.0 - exp(-rate * settings.x)));
}
