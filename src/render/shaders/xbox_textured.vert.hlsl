#include "xbox_lighting.hlsli"

#include "xbox_fixed_position.hlsli"

struct Output
{
    float4 position : SV_Position;
    float4 color : COLOR0;
    float3 uvq : TEXCOORD0;
    float3 env1 : TEXCOORD1;
    float3 env2 : TEXCOORD2;
    float4 secondaryColor : COLOR1;
    float3 maskUV : TEXCOORD3;
    float fogFactor : TEXCOORD4;
#ifdef XBOX_TEXTURE_TABLE
    nointerpolation uint drawIndex : TEXCOORD5;
#endif
    float3 eyePos : TEXCOORD6;
    float3 eyeNormal : TEXCOORD7;
    float4 currUVClip : TEXCOORD8;
    float3 prevUVClip : TEXCOORD9;
};

#ifndef XBOX_TEXTURE_TABLE
// The two spotlights in retail point program 0x49e3a4 use constants
// c108..112 and c116..120. DST supplies (1, distance, squared distance).
float3 pointSpotlight(float3 position, int index)
{
    float3 delta = position - texmat[index + 1].xyz;
    float squaredDistance = dot(delta, delta);
    float inverseDistance = rsqrt(squaredDistance);
    float distance = squaredDistance * inverseDistance;
    float4 attenuation = texmat[index + 3];
    float4 cone = texmat[index + 4];
    float cosine = dot(delta * inverseDistance, texmat[index + 2].xyz);
    float intensity = clamp((cosine - cone.z) * cone.w, inverseModel[0].z, inverseModel[0].w);
    float falloff = dot(float3(1, distance, squaredDistance), attenuation.xyz);
    return texmat[index].rgb / falloff * (distance < attenuation.w ? intensity : 0);
}
#endif

float clampedReciprocal(float w)
{
    float magnitude = clamp(abs(1 / w), asfloat(0x1f800000u), asfloat(0x5f800000u));
    return asfloat(asuint(magnitude) | (asuint(w) & 0x80000000u));
}

#ifdef XBOX_PACKED_STATIC
struct StaticInput
{
    float3 position : TEXCOORD0;
    uint normal : TEXCOORD1;
    float4 color : TEXCOORD2;
    float4 secondary : TEXCOORD3;
    float2 uv : TEXCOORD4;
};

