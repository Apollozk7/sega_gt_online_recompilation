// Depth-aware tile/neighbor reconstruction, following McGuire et al. (I3D 2012),
// with symmetric stratified taps and a second trajectory for differing local motion.
// https://casual-effects.com/research/McGuire2012Blur/index.html
#include "motion_blur.hlsli"
Texture2D<float4> scene : register(t0, space2);
Texture2D<float4> velocity : register(t1, space2);
Texture2D<float> depth : register(t2, space2);
Texture2D<float2> neighbors : register(t3, space2);
SamplerState sceneSampler : register(s0, space2);
SamplerState velocitySampler : register(s1, space2);
SamplerState depthSampler : register(s2, space2);
SamplerState neighborSampler : register(s3, space2);
#ifdef XBOX_CAMERA_MOTION
Texture2D<float4> origScene : register(t4, space2);
SamplerState origSampler : register(s4, space2);
#else
Texture2D<float4> wheelMask : register(t4, space2);
SamplerState wheelSampler : register(s4, space2);
#endif

#include "srgb.hlsli"

float3 linearColor(float3 color)
{
#ifdef XBOX_CAMERA_MOTION
    return (exposure.w != 0 || exposure.z != 0) ? max(color, 0.0) : decodeSRGBFastHdr(color);
#else
    return exposure.w != 0 ? color : decodeSRGBFastHdr(color);
#endif
}

float3 outputColor(float3 color)
{
#ifdef XBOX_CAMERA_MOTION
    if (exposure.z != 0)
        return encodeSRGBFastHdr(color);
#endif
    return exposure.w != 0 ? color : encodeSRGBFastHdr(color);
}

float linearDepth(float2 uv)
{
    float d = depth.SampleLevel(depthSampler, uv + jitterUV.xy, 0);
#ifdef XBOX_CAMERA_MOTION
    if (d <= 0.0 || d >= 1.0)
        return 1e6;
    float denominator = d * xboxProjection.y - xboxProjection.x;
    float z = abs(denominator) > 1e-8 ? abs((xboxProjection.z - d * xboxProjection.w) / denominator) : 1e6;
    return isfinite(z) ? min(z, 1e6) : 1e6;
#else
    return exposure.z / max(1 - d, 0.000001);
#endif
}

// A bilinear color footprint can straddle a silhouette even when its nearest
// depth sample belongs to the car. Validate each color texel before combining
// it, so a one-pixel plate cannot borrow road color through the linear sampler.
// Return premultiplied linear radiance and its surviving bilinear weight.
float4 surfaceColor(float2 uv, float referenceDepth, float motionLayer, uint wheelId)
{
    float2 pixel = uv * dimensions.zw - 0.5;
    int2 origin = int2(floor(pixel));
    float2 fraction = frac(pixel);
    float4 result = 0;
    [unroll] for (int y = 0; y < 2; ++y)
        [unroll] for (int x = 0; x < 2; ++x)
        {
            int2 texel = origin + int2(x, y);
            if (any(texel < 0) || any(texel >= int2(dimensions.zw)))
                continue;
            float2 texelUV = (float2(texel) + 0.5) / dimensions.zw;
            float z = linearDepth(texelUV);
            float tolerance = 0.02 * min(referenceDepth, z) + 0.01;
            float compatible = saturate(1 - abs(z - referenceDepth) / tolerance);
            if (velocity.SampleLevel(velocitySampler, texelUV + jitterUV.xy, 0).w != motionLayer)
                compatible = 0;
#ifndef XBOX_CAMERA_MOTION
            if (wheelId != 0 && uint(wheelMask.SampleLevel(wheelSampler,
                                                         texelUV + jitterUV.xy, 0).w) != wheelId)
                compatible = 0;
#endif
            float2 bilinear = lerp(1 - fraction, fraction, float2(x, y));
            float weight = bilinear.x * bilinear.y * compatible;
            if (weight > 0)
                result += float4(linearColor(scene.Load(int3(texel, 0)).rgb), 1) * weight;
        }
    return result;
}

