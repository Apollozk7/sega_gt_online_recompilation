// Original border-black, linear volume sampling. SDL exposes no border sampler.
float projectorTexel(Texture3D<float> volume, int3 position)
{
    if (any(position < 0) || any(position >= int3(16, 8, 16))) return 0;
    return volume.Load(int4(position, 0));
}

float projectorSlice(Texture3D<float> volume, int3 origin, float2 fraction)
{
    float upper = lerp(projectorTexel(volume, origin),
                       projectorTexel(volume, origin + int3(1, 0, 0)), fraction.x);
    float lower = lerp(projectorTexel(volume, origin + int3(0, 1, 0)),
                       projectorTexel(volume, origin + int3(1, 1, 0)), fraction.x);
    return lerp(upper, lower, fraction.y);
}

float projectorSample(Texture3D<float> volume, float3 uv)
{
    float3 position = uv * float3(16, 8, 16) - 0.5;
    int3 origin = int3(floor(position));
    float3 fraction = frac(position);
    return lerp(projectorSlice(volume, origin, fraction.xy),
                projectorSlice(volume, origin + int3(0, 0, 1), fraction.xy), fraction.z);
}

float projectorSample(float3 uv)
{
    return projectorSample(projectorVolume, uv);
}