Output main(StaticInput packed, uint drawIndex : TEXCOORD5)
{
    dt = loadDrawTable(drawTable, drawIndex);
    DrawVertex v = (DrawVertex)0;
    v.position = float4(packed.position, 1);
    if (arrayEnabled.z != 0)
    {
        v.color = packed.color.bgra;
        v.secondary = (lightingOptions.x & 4) ? packed.secondary.bgra : 0;
        if (!(lightingOptions.x & 4) || !(lightingOptions.y & 0x20000)) v.secondary.a = 1;
        v.texcoord = float4(packed.uv, 0, 1);
        v.tap1 = float4(packed.uv, 0, 1);
    }
    else
    {
        int3 components = int3(asint(packed.normal << 21) >> 21, asint(packed.normal << 10) >> 21, asint(packed.normal) >> 22);
        v.normal = float4(max(-1.0, float3(components) / float3(1023, 1023, 511)), 1);
        v.color = currentColor;
        v.secondary = currentSecondary;
        v.texcoord = arrayEnabled.x ? float4(packed.uv, 0, 1) : currentUV;
        v.tap1 = arrayEnabled.y ? float4(packed.uv, 0, 1) : currentTap;
    }
#elif defined(XBOX_PACKED_NORMAL)
struct PackedInput
{
    float3 position : TEXCOORD0;
    uint normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

Output main(PackedInput packed
#ifdef XBOX_TEXTURE_TABLE
    , uint drawIndex : TEXCOORD3
#endif
    )
{
#ifdef XBOX_TEXTURE_TABLE
    dt = loadDrawTable(drawTable, drawIndex);
#endif
    DrawVertex v = (DrawVertex)0;
    v.position = float4(packed.position, 1);
    int3 components = int3(asint(packed.normal << 21) >> 21, asint(packed.normal << 10) >> 21, asint(packed.normal) >> 22);
    v.normal = float4(max(-1.0, float3(components) / float3(1023, 1023, 511)), 1);
    v.color = currentColor;
    v.secondary = currentSecondary;
    v.texcoord = arrayEnabled.x ? float4(packed.uv, 0, 1) : currentUV;
    v.tap1 = arrayEnabled.y ? float4(packed.uv, 0, 1) : currentTap;
#else
Output main(DrawVertex v
#ifdef XBOX_TEXTURE_TABLE
    , uint drawIndex : TEXCOORD8
#endif
    )
{
#ifdef XBOX_TEXTURE_TABLE
    dt = loadDrawTable(drawTable, drawIndex);
#endif
#ifdef XBOX_PACKED_COLOR
    v.color = v.color.bgra;
    v.secondary = (lightingOptions.x & 4) ? v.secondary.bgra : 0;
    if (!(lightingOptions.x & 4) || !(lightingOptions.y & 0x20000)) v.secondary.a = 1;
#endif
#endif
    if (uvTransform.x != 0)
        v.texcoord = float4(dot(v.texcoord, texmat[0]), dot(v.texcoord, texmat[1]),
                            dot(v.texcoord, texmat[2]), dot(v.texcoord, texmat[3]));
    v.texcoord.xy *= uvTransform.yz;
    float4 p = v.position;
    float2 xy = (p.xy * sizeScale.zw + bias.xy) / sizeScale.xy;
    Output o;
#ifdef XBOX_TEXTURE_TABLE
    o.drawIndex = drawIndex;
#endif
    float z0 = fixedTransform.y < 0 ? (1.0 - p.z) : p.z;
    o.position = float4(xy * float2(2, -2) + float2(-1, 1), z0, 1) / p.w;
    o.eyePos = 0;
    o.eyeNormal = 0;
    o.currUVClip = 0;
    o.prevUVClip = 0;
    if (fixedTransform.x == 1)
    {
        float2 pointOffset = fixedTransform.z > 0 ? (v.texcoord.xy - .5) * fixedTransform.z : 0;
        float4 clip = float4(dot(p, composite[0]), dot(p, composite[1]),
                             dot(p, composite[2]), dot(p, composite[3]));
        float w = clip.w == 0 ? 1e-20 : clip.w;
        float2 rawScreen = clip.xy / w + viewportOffset.xy;
        float2 screen = (motionJitter.z != 0 ? rawScreen : trunc(rawScreen * 16) / 16) + pointOffset;
        o.position = float4((screen / sizeScale.xy * float2(2, -2) + float2(-1, 1)) * w,
                            clip.z / fixedTransform.y, w);
        o.currUVClip = float4(
            (clip.x + (viewportOffset.x + pointOffset.x) * w) / sizeScale.x - rasterOrigin.x * .5 * w,
            (clip.y + (viewportOffset.y + pointOffset.y) * w) / sizeScale.y + rasterOrigin.y * .5 * w,
            w, motionJitter.w);
        o.prevUVClip = float3(
            dot(p, prevUVRow0),
            dot(p, prevUVRow1),
            dot(p, prevWRow));
        float4 eyeP = float4(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]), dot(p, model[3]));
        o.eyePos = eyeP.w != 0 ? eyeP.xyz / eyeP.w : eyeP.xyz;
        o.eyeNormal = float3(dot(v.normal.xyz, inverseModel[0].xyz),
                             dot(v.normal.xyz, inverseModel[1].xyz),
                             dot(v.normal.xyz, inverseModel[2].xyz));
    }
    else if (fixedTransform.x == 2)
    {
        float w = fixedTransform.z;
        float3 projected = float3(dot(p, composite[0]), dot(p, composite[1]), w);
        float3 screen = projected * composite[2].xyz / w + viewportOffset.xyz;
        screen.xy = trunc(screen.xy * 16) / 16;
        float zNorm = screen.z / abs(fixedTransform.y);
        float zOut = fixedTransform.y < 0 ? (1.0 - zNorm) : zNorm;
        o.position = float4((screen.xy / sizeScale.xy * float2(2,-2) + float2(-1,1)) * w,
                            zOut * w, w);
    }
#ifndef XBOX_TEXTURE_TABLE
    else if (fixedTransform.x == 3 || fixedTransform.x == 5)
    {
        // Retail program 0x49d03c outputs oPos and oPts. Expand each sprite
        // in screen pixels so both graphics APIs can render variable point sizes.
        float4 clip = float4(dot(p, composite[0]), dot(p, composite[1]),
                             dot(p, composite[2]), dot(p, composite[3]));
        // RCC bounds the reciprocal magnitude between 2^-64 and 2^64.
        float rw = clampedReciprocal(clip.w);
        float3 screen = clip.xyz * float3(sizeScale.zw, fixedTransform.w) * rw + viewportOffset.xyz;
        float diameter = min(max(bias.x * rw * fixedTransform.z, bias.y), bias.z);
        screen.xy = trunc(screen.xy * 16) / 16 + (v.texcoord.xy - .5) * diameter;
        float zNorm = screen.z / abs(fixedTransform.y);
        float zOut = fixedTransform.y < 0 ? (1.0 - zNorm) : zNorm;
        o.position = float4((screen.xy / sizeScale.xy * float2(2,-2) + float2(-1,1)) * clip.w,
                            zOut * clip.w, clip.w);
    }
#endif
    o.color = v.color;
#ifndef XBOX_TEXTURE_TABLE
    if (fixedTransform.x == 5)
    {
        float3 position = float3(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]));
        float3 lit = texmat[1].rgb + pointSpotlight(position, 2);
        if (inverseModel[1].x == 2) lit += pointSpotlight(position, 10);
        o.color = saturate(v.color * float4(lit * texmat[0].rgb, texmat[0].a));
    }