float coverage(float2 delta, float2 motion)
{
    float radius = length(motion);
    if (radius < 0.25)
        return 0;
    float2 direction = motion / radius;
    float along = abs(dot(delta, direction));
    float across = abs(delta.x * direction.y - delta.y * direction.x);
    return saturate(1 - along / radius) * (1 - smoothstep(0.75, 1.75, across));
}

#ifndef XBOX_CAMERA_MOTION
// Project a rotated point on the wheel's actual plane. The homogeneous
// basis produces an ellipse and perspective foreshortening without fitting
// circles to the image or blurring neighbouring bodywork.
float3 wheelHomogeneous(uint id, float2 plane)
{
    uint base = (id - 1) * 3;
    float3 p = wheelProjection[base].xyz + plane.x * wheelProjection[base + 1].xyz +
               plane.y * wheelProjection[base + 2].xyz;
    return p;
}

float2 projectWheel(uint id, float2 plane)
{
    float3 p = wheelHomogeneous(id, plane);
    return p.xy / max(p.z, 0.0001);
}

float2 rotateWheel(float2 coord, float angle)
{
    float c = cos(angle), s = sin(angle);
    return float2(coord.x * c - coord.y * s, coord.x * s + coord.y * c);
}

float4 blurWheel(float2 uv, float4 center, float4 wheel)
{
    uint id = uint(wheel.w);
    float2 projected = projectWheel(id, wheel.xy);
    // Keep camera/chassis translation while replacing the rotational chord
    // in the ordinary velocity buffer with a true curved trajectory.
    float2 spinDisplacement = projected - projectWheel(id, rotateWheel(wheel.xy, -wheel.z));
    float2 frameMotion = velocity.SampleLevel(velocitySampler, uv + jitterUV.xy, 0).xy;
    float2 translation = (frameMotion - spinDisplacement) * exposure.x;
    float angle = clamp(wheel.z * exposure.x, -1.5707963, 1.5707963);
    float wheelRadius = length((projected - projectWheel(id, 0)) * dimensions.xy);
    float radius = max(wheelRadius * abs(angle), length(translation * dimensions.xy));
    if (!isfinite(radius) || radius < 0.25)
        return center;
    float limiter = min(1, exposure.y / max(radius, 0.0001));
    angle *= limiter;
    translation *= limiter;
    int pairs = int(clamp(ceil(radius * limiter * dimensions.w / dimensions.y), 4, 16));
    float3 sum = linearColor(center.rgb);
    float weight = 1;
    float centerDepth = linearDepth(uv);
    [loop] for (int i = 0; i < pairs; ++i)
    {
        float t = (i + 0.5) / pairs;
        [unroll] for (int side = -1; side <= 1; side += 2)
        {
            float time = t * side;
            float2 tapPlane = rotateWheel(wheel.xy, angle * time);
            float2 tapUV = uv + projectWheel(id, tapPlane) - projected + translation * time;
            if (any(tapUV < 0.5 / dimensions.zw) || any(tapUV > 1 - 0.5 / dimensions.zw))
                continue;
            float4 tapWheel = wheelMask.SampleLevel(wheelSampler, tapUV + jitterUV.xy, 0);
            if (uint(tapWheel.w) != id)
                continue; // Depth-tested ID excludes body, brakes, road and other wheels.
            float tapDepth = linearDepth(tapUV);
            float tolerance = 0.02 * min(centerDepth, tapDepth) + 0.01;
            // Compare against the rotated plane, not the centre pixel: the
            // wheel's own depth varies along an ellipse in an oblique view.
            float expectedDepth = wheelHomogeneous(id, tapPlane).z;
            float contribution = saturate(1 - abs(tapDepth - expectedDepth) / tolerance);
            if (contribution <= 0)
                continue;
            float layer = velocity.SampleLevel(velocitySampler, tapUV + jitterUV.xy, 0).w;
            float4 sample = surfaceColor(tapUV, tapDepth, layer, id);
            sum += sample.rgb * contribution;
            weight += sample.a * contribution;
        }
    }
    return float4(outputColor(sum / weight), center.a);
}

