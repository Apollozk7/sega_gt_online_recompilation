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

// SDL3 D3D12 creates storage buffer SRVs with D3D12_BUFFER_SRV_FLAG_RAW (StructureByteStride = 0),
// so HLSL must read them via ByteAddressBuffer instead of StructuredBuffer<T>.
DrawTableEntry loadDrawTable(ByteAddressBuffer buf, uint idx)
{
    uint b = idx * 704u;
    DrawTableEntry e;
    e.sizeScale = asfloat(buf.Load4(b + 0u));
    e.bias = asfloat(buf.Load4(b + 16u));
    e.composite[0] = asfloat(buf.Load4(b + 32u));
    e.composite[1] = asfloat(buf.Load4(b + 48u));
    e.composite[2] = asfloat(buf.Load4(b + 64u));
    e.composite[3] = asfloat(buf.Load4(b + 80u));
    e.viewportOffset = asfloat(buf.Load4(b + 96u));
    e.fixedTransform = asfloat(buf.Load4(b + 112u));
    e.model[0] = asfloat(buf.Load4(b + 128u));
    e.model[1] = asfloat(buf.Load4(b + 144u));
    e.model[2] = asfloat(buf.Load4(b + 160u));
    e.model[3] = asfloat(buf.Load4(b + 176u));
    e.inverseModel[0] = asfloat(buf.Load4(b + 192u));
    e.inverseModel[1] = asfloat(buf.Load4(b + 208u));
    e.inverseModel[2] = asfloat(buf.Load4(b + 224u));
    e.inverseModel[3] = asfloat(buf.Load4(b + 240u));
    e.texmat0[0] = asfloat(buf.Load4(b + 256u));
    e.texmat0[1] = asfloat(buf.Load4(b + 272u));
    e.texmat0[2] = asfloat(buf.Load4(b + 288u));
    e.texmat0[3] = asfloat(buf.Load4(b + 304u));
    e.texmat1[0] = asfloat(buf.Load4(b + 320u));
    e.texmat1[1] = asfloat(buf.Load4(b + 336u));
    e.texmat1[2] = asfloat(buf.Load4(b + 352u));
    e.fog = asfloat(buf.Load4(b + 368u));
    e.currentColor = asfloat(buf.Load4(b + 384u));
    e.currentSecondary = asfloat(buf.Load4(b + 400u));
    e.currentUV = asfloat(buf.Load4(b + 416u));
    e.currentTap = asfloat(buf.Load4(b + 432u));
    e.arrayEnabled = buf.Load4(b + 448u);
    e.uvTransform = asfloat(buf.Load4(b + 464u));
    e.lightingOptions = buf.Load4(b + 480u);
    e.material = asfloat(buf.Load4(b + 496u));
    e.sceneAmbient = asfloat(buf.Load4(b + 512u));
    e.eyePosition = asfloat(buf.Load4(b + 528u));
    e.specularPower = asfloat(buf.Load4(b + 544u));
    e.pbr = asfloat(buf.Load4(b + 560u));
    e.alphaTest = asfloat(buf.Load4(b + 576u));
    e.dotFactor = asfloat(buf.Load4(b + 592u));
    e.fogColor = asfloat(buf.Load4(b + 608u));
    e.drawMeta = buf.Load4(b + 624u);
    e.prevUVRow0 = asfloat(buf.Load4(b + 640u));
    e.prevUVRow1 = asfloat(buf.Load4(b + 656u));
    e.prevWRow = asfloat(buf.Load4(b + 672u));
    e.motionJitter = asfloat(buf.Load4(b + 688u));
    return e;
}

uint loadDrawTableCullOp(ByteAddressBuffer buf, uint idx)
{
    return buf.Load(idx * 704u + 632u);
}