#endif
    o.uvq = float3(v.texcoord.xy, fixedTransform.x != 0 ? v.texcoord.w : 1);
    o.secondaryColor = v.secondary;
    if ((lightingOptions.x & (1u | 8u | 32u)) == 1u) lightSurface(v, o.color, o.secondaryColor);
#if !defined(XBOX_PACKED_NORMAL) && !defined(XBOX_TEXTURE_TABLE)
    if (fixedTransform.x == 4)
    {
        // 0x49cf24 uses RCP for texture projection and RCC for viewport projection.
        p.xy *= projectedInputs[2].xy;
        float4 world = float4(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]), dot(p, model[3]));
        world.xyz += projectedInputs[0].xyz;
        float4 clip = float4(dot(world, composite[0]), dot(world, composite[1]),
                             dot(world, composite[2]), dot(world, composite[3]));
        float3 screen = clip.xyz * bias.xyz * clampedReciprocal(clip.w) + viewportOffset.xyz;
        screen.xy = trunc(screen.xy * 16) / 16;
        float zNorm = screen.z / abs(fixedTransform.y);
        float zOut = fixedTransform.y < 0 ? (1.0 - zNorm) : zNorm;
        o.position = float4((screen.xy / sizeScale.xy * float2(2,-2) + float2(-1,1)) * clip.w,
                            zOut * clip.w, clip.w);
        o.color = v.color * projectedInputs[1].wzyx;
        o.uvq = float3((clip.xy * projectedUV[0].xy / clip.w + projectedUV[1].xy) * fixedTransform.zw, 1);
        o.secondaryColor = 0;
    }
#elif defined(XBOX_TEXTURE_TABLE) && !defined(XBOX_PACKED_NORMAL) && !defined(XBOX_PACKED_STATIC) && !defined(XBOX_PACKED_COLOR)
    if (fixedTransform.x == 4)
    {
        p.xy *= inverseModel[2].xy;
        float4 world = float4(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]), dot(p, model[3]));
        world.xyz += inverseModel[0].xyz;
        float4 clip = float4(dot(world, composite[0]), dot(world, composite[1]),
                             dot(world, composite[2]), dot(world, composite[3]));
        float3 screen = clip.xyz * inverseModel[3].xyz * clampedReciprocal(clip.w) + viewportOffset.xyz;
        screen.xy = trunc(screen.xy * 16) / 16;
        float zNorm = screen.z / abs(fixedTransform.y);
        float zOut = fixedTransform.y < 0 ? (1.0 - zNorm) : zNorm;
        o.position = float4((screen.xy / sizeScale.xy * float2(2,-2) + float2(-1,1)) * clip.w,
                            zOut * clip.w, clip.w);
        o.color = v.color * inverseModel[1].wzyx;
        o.uvq = float3((clip.xy * dt.texmat0[0].xy / clip.w + dt.texmat0[1].xy) * fixedTransform.zw, 1);
        o.secondaryColor = 0;
    }