#endif

#ifdef XBOX_CAMERA_MOTION
// Spinning wheel radial blur (Spartan Engine algorithm):
// A spinning wheel moves in two ways during the exposure: it turns about its axle and its pivot
// travels. Each pixel is integrated by walking the surface point under it back and forth through
// both and reading what the current frame shows there. Positions are in canonical camera space.
static const int   SPIN_MAX_TAPS        = 12;
static const float SPIN_MIN_BLUR_PX     = 0.75;
static const float SPIN_MAX_HALF_ANGLE  = 0.785398; // past 45 degrees each way a streak reads the same
static const float SPIN_RIM_FRACTION    = 0.8;      // fraction of radius where open spokes give way to solid tire
static const float SPIN_TIRE_FADE       = 0.12;     // width of that transition, fraction of rim radius
static const float SPIN_TIRE_MAX_SPEED  = 9.5;      // m/s: rubber keeps its shape and tread lettering
static const float SPIN_TIRE_TAIL_MIN   = 0.12;
static const float SPIN_TIRE_TAIL_POWER = 0.85;

struct spinner
{
    float  id;        // velocity.w motion layer of this wheel
    float3 pivot;     // canonical camera space
    float3 axis;      // unit spin axis in canonical camera space
    float  angle;     // unwrapped radians per rendered sub-frame
    float  radius;
    float  halfWidth;
    bool   tire;
    bool   disc;      // flat and turning about its own axis, so its spokes sweep over what shows between them
    float2 travelUV;  // screen UV motion of the pivot, previous minus current
};

bool isValidSpinUV(float2 uv)
{
    if (any(uv < 0.0) || any(uv > 1.0))
        return false;
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw))
        return false;
    return true;
}

spinner spinnerLoad(uint index)
{
    float4 hub     = radialHubs[index];
    float4 axis    = radialAxes[index];
    float4 extents = radialExtents[index];

    spinner s;
    s.id        = axis.w;
    s.pivot     = hub.xyz;
    s.axis      = axis.xyz;
    s.angle     = hub.w;
    s.radius    = abs(extents.x);
    s.halfWidth = extents.y;
    s.tire      = extents.x < 0.0;
    s.disc      = s.radius > 0.0 && s.halfWidth <= 0.75 * s.radius;
    s.travelUV  = extents.zw;
    return s;
}

bool spinnerFind(float layer, out uint index)
{
    index = 0;
    uint count = (uint)jitterUV.w;
    if (layer < 31.5 || count == 0)
        return false;

    [loop] for (uint i = 0; i < count; ++i)
    {
        if (abs(radialAxes[i].w - layer) < 0.5)
        {
            index = i;
            return true;
        }
    }
    return false;
}

// Strict wheel stencil test: guarantees the sampled scene color texel lies completely
// inside this wheel's silhouette even when velocity is lower-resolution than scene (DLSS/FSR/XeSS).
bool spinnerCoversStrict(spinner s, float2 uv, bool alignedInputs, out int2 exactTexel)
{
    exactTexel = clamp(int2(floor(uv * dimensions.zw)), 0, int2(dimensions.zw) - 1);
    if (alignedInputs)
    {
        float layer = velocity.Load(int3(exactTexel, 0)).w;
        return abs(layer - s.id) < 0.5;
    }

    int2 velMax = int2(dimensions.xy) - 1;
    float2 vPx  = (uv + jitterUV.xy) * dimensions.xy - 0.5;
    int2 v0     = int2(floor(vPx));
    [unroll] for (int dy = 0; dy <= 1; ++dy)
    {
        [unroll] for (int dx = 0; dx <= 1; ++dx)
        {
            int2 vt = clamp(v0 + int2(dx, dy), 0, velMax);
            if (abs(velocity.Load(int3(vt, 0)).w - s.id) >= 0.5)
                return false;
        }
    }
    return true;
}

