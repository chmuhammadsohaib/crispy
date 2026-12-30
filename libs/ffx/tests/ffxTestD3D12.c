/* ffxTestD3D12: FSR 3.1 upscaling in a D3D12 game on vkd3d-proton, end to end. ffxTest's scene and scoring through
 * amd_fidelityfx_dx12.dll's ffx-api (the DX12 backend description, ID3D12Resources, an ID3D12GraphicsCommandList) on
 * a vkd3d-proton device. Frame generation is offered: its version is reported and a context made on the DX12 backend
 * (ffxFgTestD3D12 runs it). With KK_FFX_D3D12_FG=0 it isn't: its versions must come back empty and a context must be
 * refused, so games fall back to upscaling alone.
 *
 * The scene is computed on the CPU (tests/driver/mfxUpscaleScene.comp's conventions) and copied into the textures. Run as a
 * game would, with the D3D12 switch:
 *   KK_D3D12=1 crispy.sh run ffxTestD3D12.exe <amd_fidelityfx_dx12.dll>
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
#include <stdlib.h>
#include <string.h>
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_upscale.h"
#include "ffx_framegeneration.h"

/* dx12/ffx_api_dx12.h's backend description (the header wants C++-only allocator types alongside Vulkan's) */
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 FFX_API_MAKE_BACKEND_SUB_ID(FFX_API_BACKEND_ID_DX12, 0x02)
struct ffxCreateBackendDX12Desc {
   ffxCreateContextDescHeader header;
   ID3D12Device *device;
};

enum { renderSize = 256, outputSize = 512, frameCount = 48 };

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static PfnFfxCreateContext createContext;
static PfnFfxDestroyContext destroyContext;
static PfnFfxQuery query;
static PfnFfxDispatch dispatchFfx;

/* ---------------------------------------------------------------------------------------------------------- */
/* The scene (tests/driver/mfxUpscaleScene.comp) */