#endif
    o.env1 = o.env2 = 0;
    o.maskUV = float3(0,0,1);
    o.fogFactor = 1;
    if (fog.x != 0)
    {
        float3 eye = float3(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]));
        o.fogFactor = saturate(fog.y + length(eye) * fog.z - 1);
    }
#ifndef XBOX_TEXTURE_TABLE
    if (reflectOptions.x >= 4)
    {
        float4 eye = float4(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]), dot(p, model[3]));
        o.env1 = float3(dot(eye, texmat[4]), dot(eye, texmat[5]), dot(eye, texmat[6]));
        if (reflectOptions.x == 7)
            o.maskUV = float3(dot(v.tap1, texmat[12]), dot(v.tap1, texmat[13]), dot(v.tap1, texmat[15]));
        if (reflectOptions.x >= 6)
            o.env2 = float3(dot(eye, texmat[8]), dot(eye, texmat[9]), dot(eye, texmat[10]));
        else if (reflectOptions.x == 5)
            o.env2 = float3(dot(v.tap1, texmat[8]), dot(v.tap1, texmat[9]), dot(v.tap1, texmat[11]));
    }
    else if (reflectOptions.x == 3)
    {
        o.env1 = v.tap1.xyw;
        o.env2 = v.tap2.xyw;
        o.maskUV = v.tap3.xyw;
        o.uvq.z = v.texcoord.w;
    }
    else if (reflectOptions.x == 2)
    {
        float4 uv1 = v.tap1;
        o.env1 = float3(dot(uv1, texmat[4]), dot(uv1, texmat[5]), dot(uv1, texmat[7]));
    }
    else if (reflectOptions.x == 1)
    {
        float3 n = float3(dot(v.normal.xyz, inverseModel[0].xyz),
                          dot(v.normal.xyz, inverseModel[1].xyz),
                          dot(v.normal.xyz, inverseModel[2].xyz));
        if (reflectOptions.y != 0) n = normalize(n);
        float3 eye = float3(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]));
        float3 direction = reflect(reflectOptions.z != 0 ? float3(0,0,1) : normalize(eye), n);
        float4 normalCoord = (reflectOptions.w != 0 && reflectOptions.w != 9) ? v.texcoord : float4(n, v.texcoord.w);
        o.uvq = float3(dot(normalCoord, texmat[0]), dot(normalCoord, texmat[1]), dot(normalCoord, texmat[3]));
        float4 reflected = float4(direction, 1);
        if (reflectOptions.w == 4 || reflectOptions.w == 6)
            o.uvq = float3(dot(reflected, texmat[0]), dot(reflected, texmat[1]), dot(reflected, texmat[3]));
        o.env1 = float3(dot(reflected, texmat[4]), dot(reflected, texmat[5]), dot(reflected, texmat[6]));
        o.env2 = float3(dot(reflected, texmat[8]), dot(reflected, texmat[9]), dot(reflected, texmat[10]));
        if (reflectOptions.w == 3 || reflectOptions.w >= 6)
        {
            o.env1.z = dot(reflected, texmat[7]);
            o.env2.z = dot(reflected, texmat[11]);
        }
        float4 maskCoord = reflectOptions.w == 5 || reflectOptions.w == 8 ? v.tap1 : float4(n, 1);
        o.maskUV = float3(dot(maskCoord, texmat[12]), dot(maskCoord, texmat[13]), dot(maskCoord, texmat[15]));
        if (reflectOptions.w == 7)
            o.maskUV = float3(dot(reflected, texmat[12]), dot(reflected, texmat[13]), dot(reflected, texmat[15]));
        if (reflectOptions.w == 2)
            o.maskUV = float3(dot(reflected, texmat[12]), dot(reflected, texmat[13]), dot(reflected, texmat[14]));
    }