float3 spinViewRay(float2 uv)
{
    float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
    return float3((ndc - cameraFocal.zw) / cameraFocal.xy, 1.0);
}

float3 spinScenePoint(float2 uv)
{
    return spinViewRay(uv) * linearDepth(uv);
}

float2 spinScreenPoint(float3 position, out float viewDepth)
{
    viewDepth = position.z;
    if (viewDepth <= 1e-6)
        return float2(-1.0, -1.0);
    float2 ndc = position.xy * cameraFocal.xy / viewDepth + cameraFocal.zw;
    return ndc * float2(0.5, -0.5) + 0.5;
}

float3 spinColorAt(float2 uv)
{
    return linearColor(scene.SampleLevel(sceneSampler, uv, 0).rgb);
}

float sweptHalfAngle(spinner s, float exposureScale)
{
    return sign(s.angle) * min(abs(s.angle) * exposureScale, SPIN_MAX_HALF_ANGLE);
}

struct spinSweep
{
    float3 center;
    float3 axis;
    float  centerAlongAxis;
    float  halfAngle;
    float3 anchor;
    float3 ray;
    float3 anchorDrift;
    float3 rayDrift;
};

spinSweep sweepCreate(spinner s, float2 uv, float3 anchor, float2 resolution, float exposureScale)
{
    float maxTravelPx = exposure.y * (resolution.y / max(dimensions.y, 1.0));
    float2 travelPx   = -s.travelUV * exposureScale * resolution;
    travelPx         *= min(1.0, maxTravelPx / max(length(travelPx), 1e-6));
    float2 uvAhead    = uv + travelPx / resolution;

    spinSweep w;
    w.center          = s.pivot + s.axis * dot(s.axis, anchor - s.pivot);
    w.axis            = s.axis;
    w.centerAlongAxis = dot(w.center, s.axis);
    w.halfAngle       = sweptHalfAngle(s, exposureScale);
    w.anchor          = anchor;
    w.ray             = spinViewRay(uv);
    w.rayDrift        = spinViewRay(uvAhead) - w.ray;
    w.anchorDrift     = w.rayDrift * anchor.z;
    return w;
}

float3 sweepPointTrig(spinSweep w, float t, float sn, float cs)
{
    float3 position = w.anchor - w.anchorDrift * t;
    float3 ray      = w.ray - w.rayDrift * t;

    float facing = dot(ray, w.axis);
    if (facing * facing > 0.0625 * dot(ray, ray))
    {
        float distance = w.centerAlongAxis / facing;
        if (distance > 0.0)
        {
            // Point lies on the spin plane, so offset is orthogonal to w.axis.
            float3 offset = ray * distance - w.center;
            return w.center + offset * cs + cross(w.axis, offset) * sn;
        }
    }

    float3 offset = position - w.center;
    return w.center + offset * cs + cross(w.axis, offset) * sn + w.axis * dot(w.axis, offset) * (1.0 - cs);
}

float3 sweepPoint(spinSweep w, float t)
{
    float sn, cs;
    sincos(-t * w.halfAngle, sn, cs);
    return sweepPointTrig(w, t, sn, cs);
}

float sweepLengthPx(spinSweep w, float2 uv, float2 resolution)
{
    float snHalf, csHalf;
    sincos(0.5 * w.halfAngle, snHalf, csHalf);
    float snFull = 2.0 * snHalf * csHalf;
    float csFull = csHalf * csHalf - snHalf * snHalf;

    float longest = 0.0;
    [unroll] for (int side = -1; side <= 1; side += 2)
    {
        float lengthPx = 0.0;
        float2 previous = uv;
        float viewDepth;
        float2 mid = spinScreenPoint(sweepPointTrig(w, side * 0.5, -side * snHalf, csHalf), viewDepth);
        if (viewDepth > 0.0)
        {
            lengthPx += length((mid - previous) * resolution);
            previous  = mid;
        }
        float2 endP = spinScreenPoint(sweepPointTrig(w, float(side), -side * snFull, csFull), viewDepth);
        if (viewDepth > 0.0)
        {
            lengthPx += length((endP - previous) * resolution);
        }
        longest = max(longest, lengthPx);
    }
    return longest;
}

