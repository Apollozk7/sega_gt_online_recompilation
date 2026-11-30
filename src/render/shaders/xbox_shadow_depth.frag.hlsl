#ifdef XBOX_SHADOW_ALPHA
Texture2D<float4> baseTexture : register(t0, space2);
SamplerState baseSampler : register(s0, space2);
cbuffer AlphaTest : register(b0, space3)
{
    float4 alphaParams; // x = ref, y = compareOp, z = unused, w = unused
};

void main(float4 position : SV_Position, float2 uv : TEXCOORD0)
{
    float a = baseTexture.Sample(baseSampler, uv).a;
    float ref = alphaParams.x;
    switch (int(alphaParams.y))
    {
    case 1: discard;
    case 2: if (a >= ref) discard; break;
    case 3: if (a != ref) discard; break;
    case 4: if (a > ref) discard; break;
    case 5: if (a <= ref) discard; break;
    case 6: if (a == ref) discard; break;
    case 7: if (a < ref) discard; break;
    }
}
#else
void main(float4 position : SV_Position)
{
}
#endif