DrawTableEntry loadDrawTableFragBase(ByteAddressBuffer buf, uint idx)
{
    uint b = idx * 704u;
    DrawTableEntry e = (DrawTableEntry)0;
    e.alphaTest = asfloat(buf.Load4(b + 576u));
    e.dotFactor = asfloat(buf.Load4(b + 592u));
    e.fogColor = asfloat(buf.Load4(b + 608u));
    e.drawMeta = buf.Load4(b + 624u);
    return e;
}

DrawTableEntry loadDrawTableFragLit(ByteAddressBuffer buf, uint idx)
{
    uint b = idx * 704u;
    DrawTableEntry e = (DrawTableEntry)0;
    e.lightingOptions = buf.Load4(b + 480u);
    e.material = asfloat(buf.Load4(b + 496u));
    e.sceneAmbient = asfloat(buf.Load4(b + 512u));
    e.eyePosition = asfloat(buf.Load4(b + 528u));
    e.specularPower = asfloat(buf.Load4(b + 544u));
    e.pbr = asfloat(buf.Load4(b + 560u));
    e.alphaTest = asfloat(buf.Load4(b + 576u));
    e.dotFactor = asfloat(buf.Load4(b + 592u));
    e.fogColor = asfloat(buf.Load4(b + 608u));
    e.drawMeta = buf.Load4(b + 624u);
    if ((e.drawMeta.w & 15u) == 3u && (e.lightingOptions.x & 32u) != 0u)
    {
        e.texmat1[0] = asfloat(buf.Load4(b + 320u));
        e.texmat1[1] = asfloat(buf.Load4(b + 336u));
        e.texmat1[2] = asfloat(buf.Load4(b + 352u));
    }
    if ((e.lightingOptions.x & 8u) != 0u && (e.lightingOptions.x & 32u) == 0u)
    {
        e.model[0] = asfloat(buf.Load4(b + 128u));
        e.model[1] = asfloat(buf.Load4(b + 144u));
        e.model[2] = asfloat(buf.Load4(b + 160u));
        e.model[3] = asfloat(buf.Load4(b + 176u));
        e.inverseModel[0] = asfloat(buf.Load4(b + 192u));
        e.inverseModel[1] = asfloat(buf.Load4(b + 208u));
        e.inverseModel[2] = asfloat(buf.Load4(b + 224u));
        e.inverseModel[3] = asfloat(buf.Load4(b + 240u));
    }
    return e;
}

DrawTableEntry loadDrawTableReflFragExtra(ByteAddressBuffer buf, uint idx)
{
    uint b = idx * 704u;
    DrawTableEntry e = (DrawTableEntry)0;
    e.sizeScale = asfloat(buf.Load4(b + 0u));
    e.bias = asfloat(buf.Load4(b + 16u));
    e.composite[0] = asfloat(buf.Load4(b + 32u));
    e.composite[1] = asfloat(buf.Load4(b + 48u));
    e.composite[2] = asfloat(buf.Load4(b + 64u));
    e.model[1] = asfloat(buf.Load4(b + 144u));
    e.model[2] = asfloat(buf.Load4(b + 160u));
    e.model[3] = asfloat(buf.Load4(b + 176u));
    e.arrayEnabled = buf.Load4(b + 448u);
    return e;
}

DrawTableEntry loadDrawTableReflVertExtra(ByteAddressBuffer buf, uint idx)
{
    uint b = idx * 704u;
    DrawTableEntry e = (DrawTableEntry)0;
    e.sizeScale = asfloat(buf.Load4(b + 0u));
    e.bias = asfloat(buf.Load4(b + 16u));
    e.composite[0] = asfloat(buf.Load4(b + 32u));
    e.composite[1] = asfloat(buf.Load4(b + 48u));
    e.composite[2] = asfloat(buf.Load4(b + 64u));
    e.composite[3] = asfloat(buf.Load4(b + 80u));
    e.viewportOffset = asfloat(buf.Load4(b + 96u));
    e.fixedTransform = asfloat(buf.Load4(b + 112u));
    e.model[0] = asfloat(buf.Load4(b + 128u));
    e.arrayEnabled = buf.Load4(b + 448u);
    return e;
}

#endif
