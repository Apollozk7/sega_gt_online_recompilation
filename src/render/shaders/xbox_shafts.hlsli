cbuffer ShaftSettings : register(b0, space3)
{
    float4 clipZW;            // scene depth linearization clip_z_w
    float4 focalOffset;       // abs(m0/m11), abs(m5/m11), m8/m11 + jx, m9/m11 + jy
    float4 viewSign;          // sign(m0), sign(m5), sign(m11), flags (bit0=hasCSM, bit1=hasPlayer, bit2=hdrOutput, bit3=isNight)
    float4 sunWorldDir;       // xyz = world-space unit dir TOWARD sun/moon, w = sunStrength (0..1)
    float4 sunViewDir;        // xyz = positive-Z view-space unit dir TOWARD sun/moon, w = sunElevation (sin(elev))
    float4 sunRadiance;       // rgb = un-premultiplied linear stage sun diffuse radiance, w = skyFarDepth
    float4 mirrorRect;        // normalized UV rect (x0, y0, x1, y1) of rear-view mirror
    float4 invViewRow0;       // eye -> world row 0 (w = camWorld.x)
    float4 invViewRow1;       // eye -> world row 1 (w = camWorld.y)
    float4 invViewRow2;       // eye -> world row 2 (w = camWorld.z)
    float4 sunRight;          // xyz = world light right, w = 1 / cascadeSize
    float4 sunUp;             // xyz = world light up, w = maxVolumetricRange
    float4 sunForward;        // xyz = world light forward, w = maxShadowDistance
    float4 sunOrigins[4];     // xyz = cascade origin in world space, w = 1 / cascadeHalfExtent
    float4 sunDepthRanges[4]; // x = zNear, y = 1 / (zFar - zNear), z = splitNear, w = splitFar
    float4 playerOrigin;      // xyz = player shadow origin in world space, w = 1 / playerHalfExtent
    float4 playerDepthRange;  // x = zNear, y = 1 / (zFar - zNear), z = 1 / playerSize, w = enabled
};

bool inShaftMirror(float2 uv)
{
    return mirrorRect.z > mirrorRect.x && all(uv >= mirrorRect.xy) && all(uv <= mirrorRect.zw);
}

static const float shaftRange = 320.0;
static const float shaftSkyDepth = 1e6;

float shaftLinearDepth(float d)
{
    if (d <= 0.0 || d >= 1.0) return shaftSkyDepth;
    float denom = d * clipZW.y - clipZW.x;
    if (abs(denom) <= 1e-7) return shaftSkyDepth;
    return abs((clipZW.z - d * clipZW.w) / denom);
}

float shaftDepth(float d)
{
    float maxRange = sunUp.w > 1.0 ? sunUp.w : shaftRange;
    return min(maxRange, shaftLinearDepth(d));
}
