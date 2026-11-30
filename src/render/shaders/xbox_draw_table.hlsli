#ifndef XBOX_DRAW_TABLE_HLSLI
#define XBOX_DRAW_TABLE_HLSLI

struct DrawTableEntry
{
    float4 sizeScale;
    float4 bias; // xy = bias, zw = rasterOrigin.xy
    float4 composite[4];
    float4 viewportOffset;
    float4 fixedTransform;
    float4 model[4];
    float4 inverseModel[4];
    float4 texmat0[4];
    float4 texmat1[3]; // rows 0, 1, 3
    float4 fog;
    float4 currentColor;
    float4 currentSecondary;
    float4 currentUV;
    float4 currentTap;
    uint4 arrayEnabled;
    float4 uvTransform;
    uint4 lightingOptions;
    float4 material;
    float4 sceneAmbient;
    float4 eyePosition;
    float4 specularPower;
    float4 pbr;
    float4 alphaTest;
    float4 dotFactor;
    float4 fogColor;
    uint4 drawMeta; // x = slot0|(slot1<<4), y = lightOffset, z = cullOp, w = mode|(repeatColor<<8)|(hdr<<9)
    float4 prevUVRow0;
    float4 prevUVRow1;
    float4 prevWRow;
    float4 motionJitter; // xy = jitterNDC, z = continuousPosition, w = motionLayer
};

#endif
