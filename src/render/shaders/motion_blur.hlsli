// Vectors are current-minus-previous, in unjittered UV units per rendered frame.
// The velocity alpha channel is 0 for invalid history, 1 for world geometry,
// and 2+ for a car's shared motion layer. All valid layers retain normal vectors.
// Use a fixed 1/120-second exposure (180 degrees at 60 Hz) rather than varying
// the apparent blur with presentation FPS. Radii below are half-exposure pixels.
cbuffer Settings : register(b0, space3)
{
    float4 dimensions; // input width/height, output width/height
    float4 exposure;   // half-exposure/frame interval, max input radius, near, linear HDR flag
    float4 jitterUV;   // color is unjittered after DLSS; depth/velocity still are jittered
    // Homogeneous UV projection of each wheel plane: pivot, Y axis, Z axis.
    // 64 wheels cover the player and rivals without a silhouette-based guess.
#ifdef XBOX_CAMERA_MOTION
    float4 xboxProjection;
    float4 mirrorRect;        // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
    float4 cameraFocal;       // xy = abs(m0/m11), abs(m5/m11); zw = unjittered principal point offset
    float4 radialBounds;      // uv rectangle around every spinning wheel on screen (1,1,0,0 when empty)
    float4 radialHubs[8];        // xyz = current pivot in canonical camera space, w = unwrapped radians/subframe
    float4 radialAxes[8];        // xyz = unit rotation axis in canonical camera space, w = velocity.w motion layer ID
    float4 radialExtents[8];     // x = outer radius (negative for a tire), y = half width, zw = pivot screen UV travel (prev - curr)
    float4 radialWheelBounds[8]; // tight per-wheel screen UV rectangle (minU, minV, maxU, maxV)
#else
    float4 wheelProjection[192];
#endif
};

struct Input { float4 position : SV_Position; float2 uv : TEXCOORD0; };

float2 halfMotion(float4 motion)
{
    if (motion.w == 0 || !all(isfinite(motion.xy)))
        return 0;
    float2 pixels = motion.xy * dimensions.xy * exposure.x;
    return pixels * min(1, exposure.y / max(length(pixels), 0.0001));
}
