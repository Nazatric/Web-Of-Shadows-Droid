struct VS_IN
{
    float2 position : POSITION;
    float2 texCoord : TEXCOORD0;
    float4 color    : COLOR0;
};

struct VS_OUT
{
    float4 position : SV_Position;
    float4 color    : COLOR0;
    float2 texCoord : TEXCOORD0;
};

#ifdef __spirv__
struct OrthoData
{
    float2 row0;
    float2 row1;
    float2 translate;
};
[[vk::push_constant]] ConstantBuffer<OrthoData> g_Ortho : register(b0, space2);
#define kRow0      g_Ortho.row0
#define kRow1      g_Ortho.row1
#define kTranslate g_Ortho.translate
#else
cbuffer Ortho : register(b0, space2)
{
    float2 kRow0;
    float2 kRow1;
    float2 kTranslate;
};
#endif

VS_OUT main(VS_IN input)
{
    VS_OUT output;
    output.position = float4(dot(kRow0, input.position) + kTranslate.x,
                             dot(kRow1, input.position) + kTranslate.y, 0.0, 1.0);
    output.color = input.color;
    output.texCoord = input.texCoord;
    return output;
}