#endif
#ifdef XBOX_TEXTURE_TABLE
    if ((dt.drawMeta.w & 15u) == 2u)
    {
        float4 uv1 = v.tap1;
        o.env1 = float3(dot(uv1, dt.texmat1[0]), dot(uv1, dt.texmat1[1]), dot(uv1, dt.texmat1[2]));
    }
    else if ((dt.drawMeta.w & 15u) == 3u)
    {
        float3 n = float3(dot(v.normal.xyz, inverseModel[0].xyz),
                          dot(v.normal.xyz, inverseModel[1].xyz),
                          dot(v.normal.xyz, inverseModel[2].xyz));
        float3 eye = float3(dot(p, model[0]), dot(p, model[1]), dot(p, model[2]));
        DrawTableEntry dt0 = dt;
        dt = loadDrawTableReflVertExtra(drawTable, drawIndex + 1);
        uint4 ro = arrayEnabled;
        if (ro.y != 0) n = normalize(n);
        float3 direction = reflect(ro.z != 0 ? float3(0,0,1) : normalize(eye), n);
        float4 normalCoord = ro.w != 0 ? v.texcoord : float4(n, v.texcoord.w);
        o.uvq = float3(dot(normalCoord, dt0.texmat0[0]), dot(normalCoord, dt0.texmat0[1]), dot(normalCoord, dt0.texmat0[3]));
        float4 reflected = float4(direction, 1);
        if (ro.w == 4 || ro.w == 6)
            o.uvq = float3(dot(reflected, dt0.texmat0[0]), dot(reflected, dt0.texmat0[1]), dot(reflected, dt0.texmat0[3]));
        o.env1 = float3(dot(reflected, dt0.texmat1[0]), dot(reflected, dt0.texmat1[1]), dot(reflected, dt0.texmat1[2]));
        o.env2 = float3(dot(reflected, bias), dot(reflected, composite[0]), dot(reflected, composite[1]));
        if (ro.w == 3 || ro.w >= 6)
        {
            o.env1.z = dot(reflected, sizeScale);
            o.env2.z = dot(reflected, composite[2]);
        }
        float4 maskCoord = ro.w == 5 || ro.w == 8 ? v.tap1 : float4(n, 1);
        o.maskUV = float3(dot(maskCoord, composite[3]), dot(maskCoord, viewportOffset), dot(maskCoord, model[0]));
        if (ro.w == 7)
            o.maskUV = float3(dot(reflected, composite[3]), dot(reflected, viewportOffset), dot(reflected, model[0]));
        if (ro.w == 2)
            o.maskUV = float3(dot(reflected, composite[3]), dot(reflected, viewportOffset), dot(reflected, fixedTransform));
        dt = dt0;
    }
#endif
    // Per-pixel lighting (bits 8u and 32u) reads interpolated eyePos and eyeNormal directly
    // without overwriting env1/env2, so it works on single-texture, dual-texture, and cubemapped draws.
    // Guest screen coordinates include the viewport origin. SDL adds it
    // again when mapping clip coordinates into the bound viewport.
    o.position.xy -= rasterOrigin.xy * o.position.w;
    if (fixedTransform.x != 0)
        o.position.xy += motionJitter.xy * o.position.w;
    if (uvTransform.w != 0.0)
    {
        float zNdc = o.position.z / max(abs(o.position.w), 1e-6);
        if ((lightingOptions.x & 0x40000000u) != 0u)
        {
            if (o.position.w > 0.0 && fixedTransform.x == 1)
            {
                float eyeZ = abs(o.eyePos.z);
                float denom = max(eyeZ - uvTransform.w, eyeZ * 0.5);
                float dz = denom > 1e-4 ? max(o.position.z, 0.0) * (uvTransform.w / denom) : 0.0;
                dz = min(max(dz, 0.0), max(0.0, (1.0 - zNdc) * 0.5) * o.position.w);
                o.position.z += dz;
            }
        }
        else if ((lightingOptions.x & 0x80000000u) != 0u)
        {
            if (o.position.w > 0.0 && fixedTransform.x == 1)
            {
                float eyeZ = abs(o.eyePos.z);
                float denom = max(eyeZ - uvTransform.w, eyeZ * 0.5);
                float dz = denom > 1e-4 ? max(o.position.w - o.position.z, 0.0) * (uvTransform.w / denom) : 0.0;
                dz = min(max(dz, 0.0), max(0.0, zNdc * 0.5) * o.position.w);
                o.position.z -= dz;
            }
        }
#ifdef XBOX_TEXTURE_TABLE
        else
        {
            o.position.z += uvTransform.w * (1.1920929e-7 * max(abs(zNdc), 1e-6)) * o.position.w;
        }
#endif
    }
    return o;
}
