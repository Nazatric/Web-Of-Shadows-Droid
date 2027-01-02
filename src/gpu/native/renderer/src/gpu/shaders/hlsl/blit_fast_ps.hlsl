#include "copy_common.hlsli"

Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
SamplerState      g_SamplerDescriptorHeap[]   : register(s0, space3);

// Fast single-tap blit for plain bilinear present and small HDR resolve clamps.
// Keeps register count minimal by excluding BoxDownsample, Lanczos, CatmullRom, and FXAA.
float4 main(in float4 position : SV_Position, in float2 texCoord : TEXCOORD) : SV_Target
{
    Texture2D<float4> tex = g_Texture2DDescriptorHeap[g_PushConstants.ResourceDescriptorIndex];
    float2 uv = lerp(g_PushConstants.SourceRect.xy, g_PushConstants.SourceRect.zw, texCoord);
    float4 s = tex.SampleLevel(g_SamplerDescriptorHeap[0u], uv, 0);
    float3 rgb = s.rgb * g_PushConstants.Param0;
    float a = g_PushConstants.Param1 > 0.5 ? 1.0 : s.a;
    if (g_PushConstants.Param1 > 1.5)
    {
        Texture2D<float4> lut = g_Texture2DDescriptorHeap[g_PushConstants.ResourceDescriptorIndex2];
        float3 u = saturate(rgb) * (1023.0 / 1024.0) + (0.5 / 1024.0);
        rgb = float3(lut.SampleLevel(g_SamplerDescriptorHeap[0u], float2(u.r, 0.5), 0).r,
                     lut.SampleLevel(g_SamplerDescriptorHeap[0u], float2(u.g, 0.5), 0).g,
                     lut.SampleLevel(g_SamplerDescriptorHeap[0u], float2(u.b, 0.5), 0).b);
    }
    if (g_PushConstants.Extra.z > 0.5)
    {
        rgb = select(or(isnan(rgb), isinf(rgb)), float3(0.0, 0.0, 0.0), clamp(rgb, 0.0, 31.875));
        a = (isnan(a) || isinf(a)) ? 0.0 : saturate(a);
    }
    return float4(rgb, a);
}