float nearSide(float behind, float orbit)
{
    float tolerance = 0.1 + 0.5 * orbit;
    return saturate((behind + 2.0 * tolerance) / tolerance);
}

float3 spinBlur(float2 uv, float2 resolution, float exposureScale, float noise, spinner s, float3 anchor, float3 clearColor, bool alignedInputs)
{
    // Keep boundary pixels crisp when velocity is coarser than scene so radial blur
    // never pulls road or fender pixels across a low-res velocity edge.
    int2 centerTexel;
    if (!alignedInputs && !spinnerCoversStrict(s, uv, false, centerTexel))
        return clearColor;

    spinSweep w = sweepCreate(s, uv, anchor, resolution, exposureScale);
    float lengthPx = sweepLengthPx(w, uv, resolution);
    if (lengthPx < SPIN_MIN_BLUR_PX)
        return clearColor;

    float3 orbitOffset = anchor - w.center;
    float  orbit       = length(orbitOffset);

    float rubber     = 0.0;
    float colorReach = 1.0;
    if (s.tire && s.radius > 0.0)
    {
        float rim = s.radius * SPIN_RIM_FRACTION;
        rubber    = smoothstep(rim, rim * (1.0 + SPIN_TIRE_FADE), orbit);
        if (rubber > 0.001)
        {
            float speed = abs(s.angle) / max(jitterUV.z, 0.001) * orbit;
            colorReach  = lerp(1.0, min(1.0, SPIN_TIRE_MAX_SPEED / max(speed, 1e-6)), rubber);
        }
    }
    bool  hasRubber     = rubber > 0.001;
    float invColorReach = rcp(max(colorReach, 1e-6));

    float perceptualPx = lengthPx * (1080.0 / max(resolution.y, 1.0));
    int   taps         = clamp((int)ceil(perceptualPx * 0.48), 5, SPIN_MAX_TAPS);
    float tapStep      = rcp((float)taps);

    // Seed with the center pixel (strictly inside this wheel) and only accumulate taps
    // that remain strictly inside this wheel's stencil: zero road/bumper bleed possible.
    float3 coveredColor = clearColor;
    float  coveredTint  = 1.0;

    float tCur  = lerp(-1.0, 1.0, noise * tapStep);
    float tStep = 2.0 * tapStep;
    float snCur, csCur;
    sincos(-tCur * w.halfAngle, snCur, csCur);
    float dSn, dCs;
    sincos(-tStep * w.halfAngle, dSn, dCs);

    [loop] for (int i = 0; i < taps; ++i)
    {
        float  t        = tCur;
        float3 position = sweepPointTrig(w, t, snCur, csCur);
        tCur           += tStep;
        float nextCs    = csCur * dCs - snCur * dSn;
        snCur           = snCur * dCs + csCur * dSn;
        csCur           = nextCs;
        float  viewDepth;
        float2 tapUV    = spinScreenPoint(position, viewDepth);
        if (viewDepth <= 0.0 || !isValidSpinUV(tapUV))
            continue;

        int2 tapTexel;
        if (!spinnerCoversStrict(s, tapUV, alignedInputs, tapTexel))
            continue;

        float range     = length(position);
        float tapZ      = linearDepth(tapUV);
        float sceneDist = tapZ < 1e5 ? min(range * tapZ / max(viewDepth, 1e-6), 1e6) : 1e6;
        float behind    = sceneDist - range;
        float visible   = nearSide(behind, orbit);
        if (visible <= 1e-4)
            continue;

        float tailWeight = 1.0;
        if (hasRubber)
        {
            float absT = abs(t);
            if (absT < colorReach)
            {
                float tail = lerp(SPIN_TIRE_TAIL_MIN, 1.0, pow(saturate(1.0 - absT * invColorReach), SPIN_TIRE_TAIL_POWER));
                tailWeight = lerp(1.0, tail, rubber);
            }
            else
            {
                tailWeight = 0.0;
            }
        }
        float tint = visible * max(tailWeight, 1e-3);
        float3 color = alignedInputs
            ? linearColor(scene.Load(int3(tapTexel, 0)).rgb)
            : spinColorAt(tapUV);
        coveredColor += color * tint;
        coveredTint  += tint;
    }

    return coveredColor / coveredTint;
}
#endif

