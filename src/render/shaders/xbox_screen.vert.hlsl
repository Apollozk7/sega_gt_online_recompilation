cbuffer Quad : register(b0, space1)
{
    float4 positions[4];
    float4 texcoords[4];
    float4 secondary[4];
    float4 target; // width, height, inverse texture width and height
    float4 scaleBias;
};

struct Output
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
#ifdef XBOX_REPLAY_DEPTH
    float4 colorUV : TEXCOORD1;
#else
    float3 specular : TEXCOORD1;
#endif
};

Output main(uint vertex : SV_VertexID)
{
    const uint corners[6] = {0, 1, 3, 0, 3, 2};
    uint i = corners[vertex];
    float2 screen = positions[i].xy * scaleBias.xy + scaleBias.zw;
    Output o;
    o.position = float4(screen / target.xy * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = texcoords[i].xy * target.zw;
#ifdef XBOX_REPLAY_DEPTH
    o.colorUV = secondary[i];
#else
    o.specular = secondary[i].rgb;
#endif
    return o;
}
