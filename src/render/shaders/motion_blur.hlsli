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
    float4 mirrorRect; // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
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