float4 main(Input input) : SV_Target0
{
    float2 uv = input.uv;
    int2 pixel = int2(input.position.xy);
#ifdef XBOX_CAMERA_MOTION
    bool fusedTemporal = exposure.z != 0;
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw))
        return fusedTemporal ? origScene.SampleLevel(origSampler, uv, 0) : scene.Load(int3(pixel, 0));
    float4 center = scene.Load(int3(pixel, 0));
    float outAlpha = center.a;
    if (fusedTemporal)
    {
        uint ow = 1u, oh = 1u;
        origScene.GetDimensions(ow, oh);
        int2 origPx = clamp(int2(uv * float2(ow, oh)), 0, int2(ow, oh) - 1);
        outAlpha = origScene.Load(int3(origPx, 0)).a;
    }

    // Radial blur strictly stenciled to spinning wheel pixels (velocity.w >= 32):
    // never runs outside the wheel silhouette and never pulls non-wheel taps inside.
    bool alignedInputs = (dimensions.x == dimensions.z) && (dimensions.y == dimensions.w) &&
                         (jitterUV.x == 0.0) && (jitterUV.y == 0.0);
    float spinNoise = frac(52.9829189 * frac(dot(float2(pixel), float2(0.06711056, 0.00583715))));
    spinner s       = (spinner)0;
    float3 anchor   = 0.0;
    bool spinning    = false;
    bool hasCenterMotion = false;
    float4 centerMotion = 0.0;
    bool hasSpinners = exposure.x > 0.0 && jitterUV.w > 0.5 &&
                       all(uv >= radialBounds.xy) && all(uv <= radialBounds.zw);
    if (hasSpinners)
    {
        // Tight per-wheel screen AABB test rejects >95% of non-wheel pixels inside the
        // coarse union rectangle before any velocity/depth fetch.
        uint hitMask = 0u;
        uint spinCount = (uint)jitterUV.w;
        [loop] for (uint wi = 0u; wi < spinCount; ++wi)
        {
            float4 wb = radialWheelBounds[wi];
            if (all(uv >= wb.xy) && all(uv <= wb.zw))
                hitMask |= (1u << wi);
        }
        if (hitMask != 0u)
        {
            centerMotion = alignedInputs
                ? velocity.Load(int3(pixel, 0))
                : velocity.SampleLevel(velocitySampler, uv + jitterUV.xy, 0);
            hasCenterMotion = true;
            uint spinIndex;
            if (spinnerFind(centerMotion.w, spinIndex))
            {
                s        = spinnerLoad(spinIndex);
                spinning = abs(sweptHalfAngle(s, exposure.x)) >= 1e-4;
                anchor   = spinScenePoint(uv);
            }
        }
    }
    if (spinning)
    {
        float3 result = spinBlur(uv, dimensions.zw, exposure.x, spinNoise, s, anchor, linearColor(center.rgb), alignedInputs);
        return float4(outputColor(result), outAlpha);
    }
#else
    float4 center = scene.SampleLevel(sceneSampler, uv, 0);
    float outAlpha = center.a;
    float4 wheel = wheelMask.SampleLevel(wheelSampler, uv + jitterUV.xy, 0);
    if (wheel.w >= 1 && wheel.w <= 64 && abs(wheel.z) > 0.00001)
        return blurWheel(uv, center, wheel);
