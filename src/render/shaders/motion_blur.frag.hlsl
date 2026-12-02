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
    float denominator = d * xboxProjection.y - xboxProjection.x;
    return abs(denominator) > 1e-8 ? abs((xboxProjection.z - d * xboxProjection.w) / denominator) : 1e10;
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

float4 main(Input input) : SV_Target0
{
    float2 uv = input.uv;
    int2 pixel = int2(input.position.xy);
#ifdef XBOX_CAMERA_MOTION
    bool fusedTemporal = exposure.z != 0;
    if (mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw))
        return fusedTemporal ? origScene.SampleLevel(origSampler, uv, 0) : scene.Load(int3(pixel, 0));
    float4 center = scene.Load(int3(pixel, 0));
    float outAlpha = fusedTemporal ? origScene.SampleLevel(origSampler, uv, 0).a : center.a;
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
    bool alignedInputs = (dimensions.x == dimensions.z) && (dimensions.y == dimensions.w) &&
                         (jitterUV.x == 0.0) && (jitterUV.y == 0.0);
    float4 centerMotion = alignedInputs
        ? velocity.Load(int3(pixel, 0))
        : velocity.SampleLevel(velocitySampler, uv + jitterUV.xy, 0);
    float2 local = halfMotion(centerMotion);
    float localLen = length(local);
    float invLocalLen = rcp(max(localLen, 0.001));
    float centerRadius = length(local * scaleRatio);
    float centerDepth;
    if (alignedInputs)
    {
        float dCenter = depth.Load(int3(pixel, 0));
        float denomCenter = dCenter * xboxProjection.y - xboxProjection.x;
        centerDepth = abs(denomCenter) > 1e-8 ? abs((xboxProjection.z - dCenter * xboxProjection.w) / denomCenter) : 1e10;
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
    // 4x/5x supersample pixel count, keeping 5..13 stratified samples smooth and fast.
    float perceptualRadius = length(dominant) * (1080.0 * invMotionSize.y);
    int pairs = int(clamp(ceil(perceptualRadius * 0.42), 2, 6));
    float weight = float(pairs) / max(centerRadius, 1);
    float3 sum = linearColor(center.rgb) * weight;
    // Spatially stable stratification avoids coherent bands without temporal noise.
    float phase = frac(dot(float2(pixel), float2(0.754877666, 0.569840296)));
    float invPairs = 1.0 / float(pairs);
    [loop] for (int i = 0; i < pairs; ++i)
    {
        float t = (i + 0.25 + phase * 0.5) * invPairs;
        float2 path = ((i & 3) == 0 && centerRadius > 0.75) ? local : dominant;
        float pathLen = length(path);
        float deltaLen = pathLen * t;
        float centerCoverage = saturate(1.0 - deltaLen * invLocalLen);
        [unroll] for (int side = -1; side <= 1; side += 2)
        {
            float2 delta = path * (t * side);
            float2 rawTapUV = uv + delta * invMotionSize;
            int2 tapTexel = int2(floor(rawTapUV * dimensions.zw));
            // No clamp-to-edge duplication/stretching at screen boundaries.
            if (any(tapTexel < 0) || any(tapTexel >= sceneSize))
                continue;
            // Snap to exact texel center so depth, velocity, and scene.Load all validate
            // the same single texel with zero bilinear silhouette bleeding.
            float2 tapUV = (float2(tapTexel) + 0.5) * invSceneSize;
#ifdef XBOX_CAMERA_MOTION
            if (mirrorRect.z > mirrorRect.x && all(tapUV >= mirrorRect.xy) && all(tapUV <= mirrorRect.zw))
                continue;
#endif
            float tapDepth;
            float4 tapVector;
#ifdef XBOX_CAMERA_MOTION
            if (alignedInputs)
            {
                float dRaw = depth.Load(int3(tapTexel, 0));
                float denom = dRaw * xboxProjection.y - xboxProjection.x;
                tapDepth = abs(denom) > 1e-8 ? abs((xboxProjection.z - dRaw * xboxProjection.w) / denom) : 1e10;
                tapVector = velocity.Load(int3(tapTexel, 0));
            }
            else
#endif
            {
                tapDepth = linearDepth(tapUV);
                tapVector = velocity.SampleLevel(velocitySampler, tapUV + jitterUV.xy, 0);
            }
            // Wheel rotation is confined to its depth-tested mask. Neighbor velocity
            // must not smear it onto a stationary foreground brake/body surface.
#ifndef XBOX_CAMERA_MOTION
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
    return float4(outputColor(sum / max(weight, 0.0001)), outAlpha);
}
