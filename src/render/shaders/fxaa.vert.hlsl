struct Output
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

Output main(uint vertex : SV_VertexID)
{
    Output output;
    output.uv = float2((vertex << 1) & 2, vertex & 2);
    output.position = float4(output.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return output;
}
