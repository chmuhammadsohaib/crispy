/* ngxD3D12Test: DLSS in a D3D12 game on vkd3d-proton, end to end. ngxUpscaleTest's scene and scoring, driven through
 * the D3D12 entry points (D3D12_Init_Ext, CreateFeature and EvaluateFeature on an ID3D12GraphicsCommandList,
 * resources set with SetD3d12Resource) on a vkd3d-proton device. First it checks the interop the runtime relies on
 * (common/kk_vkd3d.h): the Vulkan handles, a typeless depth resource's VkFormat, the image layout and a Vulkan
 * command buffer behind an open list.
 *
 * The scene is computed on the CPU (tests/driver/mfxUpscaleScene.comp's conventions) and copied into the textures, so no
 * shaders are needed. Run as a game would, with the D3D12 switch and frame generation on:
 *   KK_D3D12=1 KK_NGX_FG=1 crispy.sh run ngxD3D12Test.exe <nvngx.dll>
 * Frame generation runs with Forza Horizon 6's DLSS-G layout: the upscaled frame as the HUD-less color, a backbuffer
 * that is that frame with a HUD bar over it, and OutputInterpolated/OutputReal as two images that swap every frame.
 * OutputReal must come out as this frame's backbuffer (a real frame), never the previous generated frame.
 * Exit code 0 = PASS. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
typedef struct ID3D11Resource ID3D11Resource;
#include "nvsdk_ngx_defs.h"
#include "kk_vkd3d.h"

enum { renderSize = 256, outputSize = 512, frameCount = 48 };

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

/* ---------------------------------------------------------------------------------------------------------- */
/* The NGX runtime, used the way MSVC-compiled game code does */

typedef struct { void **vtable; } Params;
enum { slotSetPtr = 0, slotSetD3D12 = 1, slotSetInt = 3, slotSetUInt = 4, slotSetFloat = 6, slotGetPtr = 8,
       slotGetInt = 11, slotGetUInt = 12 };
static void setD3D12(Params *p, const char *k, ID3D12Resource *v) { ((void (*)(Params *, const char *, ID3D12Resource *))p->vtable[slotSetD3D12])(p, k, v); }
static void setInt(Params *p, const char *k, int v) { ((void (*)(Params *, const char *, int))p->vtable[slotSetInt])(p, k, v); }
static void setUInt(Params *p, const char *k, unsigned v) { ((void (*)(Params *, const char *, unsigned))p->vtable[slotSetUInt])(p, k, v); }
static void setFloat(Params *p, const char *k, float v) { ((void (*)(Params *, const char *, float))p->vtable[slotSetFloat])(p, k, v); }
static int getInt(Params *p, const char *k, int *v) { return ((NVSDK_NGX_Result (*)(Params *, const char *, int *))p->vtable[slotGetInt])(p, k, v); }
static int getUInt(Params *p, const char *k, unsigned *v) { return ((NVSDK_NGX_Result (*)(Params *, const char *, unsigned *))p->vtable[slotGetUInt])(p, k, v); }
static int getPtr(Params *p, const char *k, void **v) { return ((NVSDK_NGX_Result (*)(Params *, const char *, void **))p->vtable[slotGetPtr])(p, k, v); }

typedef NVSDK_NGX_Result (*InitExtFn)(unsigned long long, const wchar_t *, ID3D12Device *, int, const void *);
typedef NVSDK_NGX_Result (*GetParamsFn)(Params **);
typedef NVSDK_NGX_Result (*CreateFeatureFn)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, Params *, NVSDK_NGX_Handle **);
typedef NVSDK_NGX_Result (*EvaluateFeatureFn)(ID3D12GraphicsCommandList *, NVSDK_NGX_Handle *, Params *, void *);
typedef NVSDK_NGX_Result (*ReleaseFeatureFn)(NVSDK_NGX_Handle *);
typedef NVSDK_NGX_Result (*Shutdown1Fn)(ID3D12Device *);
typedef NVSDK_NGX_Result (*DestroyParamsFn)(Params *);