#endif
    int2 sceneSize = int2(dimensions.zw);
    float2 invSceneSize = 1.0 / dimensions.zw;
    float2 invMotionSize = 1.0 / dimensions.xy;
    int2 tile = clamp(int2((uv + jitterUV.xy) * dimensions.xy) / 16,
                      0, (int2(dimensions.xy) + 15) / 16 - 1);
    float2 dominant = neighbors.Load(int3(tile, 0));
    float2 scaleRatio = dimensions.zw * invMotionSize;
    float radius = length(dominant * scaleRatio);
    if (radius < 0.75)
    {
#ifdef XBOX_CAMERA_MOTION
        return float4(fusedTemporal ? outputColor(max(center.rgb, 0.0)) : center.rgb, outAlpha);
#else
        return center;
#endif
    }
#ifdef XBOX_CAMERA_MOTION
    if (!hasCenterMotion)
    {
        centerMotion = alignedInputs
            ? velocity.Load(int3(pixel, 0))
            : velocity.SampleLevel(velocitySampler, uv + jitterUV.xy, 0);
    }
    float2 local = halfMotion(centerMotion);
    float localLen = length(local);
    float invLocalLen = rcp(max(localLen, 0.001));
    float centerRadius = length(local * scaleRatio);
    float centerDepth;
    if (alignedInputs)
    {
        float dCenter = depth.Load(int3(pixel, 0));
        float denomCenter = dCenter * xboxProjection.y - xboxProjection.x;
        centerDepth = abs(denomCenter) > 1e-8 ? abs((xboxProjection.z - dCenter * xboxProjection.w) / denomCenter) : 1e6;
    }
    else
    {
        centerDepth = linearDepth(uv);
    }
#else
    bool alignedInputs = false;
    float4 centerMotion = velocity.SampleLevel(velocitySampler, uv + jitterUV.xy, 0);
    float2 local = halfMotion(centerMotion);
    float localLen = length(local);
    float invLocalLen = rcp(max(localLen, 0.001));
    float centerRadius = length(local * scaleRatio);
    float centerDepth = linearDepth(uv);
#endif
    // Scale stratified tap count with perceptual screen-fraction motion rather than raw
    // 4x/5x supersample pixel count, keeping 3..7 stratified samples smooth and fast.
    float domLen = length(dominant);
    float perceptualRadius = domLen * (1080.0 * invMotionSize.y);
    int pairs = int(clamp(ceil(perceptualRadius * 0.20), 1, 3));
    float weight = float(pairs) / max(centerRadius, 1);
    float3 sum = linearColor(center.rgb) * weight;
    // Spatially stable stratification avoids coherent bands without temporal noise.
    float phase = frac(dot(float2(pixel), float2(0.754877666, 0.569840296)));
    float invPairs = 1.0 / float(pairs);
#ifdef XBOX_CAMERA_MOTION
    int2 motionMax = int2(dimensions.xy) - 1;
    float2 sceneToMotion = dimensions.xy * invSceneSize;
    float2 jitterMotionPx = jitterUV.xy * dimensions.xy;
    bool hasMirror = mirrorRect.z > mirrorRect.x;
    int2 mirrorPxMin = int2(floor(mirrorRect.xy * dimensions.zw));
    int2 mirrorPxMax = int2(ceil(mirrorRect.zw * dimensions.zw));
