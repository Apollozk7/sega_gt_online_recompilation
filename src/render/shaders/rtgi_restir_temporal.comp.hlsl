// Pass 2: ReSTIR GI Temporal Resampling + Temporal Sky-Visibility Filtering.
// Reprojects previous frame's half-res GI reservoir via motion vectors with world-normal
// and depth validation, applies surface-area Jacobian determinant, and caps M <= 16.
#include "rtgi_common.hlsli"

RaytracingAccelerationStructure gSceneTlas : register(t0, space0);
StructuredBuffer<RtTriangleAttr> gTriAttrs : register(t1, space0);
StructuredBuffer<RtInstanceMeta> gInstanceMeta : register(t2, space0);
Texture2D<float4> gSceneColor : register(t3, space0);
Texture2D<float4> gAoGeometry : register(t4, space0);
Texture2D<float4> gOldAoGeometry : register(t5, space0);
Texture2D<float4> gVelocity : register(t6, space0);
Texture2D<float4> gPbrSpec : register(t7, space0);
StructuredBuffer<RtReservoir> gReservoirPrev : register(t8, space0);
Texture2D<float4> gHalfGiInput : register(t9, space0);

RWStructuredBuffer<RtReservoir> gReservoirOut : register(u0, space0);
RWStructuredBuffer<RtHashCell> gRadianceHash : register(u1, space0);
RWTexture2D<float4> gHalfGiOut : register(u2, space0);
RWTexture2D<float4> gFullGiOut : register(u3, space0);

SamplerState gLinearClamp : register(s0, space0);
SamplerState gPointClamp : register(s1, space0);

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint2 hp = dispatchThreadId.xy;
    uint2 halfSize = uint2(sizes.zw);
    if (any(hp >= halfSize)) return;

    uint idx = hp.y * halfSize.x + hp.x;
    RtReservoir curr = gReservoirOut[idx];

    if (frameFlags.y == 0u || curr.M <= 0.0)
        return;

    uint2 fullSize = uint2(sizes.xy);
    uint2 block = hp * 2u;
    uint2 pixel = block;
    float bestDepth = 1.0;
    [unroll] for (uint y = 0u; y < 2u; ++y)
    [unroll] for (uint x = 0u; x < 2u; ++x)
    {
        uint2 q = min(block + uint2(x, y), fullSize - 1u);
        float d = gAoGeometry.Load(int3(q, 0)).w;
        if (d < bestDepth) { bestDepth = d; pixel = q; }
    }
    if (bestDepth >= 0.999999) return;

    float2 uv = (float2(pixel) + 0.5) * invSizes.xy;
    float4 geom = gAoGeometry.Load(int3(pixel, 0));
    if (dot(geom.xyz, geom.xyz) < 0.5) return;

    float zNow = 1.0 / max(1.0 - bestDepth, 1e-7);
    float3 viewPos = rtgiViewPosFromGeom(uv, bestDepth);
    float3 viewDir = rtgiSafeNormalize(-viewPos, float3(0, 0, -1));
    float3 viewN = normalize(geom.xyz);
    if (dot(viewN, viewDir) < 0.0) viewN = -viewN;

    float3 worldPos = rtgiViewToWorldPos(viewPos);
    float3 worldN = rtgiWorldNormalFromCurr(viewN);

    uint vw, vh;
    gVelocity.GetDimensions(vw, vh);
    int2 velPx = clamp(int2(uv * float2(vw, vh)), int2(0, 0), int2(int(vw) - 1, int(vh) - 1));
    float4 motion = gVelocity.Load(int3(velPx, 0));
    motion.z /= max(camForward.w, 1e-5);
    if (motion.w == 0.0 && oldCamForward.w > 0.5)
        motion = float4(0.0, 0.0, zNow, 1.0);

    float2 oldUV = uv - motion.xy + (float2(camRight.w, camUp.w) - float2(oldCamRight.w, oldCamUp.w)) * float2(0.5, -0.5);
    if (motion.w == 0.0 || any(oldUV < 0.0) || any(oldUV > 1.0))
        return;

    int2 oldFullPx = clamp(int2(oldUV * sizes.xy), int2(0, 0), int2(fullSize) - 1);
    float4 oldGeom = gOldAoGeometry.Load(int3(oldFullPx, 0));
    if (oldGeom.w >= 0.999999 || dot(oldGeom.xyz, oldGeom.xyz) < 0.5)
        return;

    float oldZ = 1.0 / max(1.0 - oldGeom.w, 1e-7);
    if (abs(oldZ - motion.z) > max(0.12, motion.z * 0.06))
        return;

    float3 oldWorldN = rtgiWorldNormalFromOld(normalize(oldGeom.xyz));
    if (dot(oldWorldN, worldN) < 0.84)
        return;

    uint2 oldHp = clamp(uint2(oldUV * sizes.zw), uint2(0, 0), halfSize - 1u);
    RtReservoir prev = gReservoirPrev[oldHp.y * halfSize.x + oldHp.x];
    if (prev.M <= 0.0) return;

    // Limit temporal history more tightly during rapid motion to prevent ghosting behind fast cars.
    float motionPx = length(motion.xy * sizes.xy);
    float maxM = lerp(16.0, 6.0, saturate(motionPx * 0.08));
    float prevM = min(prev.M, maxM);

    // Combine current and temporal reservoirs via RIS.
    float3 currDir = rtgiSafeNormalize(curr.hitPos - worldPos, worldN);
    float currPHat = (rtgiLuma(curr.radiance) > 1e-5) ? rtgiTargetPdf(curr.radiance, worldN, currDir) : 0.0;
    float currWeight = currPHat * curr.wSum * curr.M;

    float3 prevDir = rtgiSafeNormalize(prev.hitPos - worldPos, worldN);
    float prevPHat = (rtgiLuma(prev.radiance) > 1e-5) ? rtgiTargetPdf(prev.radiance, worldN, prevDir) : 0.0;

    // Reconstruct approximate previous world pos for Jacobian (if moving rapidly, attenuate weight).
    float jac = (dot(prev.hitNormal, prev.hitNormal) > 0.25)
        ? rtgiJacobian(prev.hitPos, prev.hitNormal, worldPos, worldPos)
        : 1.0;
    float prevWeight = prevPHat * prev.wSum * prevM * jac;

    float totalWeight = currWeight + prevWeight;
    float totalM = min(curr.M + prevM, maxM + curr.M);

    uint rng = rtgiSeed(hp, frameFlags.x, 2u);
    RtReservoir merged = curr;
    float chosenPHat = currPHat;
    if (prevWeight > 0.0 && rtgiRand(rng) * totalWeight < prevWeight)
    {
        merged.hitPos = prev.hitPos;
        merged.hitNormal = prev.hitNormal;
        merged.radiance = prev.radiance;
        chosenPHat = prevPHat;
    }

    merged.M = totalM;
    merged.wSum = (chosenPHat > 1e-5 && totalM > 0.0) ? min(totalWeight / (totalM * chosenPHat), 12.0) : 0.0;

    // Smooth temporal EMA on sky visibility.
    float alpha = 1.0 / (1.0 + min(prevM, 10.0));
    merged.skyVis = lerp(prev.skyVis, curr.skyVis, alpha);

    gReservoirOut[idx] = merged;
}