/* ---------------------------------------------------------------------------------------------------------- */
/* The scene (tests/driver/mfxUpscaleScene.comp) */

static float pattern(float x, float y)
{
   float waves = 0.5f + 0.3f * sinf(6.2831853f * 0.31f * x) * cosf(6.2831853f * 0.27f * y);
   float disc = hypotf(x - 128.0f, y - 128.0f) < 60.0f ? 0.2f : 0.0f;
   float v = waves + disc;
   return v < 0 ? 0 : (v > 1 ? 1 : v);
}

static float halton(int index, int base)
{
   float f = 1, r = 0;
   while (index > 0) { f /= base; r += f * (index % base); index /= base; }
   return r;
}

static uint16_t toHalf(float value)
{
   union { float f; uint32_t u; } bits = {value};
   uint32_t sign = (bits.u >> 16) & 0x8000, exponent = (bits.u >> 23) & 0xff, mantissa = bits.u & 0x7fffff;
   if (exponent == 0xff)
      return (uint16_t)(sign | 0x7c00 | (mantissa ? 0x200 : 0));
   int e = (int)exponent - 127 + 15;
   if (e >= 31)
      return (uint16_t)(sign | 0x7c00);
   if (e <= 0) {
      if (e < -10)
         return (uint16_t)sign;
      mantissa |= 0x800000;
      uint32_t shift = (uint32_t)(14 - e);
      uint32_t half = mantissa >> shift;
      if ((mantissa >> (shift - 1)) & 1)
         half++;
      return (uint16_t)(sign | half);
   }
   uint32_t half = sign | ((uint32_t)e << 10) | (mantissa >> 13);
   if (mantissa & 0x1000)
      half++;
   return (uint16_t)half;
}

static float fromHalf(uint16_t half)
{
   uint32_t sign = (uint32_t)(half & 0x8000) << 16, exponent = (half >> 10) & 0x1f, mantissa = half & 0x3ff;
   union { uint32_t u; float f; } bits;
   if (exponent == 0) {
      float v = ldexpf((float)mantissa, -24);
      return sign ? -v : v;
   }
   if (exponent == 31)
      bits.u = sign | 0x7f800000 | (mantissa << 13);
   else
      bits.u = sign | ((exponent - 15 + 127) << 23) | (mantissa << 13);
   return bits.f;
}

/* ---------------------------------------------------------------------------------------------------------- */
/* D3D12 */

static ID3D12Device *device;

static ID3D12Resource *texture(DXGI_FORMAT format, UINT size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                               const D3D12_CLEAR_VALUE *clear)
{
   D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
   D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, format, {1, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
   ID3D12Resource *resource = NULL;
   CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear,
                                                        &IID_ID3D12Resource, (void **)&resource)));
   return resource;
}

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state)
{
   D3D12_HEAP_PROPERTIES heap = {type};
   D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
   ID3D12Resource *resource = NULL;
   CHECK(SUCCEEDED(ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
                                                        &IID_ID3D12Resource, (void **)&resource)));
   return resource;
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES before,
                       D3D12_RESOURCE_STATES after)
{
   D3D12_RESOURCE_BARRIER barrier = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE};
   barrier.Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before,
                                                            after};
   ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &barrier);
}

