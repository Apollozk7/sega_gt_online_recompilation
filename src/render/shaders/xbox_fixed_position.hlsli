float4 fixedPosition(float4 p, float2 pointOffset)
{
    float4 clip = float4(dot(p, composite[0]), dot(p, composite[1]),
                 dot(p, composite[2]), dot(p, composite[3]));
    float w = clip.w == 0 ? 1e-20 : clip.w;
    float2 screen = trunc((clip.xy / w + viewportOffset.xy) * 16) / 16;
    screen += pointOffset;
    return float4((screen / sizeScale.xy * float2(2,-2) + float2(-1,1)) * w,
                clip.z / fixedTransform.y, w);
}
