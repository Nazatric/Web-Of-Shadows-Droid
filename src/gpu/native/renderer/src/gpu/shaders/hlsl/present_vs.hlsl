struct PresentVsConstants
{
#ifdef __spirv__
    [[vk::offset(0)]]
#endif
    uint Rotation;
};

[[vk::push_constant]] ConstantBuffer<PresentVsConstants> g_PresentVs : register(b4, space4);

void main(in uint vertexId : SV_VertexID, out float4 position : SV_Position, out float2 texCoord : TEXCOORD)
{
    texCoord = float2((vertexId << 1) & 2, vertexId & 2);
    float2 p = texCoord * float2(2.0, -2.0) + float2(-1.0, 1.0);
    if (g_PresentVs.Rotation == 1u)       // VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR
        p = float2(p.y, -p.x);
    else if (g_PresentVs.Rotation == 2u)  // VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR
        p = float2(-p.x, -p.y);
    else if (g_PresentVs.Rotation == 3u)  // VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR
        p = float2(-p.y, p.x);
    position = float4(p, 0.0, 1.0);
}