/* Buffer <-> texture copies with a tightly packed footprint (all row pitches here are multiples of 256) */
static void copyToTexture(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, ID3D12Resource *src, UINT64 offset,
                          DXGI_FORMAT format, UINT size, UINT texelSize)
{
   D3D12_TEXTURE_COPY_LOCATION to = {dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
   D3D12_TEXTURE_COPY_LOCATION from = {src, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                       .PlacedFootprint = {offset, {format, size, size, 1, size * texelSize}}};
   ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
}

static void copyToBuffer(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, UINT64 offset, ID3D12Resource *src,
                         DXGI_FORMAT format, UINT size, UINT texelSize)
{
   D3D12_TEXTURE_COPY_LOCATION to = {dst, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                     .PlacedFootprint = {offset, {format, size, size, 1, size * texelSize}}};
   D3D12_TEXTURE_COPY_LOCATION from = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
   ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
}

int main(int argc, char **argv)
{
   const char *ngxPath = argc > 1 ? argv[1] : "nvngx.dll";
   const float velocity[2] = {0.75f, 0.5f};
   setvbuf(stdout, NULL, _IONBF, 0);

   HMODULE d3d12 = LoadLibraryA("d3d12.dll");
   PFN_D3D12_CREATE_DEVICE createDevice =
      d3d12 ? (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(d3d12, "D3D12CreateDevice") : NULL;
   if (!createDevice || FAILED(createDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device))) {
      printf("FAIL: D3D12CreateDevice (vkd3d-proton through the D3D12 switch?)\n");
      return 1;
   }
   D3D12_COMMAND_QUEUE_DESC queueDesc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
   ID3D12CommandQueue *queue = NULL;
   ID3D12CommandAllocator *allocator = NULL;
   ID3D12GraphicsCommandList *list = NULL;
   ID3D12Fence *fence = NULL;
   CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &queueDesc, &IID_ID3D12CommandQueue, (void **)&queue)));
   CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                       &IID_ID3D12CommandAllocator, (void **)&allocator)));
   CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
                                                  &IID_ID3D12GraphicsCommandList, (void **)&list)));
   CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence)));
   HANDLE fenceEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
   if (failures) return 1;
   UINT64 fenceValue = 0;

   /* Resources: depth is typeless, as games make it to sample it; the output is typeless too */
   D3D12_CLEAR_VALUE depthClear = {DXGI_FORMAT_D32_FLOAT, .DepthStencil = {0.5f, 0}};
   ID3D12Resource *color = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, renderSize, D3D12_RESOURCE_FLAG_NONE,
                                   D3D12_RESOURCE_STATE_COPY_DEST, NULL);
   ID3D12Resource *motion = texture(DXGI_FORMAT_R16G16_FLOAT, renderSize, D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_COPY_DEST, NULL);
   ID3D12Resource *depth = texture(DXGI_FORMAT_R32_TYPELESS, renderSize, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                   D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear);
   ID3D12Resource *output = texture(DXGI_FORMAT_R16G16B16A16_TYPELESS, outputSize,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    NULL);
   /* DLSS-G's two outputs, swapping roles every frame, and the backbuffer (the HUD-less frame with a HUD bar) */
   ID3D12Resource *outputs[2];
   for (int i = 0; i < 2; i++)
      outputs[i] = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL);
   ID3D12Resource *backbuffer = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, D3D12_RESOURCE_FLAG_NONE,
                                        D3D12_RESOURCE_STATE_COPY_DEST, NULL);
   enum { hudWidth = 64, hudHeight = 16, hudX = 32, hudY = outputSize - 48 };
   const UINT64 colorBytes = (UINT64)renderSize * renderSize * 8, motionBytes = (UINT64)renderSize * renderSize * 4;
   const UINT64 hudBytes = (UINT64)hudWidth * hudHeight * 8;
   const UINT64 outputBytes = (UINT64)outputSize * outputSize * 8;
   ID3D12Resource *upload = buffer(D3D12_HEAP_TYPE_UPLOAD, colorBytes + motionBytes + hudBytes,
                                   D3D12_RESOURCE_STATE_GENERIC_READ);
   ID3D12Resource *readback = buffer(D3D12_HEAP_TYPE_READBACK, outputBytes * 4, D3D12_RESOURCE_STATE_COPY_DEST);
   if (failures) return 1;
   uint16_t *uploadData = NULL;
   CHECK(SUCCEEDED(ID3D12Resource_Map(upload, 0, NULL, (void **)&uploadData)));
   if (!uploadData) return 1;
   for (UINT64 i = 0; i < hudBytes / 2; i++)
      uploadData[(colorBytes + motionBytes) / 2 + i] = toHalf(1.0f);

   D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
   ID3D12DescriptorHeap *dsvHeap = NULL;
   CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &dsvHeapDesc, &IID_ID3D12DescriptorHeap,
                                                     (void **)&dsvHeap)));
   D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
   D3D12_CPU_DESCRIPTOR_HANDLE dsv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(dsvHeap);
   ID3D12Device_CreateDepthStencilView(device, depth, &dsvDesc, dsv);

   /* The interop crispier-ngx relies on */
   KkVkd3d kkv;
   CHECK(kkv_open(device, &kkv));
   KkVkd3dImage info;
   CHECK(kkv_image(&kkv, depth, &info) && info.format == VK_FORMAT_D32_SFLOAT && info.width == renderSize);
   CHECK(kkv_view_aspect(kkv_view_format(&info)) == VK_IMAGE_ASPECT_DEPTH_BIT);
   CHECK(kkv_image(&kkv, output, &info) && info.format == VK_FORMAT_R16G16B16A16_SFLOAT && info.width == outputSize);
   CHECK(!kkv_image(&kkv, upload, &info));
   VkImageLayout layout = kkv_layout(&kkv, depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
   printf("interop: VkDevice %p, depth layout for shader reads %d\n", (void *)kkv.vkDevice, (int)layout);
   CHECK(layout != VK_IMAGE_LAYOUT_UNDEFINED);
   CHECK(kkv_begin(&kkv, list) != VK_NULL_HANDLE);
   kkv_end(&kkv, list);
   kkv_close(&kkv);

   /* NGX */
   HMODULE ngx = LoadLibraryA(ngxPath);
   CHECK(ngx != NULL);
   if (!ngx) return 1;
#define NGX(type, name) type name = (type)(void *)GetProcAddress(ngx, #name); CHECK(name != NULL);
   NGX(InitExtFn, NVSDK_NGX_D3D12_Init_Ext)
   NGX(GetParamsFn, NVSDK_NGX_D3D12_GetCapabilityParameters)
   NGX(GetParamsFn, NVSDK_NGX_D3D12_AllocateParameters)
   NGX(CreateFeatureFn, NVSDK_NGX_D3D12_CreateFeature)
   NGX(EvaluateFeatureFn, NVSDK_NGX_D3D12_EvaluateFeature)
   NGX(ReleaseFeatureFn, NVSDK_NGX_D3D12_ReleaseFeature)
   NGX(Shutdown1Fn, NVSDK_NGX_D3D12_Shutdown1)
   NGX(DestroyParamsFn, NVSDK_NGX_D3D12_DestroyParameters)
   if (failures) return 1;

   CHECK(NVSDK_NGX_D3D12_Init_Ext(0x6039927, L"C:\\temp", device, 0x14, NULL) == NVSDK_NGX_Result_Success);
   Params *caps = NULL;
   CHECK(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps) == NVSDK_NGX_Result_Success && caps);
   int available = 0;
   CHECK(getInt(caps, NVSDK_NGX_Parameter_SuperSampling_Available, &available) == NVSDK_NGX_Result_Success && available == 1);
   void *callback = NULL;
   CHECK(getPtr(caps, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback) == NVSDK_NGX_Result_Success && callback);
   if (failures) return 1;
   setUInt(caps, NVSDK_NGX_Parameter_Width, outputSize);
   setUInt(caps, NVSDK_NGX_Parameter_Height, outputSize);
   setInt(caps, NVSDK_NGX_Parameter_PerfQualityValue, NVSDK_NGX_PerfQuality_Value_MaxPerf);
   ((NVSDK_NGX_Result (*)(Params *))callback)(caps);
   unsigned renderWidth = 0, renderHeight = 0;
   getUInt(caps, NVSDK_NGX_Parameter_OutWidth, &renderWidth);
   getUInt(caps, NVSDK_NGX_Parameter_OutHeight, &renderHeight);
   CHECK(renderWidth == renderSize && renderHeight == renderSize);

   /* CreateFeature inside a command list, as games do */
   Params *params = NULL, *fgParams = NULL;
   CHECK(NVSDK_NGX_D3D12_AllocateParameters(&params) == NVSDK_NGX_Result_Success && params);
   CHECK(NVSDK_NGX_D3D12_AllocateParameters(&fgParams) == NVSDK_NGX_Result_Success && fgParams);
   if (failures) return 1;
   setUInt(params, NVSDK_NGX_Parameter_Width, renderSize);
   setUInt(params, NVSDK_NGX_Parameter_Height, renderSize);
   setUInt(params, NVSDK_NGX_Parameter_OutWidth, outputSize);
   setUInt(params, NVSDK_NGX_Parameter_OutHeight, outputSize);
   setInt(params, NVSDK_NGX_Parameter_PerfQualityValue, NVSDK_NGX_PerfQuality_Value_MaxPerf);
   setInt(params, "DLSS.Feature.Create.Flags", NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes);
   setUInt(fgParams, "DLSSG.Width", outputSize);
   setUInt(fgParams, "DLSSG.Height", outputSize);
   NVSDK_NGX_Handle *feature = NULL, *fgFeature = NULL;
   CHECK(NVSDK_NGX_D3D12_CreateFeature(list, NVSDK_NGX_Feature_SuperSampling, params, &feature) == NVSDK_NGX_Result_Success && feature);
   CHECK(NVSDK_NGX_D3D12_CreateFeature(list, NVSDK_NGX_Feature_FrameGeneration, fgParams, &fgFeature) ==
         NVSDK_NGX_Result_Success && fgFeature);
   ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, NULL);
   transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
   CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
   if (failures) return 1;
   ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);

   float shift[2] = {0, 0};
   for (int frame = 0; frame < frameCount; frame++) {
      /* Wait for the previous frame before rewriting the upload buffer and resetting the allocator */
      CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, fence, ++fenceValue)));
      if (ID3D12Fence_GetCompletedValue(fence) < fenceValue) {
         ID3D12Fence_SetEventOnCompletion(fence, fenceValue, fenceEvent);
         WaitForSingleObject(fenceEvent, INFINITE);
      }
      const float jitter[2] = {halton(frame + 1, 2) - 0.5f, halton(frame + 1, 3) - 0.5f};
      const float unitsPerPixel = 256.0f / renderSize;
      for (int y = 0; y < renderSize; y++)
         for (int x = 0; x < renderSize; x++) {
            float v = pattern((x + 0.5f - jitter[0]) * unitsPerPixel - shift[0],
                              (y + 0.5f - jitter[1]) * unitsPerPixel - shift[1]);
            uint16_t *c = uploadData + (y * renderSize + x) * 4;
            c[0] = toHalf(v), c[1] = toHalf(0.5f * v + 0.25f), c[2] = toHalf(1.0f - v), c[3] = toHalf(1.0f);
            uint16_t *m = uploadData + colorBytes / 2 + (y * renderSize + x) * 2;
            m[0] = toHalf(-velocity[0] / unitsPerPixel), m[1] = toHalf(-velocity[1] / unitsPerPixel);
         }

      CHECK(SUCCEEDED(ID3D12CommandAllocator_Reset(allocator)));
      CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, allocator, NULL)));
      if (frame > 0) {
         transition(list, color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
         transition(list, motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      }
      copyToTexture(list, color, upload, 0, DXGI_FORMAT_R16G16B16A16_FLOAT, renderSize, 8);
      copyToTexture(list, motion, upload, colorBytes, DXGI_FORMAT_R16G16_FLOAT, renderSize, 4);
      transition(list, color, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      transition(list, motion, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

      setD3D12(params, "Color", color);
      setD3D12(params, "Output", output);
      setD3D12(params, "Depth", depth);
      setD3D12(params, "MotionVectors", motion);
      setFloat(params, "Jitter.Offset.X", jitter[0]);
      setFloat(params, "Jitter.Offset.Y", jitter[1]);
      setFloat(params, "MV.Scale.X", 1.0f);
      setFloat(params, "MV.Scale.Y", 1.0f);
      setInt(params, "Reset", frame == 0);
      setUInt(params, "DLSS.Render.Subrect.Dimensions.Width", renderSize);
      setUInt(params, "DLSS.Render.Subrect.Dimensions.Height", renderSize);
      CHECK(NVSDK_NGX_D3D12_EvaluateFeature(list, feature, params, NULL) == NVSDK_NGX_Result_Success);

      /* DLSS-G reads the upscaled frame (the HUD-less color) and the backbuffer: the upscaled frame with a HUD bar */
      D3D12_RESOURCE_BARRIER uav = {D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = {output}};
      ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &uav);
      transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      if (frame > 0)
         transition(list, backbuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
      ID3D12GraphicsCommandList_CopyResource(list, backbuffer, output);
      {
         D3D12_TEXTURE_COPY_LOCATION to = {backbuffer, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
         D3D12_TEXTURE_COPY_LOCATION from = {upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                             .PlacedFootprint = {colorBytes + motionBytes,
                                                                 {DXGI_FORMAT_R16G16B16A16_FLOAT, hudWidth, hudHeight, 1,
                                                                  hudWidth * 8}}};
         ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, hudX, hudY, 0, &from, NULL);
      }
      transition(list, backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      transition(list, output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      ID3D12Resource *generated = outputs[frame & 1], *real = outputs[(frame + 1) & 1];
      setD3D12(fgParams, "DLSSG.HUDLess", output);
      setD3D12(fgParams, "DLSSG.Backbuffer", backbuffer);
      setD3D12(fgParams, "DLSSG.Depth", depth);
      setD3D12(fgParams, "DLSSG.MVecs", motion);
      setD3D12(fgParams, "DLSSG.OutputInterpolated", generated);
      setD3D12(fgParams, "DLSSG.OutputReal", real);
      setFloat(fgParams, "DLSSG.MvecScaleX", 1.0f); /* the scene stores pixels */
      setFloat(fgParams, "DLSSG.MvecScaleY", 1.0f); /* the scene stores pixels */
      setFloat(fgParams, "DLSSG.JitterOffsetX", jitter[0]);
      setFloat(fgParams, "DLSSG.JitterOffsetY", jitter[1]);
      setFloat(fgParams, "DLSSG.CameraNear", 0.1f);
      setFloat(fgParams, "DLSSG.CameraFar", 1000.0f);
      setFloat(fgParams, "DLSSG.CameraFOV", 1.0472f);
      setFloat(fgParams, "DLSSG.CameraAspectRatio", 1.0f);
      setInt(fgParams, "DLSSG.Reset", frame == 0);
      CHECK(NVSDK_NGX_D3D12_EvaluateFeature(list, fgFeature, fgParams, NULL) == NVSDK_NGX_Result_Success);

      if (frame == frameCount - 1) {
         transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
         transition(list, generated, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
         transition(list, real, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
         transition(list, backbuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
         copyToBuffer(list, readback, 0, output, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
         copyToBuffer(list, readback, outputBytes, generated, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
         copyToBuffer(list, readback, outputBytes * 2, real, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
         copyToBuffer(list, readback, outputBytes * 3, backbuffer, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
      }
      CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
      ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
      if (frame < frameCount - 1) {
         shift[0] += velocity[0];
         shift[1] += velocity[1];
      }
   }
   CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, fence, ++fenceValue)));
   ID3D12Fence_SetEventOnCompletion(fence, fenceValue, fenceEvent);
   CHECK(WaitForSingleObject(fenceEvent, 10000) == WAIT_OBJECT_0);
   CHECK(SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(device)));

   /* Score the moving scene against the exact image and a bilinear upscale */
   const uint16_t *pixels = NULL;
   D3D12_RANGE readRange = {0, (SIZE_T)outputBytes * 4};
   CHECK(SUCCEEDED(ID3D12Resource_Map(readback, 0, &readRange, (void **)&pixels)));
   if (!pixels) return 1;
   static float lowRes[renderSize][renderSize];
   for (int y = 0; y < renderSize; y++)
      for (int x = 0; x < renderSize; x++)
         lowRes[y][x] = pattern(x + 0.5f - shift[0], y + 0.5f - shift[1]);
   double upscaleSum = 0, bilinearSum = 0;
   long compared = 0;
   const float scale = (float)renderSize / outputSize;
   for (int y = 16; y < outputSize - 16; y++)
      for (int x = 16; x < outputSize - 16; x++) {
         float rx = (x + 0.5f) * scale, ry = (y + 0.5f) * scale;
         float want = pattern(rx - shift[0], ry - shift[1]);
         float got = fromHalf(pixels[(y * outputSize + x) * 4]);
         float fx = rx - 0.5f, fy = ry - 0.5f;
         int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
         float tx = fx - x0, ty = fy - y0;
         float bil = (lowRes[y0][x0] * (1 - tx) + lowRes[y0][x0 + 1] * tx) * (1 - ty) +
                     (lowRes[y0 + 1][x0] * (1 - tx) + lowRes[y0 + 1][x0 + 1] * tx) * ty;
         upscaleSum += fabs(got - want);
         bilinearSum += fabs(bil - want);
         compared++;
      }
   double upscaleError = upscaleSum / compared, bilinearError = bilinearSum / compared;
   printf("moving scene through nvngx.dll (D3D12): upscale error %.4f, bilinear %.4f\n", upscaleError, bilinearError);
   CHECK(upscaleError > 0 && upscaleError < bilinearError);

   /* The generated frame lies half a step back: closer to the scene there than the current frame is */
   const uint16_t *genPixels = pixels + outputSize * outputSize * 4;
   double generatedSum = 0, repeatSum = 0;
   compared = 0;
   for (int y = 16; y < outputSize - 16; y++)
      for (int x = 16; x < outputSize - 16; x++) {
         float rx = (x + 0.5f) * scale, ry = (y + 0.5f) * scale;
         float want = pattern(rx - (shift[0] - velocity[0] * 0.5f), ry - (shift[1] - velocity[1] * 0.5f));
         generatedSum += fabs(fromHalf(genPixels[(y * outputSize + x) * 4]) - want);
         repeatSum += fabs(fromHalf(pixels[(y * outputSize + x) * 4]) - want);
         compared++;
      }
   double generatedError = generatedSum / compared, repeatError = repeatSum / compared;
   printf("frame generation through nvngx.dll (D3D12): generated frame error %.4f, repeating the current frame %.4f\n",
          generatedError, repeatError);
   CHECK(generatedError > 0 && generatedError < repeatError);

   /* The real frame DLSS-G presents after the generated one: this frame's backbuffer, HUD bar included, not what the
    * image held before (the previous frame's generated frame, half a frame back: a visible shake) */
   const uint16_t *realPixels = pixels + outputSize * outputSize * 8, *backPixels = pixels + outputSize * outputSize * 12;
   long realDiffer = 0, realVsGenerated = 0;
   for (int i = 0; i < outputSize * outputSize * 4; i++) {
      realDiffer += realPixels[i] != backPixels[i];
      realVsGenerated += realPixels[i] != genPixels[i];
   }
   const float hud = fromHalf(realPixels[((hudY + 8) * outputSize + hudX + 32) * 4]);
   printf("real frame (OutputReal): %ld of %d values differ from the backbuffer, HUD bar %.3f (1 expected)\n",
          realDiffer, outputSize * outputSize * 4, hud);
   CHECK(realDiffer == 0);
   CHECK(hud == 1.0f);
   CHECK(realVsGenerated > 0);

   CHECK(NVSDK_NGX_D3D12_ReleaseFeature(fgFeature) == NVSDK_NGX_Result_Success);
   CHECK(NVSDK_NGX_D3D12_ReleaseFeature(feature) == NVSDK_NGX_Result_Success);
   NVSDK_NGX_D3D12_DestroyParameters(fgParams);
   NVSDK_NGX_D3D12_DestroyParameters(params);
   NVSDK_NGX_D3D12_DestroyParameters(caps);
   CHECK(NVSDK_NGX_D3D12_Shutdown1(device) == NVSDK_NGX_Result_Success);
   printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