#endif
    [loop] for (int i = 0; i < pairs; ++i)
    {
        float t = (i + 0.25 + phase * 0.5) * invPairs;
        bool useLocal = ((i & 3) == 0 && centerRadius > 0.75);
        float2 path = useLocal ? local : dominant;
        float pathLen = useLocal ? localLen : domLen;
        float deltaLen = pathLen * t;
        float centerCoverage = saturate(1.0 - deltaLen * invLocalLen);
        [unroll] for (int side = -1; side <= 1; side += 2)
        {
            float2 delta = path * (t * side);
            int2 tapTexel = alignedInputs
                ? (pixel + int2(floor(delta + 0.5)))
                : int2(floor((uv + delta * invMotionSize) * dimensions.zw));
            // No clamp-to-edge duplication/stretching at screen boundaries.
            if (any(tapTexel < 0) || any(tapTexel >= sceneSize))
                continue;
            // Snap to exact texel center so depth, velocity, and scene.Load all validate
            // the same single texel with zero bilinear silhouette bleeding.
#ifdef XBOX_CAMERA_MOTION
            if (hasMirror && all(tapTexel >= mirrorPxMin) && all(tapTexel <= mirrorPxMax))
                continue;
            int2 mTexel = alignedInputs
                ? tapTexel
                : clamp(int2((float2(tapTexel) + 0.5) * sceneToMotion + jitterMotionPx), 0, motionMax);
            float dRaw = depth.Load(int3(mTexel, 0));
            float denom = dRaw * xboxProjection.y - xboxProjection.x;
            float tapDepth = (dRaw <= 0.0 || dRaw >= 1.0)
                ? 1e6
                : (abs(denom) > 1e-8 ? abs((xboxProjection.z - dRaw * xboxProjection.w) / denom) : 1e6);
            float4 tapVector = velocity.Load(int3(mTexel, 0));
#else
            float2 tapUV = (float2(tapTexel) + 0.5) * invSceneSize;
            float tapDepth = linearDepth(tapUV);
            float4 tapVector = velocity.SampleLevel(velocitySampler, tapUV + jitterUV.xy, 0);
#endif
            // Wheel rotation is confined to its radial blur pass; linear blur must never
            // smear wheel pixels onto road/fenders or smear road pixels onto a wheel.
#ifdef XBOX_CAMERA_MOTION
            if (tapVector.w >= 31.5 && abs(tapVector.w - centerMotion.w) >= 0.5)
                continue;
            if (centerMotion.w >= 31.5 && abs(tapVector.w - centerMotion.w) >= 0.5)
                continue;
#else
            float4 tapWheel = wheelMask.SampleLevel(wheelSampler, tapUV + jitterUV.xy, 0);
            if (centerRadius < .25 && tapWheel.w >= 1 && abs(tapWheel.z) > .00001 &&
                centerDepth <= tapDepth + .001)
                continue;
#endif
            // Depth tolerance is for samples on one surface, not permission for
            // fast road motion to replace a nearly stationary car attachment.
            // A nearer object may still blur over the car; a farther layer may not.
            if (centerMotion.w >= 2 && tapVector.w != centerMotion.w && tapDepth >= centerDepth)
                continue;
            float2 tapMotion = halfMotion(tapVector);
            float tapLenSq = dot(tapMotion, tapMotion);
            if (tapLenSq <= 1e-6 && centerCoverage <= 0.0)
                continue;
            float tapCoverage = tapLenSq > 1e-6 ? saturate(1.0 - deltaLen * rsqrt(tapLenSq)) : 0.0;
            float tolerance = 0.02 * min(centerDepth, tapDepth) + 0.01;
            float invTolerance = rcp(tolerance);
            float foreground = saturate(1 - (tapDepth - centerDepth) * invTolerance);
            float background = saturate(1 - (centerDepth - tapDepth) * invTolerance);
            float contribution = foreground * tapCoverage + background * centerCoverage +
                                 2 * tapCoverage * centerCoverage;
            if (contribution <= 0)
                continue;
            sum += linearColor(scene.Load(int3(tapTexel, 0)).rgb) * contribution;
            weight += contribution;
        }
    }
    // HDR radiance stays linear; UI and isolated transparent previews never enter this pass.
    float3 finalLinear = sum / max(weight, 0.0001);
    return float4(outputColor(finalLinear), outAlpha);
}