static float pattern(float x, float y)
{
   float waves = 0.5f + 0.3f * sinf(6.2831853f * 0.31f * x) * cosf(6.2831853f * 0.27f * y);
   float disc = hypotf(x - 128.0f, y - 128.0f) < 60.0f ? 0.2f : 0.0f;
   float v = waves + disc;
   return v < 0 ? 0 : (v > 1 ? 1 : v);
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

static struct FfxApiResource resource(ID3D12Resource *texture, uint32_t format, UINT size, BOOL depth, uint32_t state)
{
   struct FfxApiResource r = {0};
   r.resource = texture;
   r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
   r.description.format = format;
   r.description.width = size;
   r.description.height = size;
   r.description.depth = 1;
   r.description.mipCount = 1;
   r.description.usage = depth ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : FFX_API_RESOURCE_USAGE_UAV;
   r.state = state;
   return r;
}

int main(int argc, char **argv)
{
   const char *ffxPath = argc > 1 ? argv[1] : "amd_fidelityfx_dx12.dll";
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
   const UINT64 colorBytes = (UINT64)renderSize * renderSize * 8, motionBytes = (UINT64)renderSize * renderSize * 4;
   const UINT64 outputBytes = (UINT64)outputSize * outputSize * 8;
   ID3D12Resource *upload = buffer(D3D12_HEAP_TYPE_UPLOAD, colorBytes + motionBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
   ID3D12Resource *readback = buffer(D3D12_HEAP_TYPE_READBACK, outputBytes, D3D12_RESOURCE_STATE_COPY_DEST);
   if (failures) return 1;
   uint16_t *uploadData = NULL;
   CHECK(SUCCEEDED(ID3D12Resource_Map(upload, 0, NULL, (void **)&uploadData)));
   D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
   ID3D12DescriptorHeap *dsvHeap = NULL;
   CHECK(SUCCEEDED(ID3D12Device_CreateDescriptorHeap(device, &dsvHeapDesc, &IID_ID3D12DescriptorHeap,
                                                     (void **)&dsvHeap)));
   if (failures) return 1;
   D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2D};
   D3D12_CPU_DESCRIPTOR_HANDLE dsv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(dsvHeap);
   ID3D12Device_CreateDepthStencilView(device, depth, &dsvDesc, dsv);

   /* The provider */
   HMODULE ffx = LoadLibraryA(ffxPath);
   CHECK(ffx != NULL);
   if (!ffx) return 1;
   createContext = (PfnFfxCreateContext)(void *)GetProcAddress(ffx, "ffxCreateContext");
   destroyContext = (PfnFfxDestroyContext)(void *)GetProcAddress(ffx, "ffxDestroyContext");
   query = (PfnFfxQuery)(void *)GetProcAddress(ffx, "ffxQuery");
   dispatchFfx = (PfnFfxDispatch)(void *)GetProcAddress(ffx, "ffxDispatch");
   CHECK(createContext && destroyContext && query && dispatchFfx);
   if (failures) return 1;

   uint64_t versionCount = 0;
   struct ffxQueryDescGetVersions versions = {{FFX_API_QUERY_DESC_TYPE_GET_VERSIONS, NULL},
                                              FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, device, &versionCount, NULL,
                                              NULL};
   CHECK(query(NULL, &versions.header) == FFX_API_RETURN_OK && versionCount == 1);
   /* The provider's reading of KK_FFX_D3D12_FG: on unless set to something other than 1 or y */
   const char *fgSwitch = getenv("KK_FFX_D3D12_FG");
   const BOOL fgOffered = !fgSwitch || fgSwitch[0] == '1' || fgSwitch[0] == 'y' || fgSwitch[0] == 'Y';
   versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
   versionCount = 0;
   CHECK(query(NULL, &versions.header) == FFX_API_RETURN_OK && versionCount == (fgOffered ? 1 : 0));
   int32_t phaseCount = 0;
   struct ffxQueryDescUpscaleGetJitterPhaseCount phaseQuery = {
      {FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT, NULL}, renderSize, outputSize, &phaseCount};
   CHECK(query(NULL, &phaseQuery.header) == FFX_API_RETURN_OK && phaseCount == 32);
   float jx = 0, jy = 0;
   struct ffxQueryDescUpscaleGetJitterOffset jitterQuery = {{FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET, NULL}, 0,
                                                            phaseCount, &jx, &jy};

   struct ffxCreateBackendDX12Desc backend = {{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, NULL}, device};
   struct ffxCreateContextDescUpscale upscaleDesc = {
      {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.header},
      FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE, {renderSize, renderSize}, {outputSize, outputSize}, NULL};
   ffxContext upscale = NULL;
   CHECK(createContext(&upscale, &upscaleDesc.header, NULL) == FFX_API_RETURN_OK && upscale);
   if (!upscale) return 1;
   struct ffxCreateContextDescFrameGeneration fgDesc = {{FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION,
                                                         &backend.header}};
   ffxContext fg = NULL;
   if (fgOffered) {
      CHECK(createContext(&fg, &fgDesc.header, NULL) == FFX_API_RETURN_OK && fg);
      if (fg)
         CHECK(destroyContext(&fg, NULL) == FFX_API_RETURN_OK);
   } else {
      CHECK(createContext(&fg, &fgDesc.header, NULL) != FFX_API_RETURN_OK && !fg);
   }

   ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, NULL);
   transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
   CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
   if (failures) return 1;
   ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);

   float shift[2] = {0, 0};
   for (int frame = 0; frame < frameCount; frame++) {
      CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, fence, ++fenceValue)));
      if (ID3D12Fence_GetCompletedValue(fence) < fenceValue) {
         ID3D12Fence_SetEventOnCompletion(fence, fenceValue, fenceEvent);
         WaitForSingleObject(fenceEvent, INFINITE);
      }
      jitterQuery.index = frame;
      query(NULL, &jitterQuery.header);
      for (int y = 0; y < renderSize; y++)
         for (int x = 0; x < renderSize; x++) {
            float v = pattern(x + 0.5f - jx - shift[0], y + 0.5f - jy - shift[1]);
            uint16_t *c = uploadData + (y * renderSize + x) * 4;
            c[0] = toHalf(v), c[1] = toHalf(0.5f * v + 0.25f), c[2] = toHalf(1.0f - v), c[3] = toHalf(1.0f);
            uint16_t *m = uploadData + colorBytes / 2 + (y * renderSize + x) * 2;
            m[0] = toHalf(-velocity[0]), m[1] = toHalf(-velocity[1]);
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

      struct ffxDispatchDescUpscale dispatch = {
         .header = {FFX_API_DISPATCH_DESC_TYPE_UPSCALE, NULL},
         .commandList = list,
         .color = resource(color, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, renderSize, FALSE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
         .depth = resource(depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, renderSize, TRUE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
         .motionVectors = resource(motion, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, renderSize, FALSE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
         .output = resource(output, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, outputSize, FALSE, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS),
         .jitterOffset = {jx, jy},
         .motionVectorScale = {1.0f, 1.0f},
         .renderSize = {renderSize, renderSize},
         .upscaleSize = {outputSize, outputSize},
         .frameTimeDelta = 16.7f,
         .preExposure = 1.0f,
         .reset = frame == 0,
         .cameraNear = 0.1f,
         .cameraFar = 1000.0f,
         .cameraFovAngleVertical = 1.0472f,
      };
      CHECK(dispatchFfx(&upscale, &dispatch.header) == FFX_API_RETURN_OK);
      if (frame == frameCount - 1) {
         transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
         copyToBuffer(list, readback, 0, output, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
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

   const uint16_t *pixels = NULL;
   D3D12_RANGE readRange = {0, (SIZE_T)outputBytes};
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
   printf("moving scene through FSR 3.1 (D3D12): upscale error %.4f, bilinear %.4f\n", upscaleError, bilinearError);
   CHECK(upscaleError > 0 && upscaleError < bilinearError);
   CHECK(destroyContext(&upscale, NULL) == FFX_API_RETURN_OK);
   printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
