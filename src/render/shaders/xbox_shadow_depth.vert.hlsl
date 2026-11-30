cbuffer ShadowTransform : register(b0, space1)
{
    float4 rows[4];
};

struct Input
{
    float3 position : TEXCOORD0;
#ifdef XBOX_SHADOW_ALPHA
    float2 uv : TEXCOORD1;
#endif
};

struct Output
{
    float4 position : SV_Position;
#ifdef XBOX_SHADOW_ALPHA
    float2 uv : TEXCOORD0;
#endif
};

Output main(Input input)
{
    Output o;
    float4 p = float4(input.position, 1.0);
    o.position = float4(dot(p, rows[0]), dot(p, rows[1]), dot(p, rows[2]), dot(p, rows[3]));
#ifdef XBOX_SHADOW_ALPHA
    o.uv = input.uv;
#endif
    return o;
}
