/*
 * crispier-ffx: the game's UI resource over a presented frame (ffxSwapChainD3D12.c), when the game registers one with
 * REGISTERUIRESOURCE and sets no present callback. One triangle over the frame; the blend is fixed function, set per
 * pipeline as AMD's swapchain composites (FrameInterpolationSwapchainUiComposition*PS): lerp(frame, ui.rgb, ui.a), or
 * frame * (1 - ui.a) + ui.rgb with premultiplied alpha.
 *
 * Built into src/ffxUiCompositeD3D12.h by `make ui-shaders` (dxc; the root signature is embedded in both shaders).
 */
#define ROOT_SIGNATURE "DescriptorTable(SRV(t0), visibility = SHADER_VISIBILITY_PIXEL)"

Texture2D<float4> ui : register(t0);

[RootSignature(ROOT_SIGNATURE)]
float4 vs(uint id : SV_VertexID) : SV_Position
{
   const float2 corner = float2((id << 1) & 2, id & 2);
   return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

/* The scissor keeps the pixels inside the UI resource */
[RootSignature(ROOT_SIGNATURE)]
float4 ps(float4 position : SV_Position) : SV_Target
{
   return ui.Load(int3(position.xy, 0));
}
