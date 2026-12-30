/* ffxFgTestD3D12: FSR 3.1 frame generation in a D3D12 game on vkd3d-proton, end to end. ffxTestD3D12's scene and
 * upscale, presented through amd_fidelityfx_dx12.dll's frame generation swapchain the way an FSR 3.1 DX12 game does:
 *   - the frame generation swapchain for a window (FOR_HWND, or FFX_TEST_WRAP=1: the game's own swapchain wrapped)
 *   - a frame generation context with a present callback (as games that composite their UI do) and a frame generation
 *     callback that hands the dispatch back, prepares on the game's list (V2 and the original description by turns),
 *     and presents through the proxy: the index the game sees advances once per present, while two real presents
 *     happen per generated frame. The callback copies one generated frame out, which must lie half a step between
 *     two frames. FFX_TEST_NO_CALLBACK=1: no present callback; the generated frame is read from the interpolation
 *     texture instead.
 *   - faster motion, where a cross-fade of the two frames shows clear ghosting: the generated frame must beat it
 *   - ResizeBuffers (refused while the game holds a buffer), frames after it, and frames with generation off.
 *
 * Run as a game would, with the D3D12 switch:
 *   KK_D3D12=1 crispy.sh run ffxFgTestD3D12.exe <amd_fidelityfx_dx12.dll>
 * Exit code 0 = PASS. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_upscale.h"
#include "ffx_framegeneration.h"

/* dx12/ffx_api_dx12.h's and dx12/ffx_api_framegeneration_dx12.h's descriptions (the headers want C++-only allocator
 * types alongside Vulkan's) */
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 FFX_API_MAKE_BACKEND_SUB_ID(FFX_API_BACKEND_ID_DX12, 0x02)
struct ffxCreateBackendDX12Desc {
   ffxCreateContextDescHeader header;
   ID3D12Device *device;
};
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12        0x00030001u
#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12 0x00030004u
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12    0x00030006u
#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12 0x00030007u
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12     0x0003000bu
#define FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION ((4u << 22) | (0u << 12) | 0u)
struct ffxCreateContextDescFrameGenerationSwapChainWrapDX12 {
   ffxCreateContextDescHeader header;
   IDXGISwapChain4 **swapchain;
   ID3D12CommandQueue *gameQueue;
};
struct ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 {
   ffxCreateContextDescHeader header;
   IDXGISwapChain4 **swapchain;
   HWND hwnd;
   DXGI_SWAP_CHAIN_DESC1 *desc;
   DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreenDesc;
   IDXGIFactory *dxgiFactory;
   ID3D12CommandQueue *gameQueue;
};
struct ffxQueryDescFrameGenerationSwapChainInterpolationTextureDX12 {
   ffxQueryDescHeader header;
   struct FfxApiResource *pOutTexture;
};
struct ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 {
   ffxDispatchDescHeader header;
};
struct ffxCreateContextDescFrameGenerationSwapChainVersionDX12 {
   ffxCreateContextDescHeader header;
   uint32_t version;
};

enum { renderSize = 256, outputSize = 512, frameCount = 48, fastFrames = 12, maxFrames = 128, bufferCount = 3 };

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

/* What the main thread is doing, for the watchdog (the provider's log goes quiet after a few frames) */
static const char *volatile stage = "starting";
static volatile LONG stageChanges;

static void setStage(const char *what)
{
   stage = what;
   InterlockedIncrement(&stageChanges);
}

static PfnFfxCreateContext createContext;
static PfnFfxDestroyContext destroyContext;
static PfnFfxConfigure configure;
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

/* ---------------------------------------------------------------------------------------------------------- */
/* The game's callbacks: the present callback copies the frame into the swapchain buffer, and keeps one generated
 * frame */

static const UINT64 outputBytes = (UINT64)outputSize * outputSize * 8;
static ID3D12Resource *readback; /* the upscaled frame, then a generated one */
static int captureGenerated;     /* set for the last frames: their generated frames are kept, the latest wins */
static int capturedGenerated, presentCallbacks, generatedCallbacks, frameGenerationCallbacks;
static uint64_t capturedFrameID;

static ffxReturnCode_t presentCallback(ffxCallbackDescFrameGenerationPresent *params, void *context)
{
   ID3D12GraphicsCommandList *list = params->commandList;
   ID3D12Resource *src = params->currentBackBuffer.resource, *dst = params->outputSwapChainBuffer.resource;
   setStage(params->isGeneratedFrame ? "Present: the present callback (generated frame)"
                                     : "Present: the present callback (real frame)");
   presentCallbacks++;
   generatedCallbacks += params->isGeneratedFrame;
   CHECK(params->header.type == FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT);
   CHECK(src && dst && list && params->device);
   /* AMD's states: the output as it will be presented */
   CHECK(params->currentBackBuffer.state == FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
   CHECK(params->outputSwapChainBuffer.state == FFX_API_RESOURCE_STATE_PRESENT);
   if (!src || !dst || !list)
      return FFX_API_RETURN_ERROR_PARAMETER;
   const D3D12_RESOURCE_STATES readable =
      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   transition(list, src, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
   transition(list, dst, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
   if (params->isGeneratedFrame && captureGenerated) {
      copyToBuffer(list, readback, outputBytes, src, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
      capturedGenerated = 1;
      capturedFrameID = params->frameID;
   }
   ID3D12GraphicsCommandList_CopyResource(list, dst, src);
   transition(list, dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
   transition(list, src, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
   setStage(params->isGeneratedFrame ? "Present: after the present callback (generated frame)"
                                     : "Present: after the present callback (real frame; the real presents are next)");
   return FFX_API_RETURN_OK;
}

/* As FSR 3.1 games write it: hand the dispatch back to the provider */
static ffxReturnCode_t frameGenerationCallback(ffxDispatchDescFrameGeneration *params, void *context)
{
   setStage("Present: the frame generation callback");
   frameGenerationCallbacks++;
   CHECK(params->commandList && params->presentColor.resource && params->outputs[0].resource);
   /* A failed generation still presents twice (the real frame repeated): only this tells */
   const ffxReturnCode_t result = dispatchFfx((ffxContext *)context, &params->header);
   CHECK(result == FFX_API_RETURN_OK);
   setStage("Present: after the frame generation callback");
   return result;
}

/* ---------------------------------------------------------------------------------------------------------- */
/* Frames */

static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *allocator;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static HANDLE fenceEvent;
static UINT64 fenceValue;
static ID3D12Resource *color, *motion, *depth, *output, *upload;
static uint16_t *uploadData;
static const UINT64 colorBytes = (UINT64)renderSize * renderSize * 8;
static ffxContext upscale, fg;
static IDXGISwapChain4 *swapchain;
static ID3D12Resource *back[bufferCount];
static ID3D12Resource *interpolationTexture; /* FFX_TEST_NO_CALLBACK: where the generated frame is read */
static BOOL noCallback;
static float velocity[2] = {0.75f, 0.5f}; /* render pixels a frame, from the next frame on */
static float shift[2], step[2] = {0.75f, 0.5f}; /* the frame's scene offset, and how far it moved since the last */
static float shifts[maxFrames][2];                 /* each frame's offset, by frame ID */
static int frames;                                 /* frames rendered, the frame ID */
static UINT expectedIndex;

/* Prints what the main thread is stuck in, every 5 s it stays there */
static DWORD WINAPI watchdog(void *parameter)
{
   LONG seen = -1, stuck = 0;
   for (;;) {
      Sleep(5000);
      const LONG changes = stageChanges;
      stuck = changes == seen ? stuck + 5 : 0;
      seen = changes;
      if (stuck)
         printf("watchdog: frame %d stuck in %s for %ld s\n", frames, stage, (long)stuck);
   }
}

static void waitIdle(void)
{
   setStage("waitIdle (the test's own queue fence, 10 s timeout)");
   CHECK(SUCCEEDED(ID3D12CommandQueue_Signal(queue, fence, ++fenceValue)));
   if (ID3D12Fence_GetCompletedValue(fence) < fenceValue) {
      ID3D12Fence_SetEventOnCompletion(fence, fenceValue, fenceEvent);
      CHECK(WaitForSingleObject(fenceEvent, 10000) == WAIT_OBJECT_0);
   }
}

static void getBuffers(void)
{
   for (UINT i = 0; i < bufferCount; i++) {
      back[i] = NULL;
      CHECK(SUCCEEDED(IDXGISwapChain4_GetBuffer(swapchain, i, &IID_ID3D12Resource, (void **)&back[i])) && back[i]);
   }
}

static void releaseBuffers(void)
{
   for (UINT i = 0; i < bufferCount; i++)
      if (back[i])
         ID3D12Resource_Release(back[i]);
   memset(back, 0, sizeof(back));
}

/* One frame as the game makes it: the scene, the upscale into the back buffer, frame generation's prepare, Present */
static void frame(BOOL generation, BOOL readUpscale, BOOL capture)
{
   const int f = frames;
   if (f < maxFrames)
      shifts[f][0] = shift[0], shifts[f][1] = shift[1];
   waitIdle();
   float jx = 0, jy = 0;
   struct ffxQueryDescUpscaleGetJitterOffset jitterQuery = {{FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET, NULL}, f,
                                                            32, &jx, &jy};
   query(NULL, &jitterQuery.header);
   for (int y = 0; y < renderSize; y++)
      for (int x = 0; x < renderSize; x++) {
         float v = pattern(x + 0.5f - jx - shift[0], y + 0.5f - jy - shift[1]);
         uint16_t *c = uploadData + (y * renderSize + x) * 4;
         c[0] = toHalf(v), c[1] = toHalf(0.5f * v + 0.25f), c[2] = toHalf(1.0f - v), c[3] = toHalf(1.0f);
         uint16_t *m = uploadData + colorBytes / 2 + (y * renderSize + x) * 2;
         m[0] = toHalf(-step[0]), m[1] = toHalf(-step[1]);
      }

   struct ffxConfigureDescFrameGeneration config = {
      .header = {FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION, NULL},
      .swapChain = swapchain,
      .presentCallback = noCallback ? NULL : presentCallback,
      .frameGenerationCallback = frameGenerationCallback,
      .frameGenerationCallbackUserContext = &fg,
      .frameGenerationEnabled = generation,
      .frameID = (uint64_t)f,
   };
   setStage("recording: configure, upscale, prepare");
   CHECK(configure(&fg, &config.header) == FFX_API_RETURN_OK);
   /* The index the game sees: once per Present, however many real presents a frame takes */
   const UINT index = IDXGISwapChain4_GetCurrentBackBufferIndex(swapchain);
   CHECK(index == expectedIndex);

   CHECK(SUCCEEDED(ID3D12CommandAllocator_Reset(allocator)));
   CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Reset(list, allocator, NULL)));
   /* FFX_TEST_NO_CALLBACK: the frame generated at the last present, from the interpolation texture (this list runs
    * after that present's on the queue) */
   if (noCallback && capture && interpolationTexture) {
      transition(list, interpolationTexture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      copyToBuffer(list, readback, outputBytes, interpolationTexture, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
      transition(list, interpolationTexture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      capturedGenerated = 1;
      capturedFrameID = (uint64_t)(f - 1);
   }
   if (f > 0) {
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
      .reset = f == 0,
      .cameraNear = 0.1f,
      .cameraFar = 1000.0f,
      .cameraFovAngleVertical = 1.0472f,
   };
   CHECK(dispatchFfx(&upscale, &dispatch.header) == FFX_API_RETURN_OK);
   /* The upscaled frame into the back buffer (FP16 both: a plain copy) */
   transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
   if (readUpscale)
      copyToBuffer(list, readback, 0, output, DXGI_FORMAT_R16G16B16A16_FLOAT, outputSize, 8);
   transition(list, back[index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
   ID3D12GraphicsCommandList_CopyResource(list, back[index], output);
   transition(list, back[index], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
   transition(list, output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

   /* Frame generation's prepare: V2 and the original description by turns (FSR 3.1.4 runtimes predate V2) */
   const struct FfxApiResource depthResource =
      resource(depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, renderSize, TRUE, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   const struct FfxApiResource motionResource =
      resource(motion, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, renderSize, FALSE, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   if (f % 2 == 0) {
      struct ffxDispatchDescFrameGenerationPrepareV2 prepare = {
         .header = {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2, NULL},
         .frameID = (uint64_t)f,
         .commandList = list,
         .renderSize = {renderSize, renderSize},
         .jitterOffset = {jx, jy},
         .motionVectorScale = {1.0f, 1.0f},
         .frameTimeDelta = 16.7f,
         .cameraNear = 0.1f,
         .cameraFar = 1000.0f,
         .cameraFovAngleVertical = 1.0472f,
         .viewSpaceToMetersFactor = 1.0f,
         .depth = depthResource,
         .motionVectors = motionResource,
      };
      CHECK(dispatchFfx(&fg, &prepare.header) == FFX_API_RETURN_OK);
   } else {
      struct ffxDispatchDescFrameGenerationPrepare prepare = {
         .header = {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE, NULL},
         .frameID = (uint64_t)f,
         .commandList = list,
         .renderSize = {renderSize, renderSize},
         .jitterOffset = {jx, jy},
         .motionVectorScale = {1.0f, 1.0f},
         .frameTimeDelta = 16.7f,
         .cameraNear = 0.1f,
         .cameraFar = 1000.0f,
         .cameraFovAngleVertical = 1.0472f,
         .viewSpaceToMetersFactor = 1.0f,
         .depth = depthResource,
         .motionVectors = motionResource,
      };
      CHECK(dispatchFfx(&fg, &prepare.header) == FFX_API_RETURN_OK);
   }
   CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
   ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
   captureGenerated = capture;
   setStage("Present: before the callbacks (frame slot fence, or the real present without generation)");
   const HRESULT presented = IDXGISwapChain4_Present(swapchain, 1, 0);
   setStage("after Present");
   CHECK(presented == S_OK || presented == DXGI_STATUS_OCCLUDED);
   expectedIndex = (expectedIndex + 1) % bufferCount;
   MSG msg;
   while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
      DispatchMessageA(&msg);
   step[0] = velocity[0], step[1] = velocity[1];
   shift[0] += step[0];
   shift[1] += step[1];
   frames++;
}

static UINT lastPresentCount(void)
{
   UINT count = 0;
   CHECK(SUCCEEDED(IDXGISwapChain4_GetLastPresentCount(swapchain, &count)));
   return count;
}

static void waitForPresents(ffxContext *swapchainContext)
{
   struct ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait = {
      {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12, NULL}};
   setStage("waitForPresents (the swapchain's idle fence)");
   CHECK(dispatchFfx(swapchainContext, &wait.header) == FFX_API_RETURN_OK);
   waitIdle();
}

/* A generated frame (FP16, linear) lies half a step before its frame: closer to the scene there than repeating that
 * frame, or (with enough motion) a cross-fade of it and the frame before, are */
static void scoreGenerated(const uint16_t *pixels, uint64_t frameID, double *generated, double *repeat, double *blend)
{
   const float *now = shifts[frameID < maxFrames ? frameID : 0];
   const float *before = shifts[frameID > 0 && frameID < maxFrames ? frameID - 1 : 0];
   const float scale = (float)renderSize / outputSize;
   double generatedSum = 0, repeatSum = 0, blendSum = 0;
   long compared = 0;
   for (int y = 16; y < outputSize - 16; y++)
      for (int x = 16; x < outputSize - 16; x++) {
         float rx = (x + 0.5f) * scale, ry = (y + 0.5f) * scale;
         float want = pattern(rx - 0.5f * (now[0] + before[0]), ry - 0.5f * (now[1] + before[1]));
         float got = fromHalf(pixels[(y * outputSize + x) * 4]);
         float current = pattern(rx - now[0], ry - now[1]), previous = pattern(rx - before[0], ry - before[1]);
         generatedSum += fabs(got - want);
         repeatSum += fabs(current - want);
         blendSum += fabs(0.5f * (current + previous) - want);
         compared++;
      }
   *generated = generatedSum / compared;
   *repeat = repeatSum / compared;
   *blend = blendSum / compared;
}

int main(int argc, char **argv)
{
   const char *ffxPath = argc > 1 ? argv[1] : "amd_fidelityfx_dx12.dll";
   const BOOL wrap = getenv("FFX_TEST_WRAP") != NULL;
   noCallback = getenv("FFX_TEST_NO_CALLBACK") != NULL;
   setvbuf(stdout, NULL, _IONBF, 0);
   CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
   printf("frame generation swapchain %s, %s\n", wrap ? "wrapping the game's" : "for the window",
          noCallback ? "no present callback" : "with a present callback");

   HMODULE d3d12 = LoadLibraryA("d3d12.dll");
   PFN_D3D12_CREATE_DEVICE createDevice =
      d3d12 ? (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(d3d12, "D3D12CreateDevice") : NULL;
   if (!createDevice || FAILED(createDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device))) {
      printf("FAIL: D3D12CreateDevice (vkd3d-proton through the D3D12 switch?)\n");
      return 1;
   }
   typedef HRESULT(WINAPI * PfnCreateDXGIFactory2)(UINT flags, REFIID riid, void **factory);
   HMODULE dxgi = LoadLibraryA("dxgi.dll");
   PfnCreateDXGIFactory2 createFactory =
      dxgi ? (PfnCreateDXGIFactory2)(void *)GetProcAddress(dxgi, "CreateDXGIFactory2") : NULL;
   IDXGIFactory2 *factory = NULL;
   if (!createFactory || FAILED(createFactory(0, &IID_IDXGIFactory2, (void **)&factory))) {
      printf("FAIL: CreateDXGIFactory2\n");
      return 1;
   }
   D3D12_COMMAND_QUEUE_DESC queueDesc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
   CHECK(SUCCEEDED(ID3D12Device_CreateCommandQueue(device, &queueDesc, &IID_ID3D12CommandQueue, (void **)&queue)));
   CHECK(SUCCEEDED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                       &IID_ID3D12CommandAllocator, (void **)&allocator)));
   CHECK(SUCCEEDED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
                                                  &IID_ID3D12GraphicsCommandList, (void **)&list)));
   CHECK(SUCCEEDED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence)));
   fenceEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
   if (failures) return 1;

   /* The window: a 512x512 client area */
   WNDCLASSA wc = {.lpfnWndProc = DefWindowProcA, .hInstance = GetModuleHandleA(NULL), .lpszClassName = "ffxFgTestD3D12"};
   RegisterClassA(&wc);
   RECT rect = {0, 0, outputSize, outputSize};
   AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
   HWND window = CreateWindowExA(0, "ffxFgTestD3D12", "ffxFgTestD3D12", WS_OVERLAPPEDWINDOW, 0, 0,
                                 rect.right - rect.left, rect.bottom - rect.top, NULL, NULL, wc.hInstance, NULL);
   CHECK(window != NULL);
   if (!window) return 1;
   ShowWindow(window, SW_SHOW);

   D3D12_CLEAR_VALUE depthClear = {DXGI_FORMAT_D32_FLOAT, .DepthStencil = {0.5f, 0}};
   color = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, renderSize, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                   NULL);
   motion = texture(DXGI_FORMAT_R16G16_FLOAT, renderSize, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
   depth = texture(DXGI_FORMAT_R32_TYPELESS, renderSize, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                   D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear);
   output = texture(DXGI_FORMAT_R16G16B16A16_TYPELESS, outputSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL);
   const UINT64 motionBytes = (UINT64)renderSize * renderSize * 4;
   upload = buffer(D3D12_HEAP_TYPE_UPLOAD, colorBytes + motionBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
   readback = buffer(D3D12_HEAP_TYPE_READBACK, 2 * outputBytes, D3D12_RESOURCE_STATE_COPY_DEST);
   if (failures) return 1;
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
   configure = (PfnFfxConfigure)(void *)GetProcAddress(ffx, "ffxConfigure");
   query = (PfnFfxQuery)(void *)GetProcAddress(ffx, "ffxQuery");
   dispatchFfx = (PfnFfxDispatch)(void *)GetProcAddress(ffx, "ffxDispatch");
   CHECK(createContext && destroyContext && configure && query && dispatchFfx);
   if (failures) return 1;

   uint64_t versionCount = 0;
   const char *versionName = NULL;
   struct ffxQueryDescGetVersions versions = {{FFX_API_QUERY_DESC_TYPE_GET_VERSIONS, NULL},
                                              FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, device, &versionCount,
                                              NULL, NULL};
   CHECK(query(NULL, &versions.header) == FFX_API_RETURN_OK && versionCount == 1);
   versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
   versions.versionNames = &versionName;
   versionCount = 1;
   CHECK(query(NULL, &versions.header) == FFX_API_RETURN_OK && versionCount == 1 && versionName);
   if (failures) return 1;

   /* The swapchain: FP16 buffers, so the upscaled frame is copied in as it is (vkd3d blits into the surface's
    * format) */
   DXGI_SWAP_CHAIN_DESC1 swapchainDesc = {outputSize, outputSize, DXGI_FORMAT_R16G16B16A16_FLOAT, FALSE, {1, 0},
                                          DXGI_USAGE_RENDER_TARGET_OUTPUT, bufferCount, DXGI_SCALING_STRETCH,
                                          DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_UNSPECIFIED, 0};
   struct ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version = {
      {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12, NULL},
      FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION};
   ffxContext swapchainContext = NULL;
   if (wrap) {
      IDXGISwapChain1 *own = NULL;
      CHECK(SUCCEEDED(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)queue, window, &swapchainDesc, NULL,
                                                           NULL, &own)) && own);
      if (!own) return 1;
      CHECK(SUCCEEDED(IDXGISwapChain1_QueryInterface(own, &IID_IDXGISwapChain4, (void **)&swapchain)));
      IDXGISwapChain1_Release(own);
      IDXGISwapChain4 *game = swapchain;
      struct ffxCreateContextDescFrameGenerationSwapChainWrapDX12 wrapDesc = {
         {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12, &version.header}, &swapchain, queue};
      CHECK(createContext(&swapchainContext, &wrapDesc.header, NULL) == FFX_API_RETURN_OK && swapchainContext);
      CHECK(swapchain != game);
   } else {
      struct ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 hwndDesc = {
         {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, &version.header}, &swapchain, window,
         &swapchainDesc, NULL, (IDXGIFactory *)factory, queue};
      CHECK(createContext(&swapchainContext, &hwndDesc.header, NULL) == FFX_API_RETURN_OK && swapchainContext);
   }
   CHECK(swapchain != NULL);
   if (!swapchain || !swapchainContext) {
      printf("FAIL: no frame generation swapchain\n");
      return 1;
   }
   IDXGISwapChain3 *swapchain3 = NULL;
   CHECK(SUCCEEDED(IDXGISwapChain4_QueryInterface(swapchain, &IID_IDXGISwapChain3, (void **)&swapchain3)) &&
         (void *)swapchain3 == (void *)swapchain);
   if (swapchain3)
      IDXGISwapChain3_Release(swapchain3);
   CHECK(IDXGISwapChain4_GetCurrentBackBufferIndex(swapchain) == 0);
   getBuffers();
   ID3D12Resource *beyond = NULL;
   CHECK(IDXGISwapChain4_GetBuffer(swapchain, bufferCount, &IID_ID3D12Resource, (void **)&beyond) ==
         DXGI_ERROR_INVALID_CALL);
   if (failures) return 1;

   struct FfxApiResource interpolation = {0};
   struct ffxQueryDescFrameGenerationSwapChainInterpolationTextureDX12 textureQuery = {
      {FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12, NULL}, &interpolation};
   CHECK(query(&swapchainContext, &textureQuery.header) == FFX_API_RETURN_OK && interpolation.resource &&
         interpolation.description.width == outputSize && interpolation.description.height == outputSize);
   interpolationTexture = interpolation.resource;

   /* The upscale and frame generation contexts */
   struct ffxCreateBackendDX12Desc backend = {{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, NULL}, device};
   struct ffxCreateContextDescUpscale upscaleDesc = {
      {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.header},
      FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE, {renderSize, renderSize}, {outputSize, outputSize}, NULL};
   CHECK(createContext(&upscale, &upscaleDesc.header, NULL) == FFX_API_RETURN_OK && upscale);
   struct ffxCreateContextDescFrameGeneration fgDesc = {
      {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &backend.header}, 0, {outputSize, outputSize},
      {renderSize, renderSize}, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT};
   CHECK(createContext(&fg, &fgDesc.header, NULL) == FFX_API_RETURN_OK && fg);
   if (!upscale || !fg) return 1;

   ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, NULL);
   transition(list, depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
   CHECK(SUCCEEDED(ID3D12GraphicsCommandList_Close(list)));
   if (failures) return 1;
   ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);

   /* Frames: generation from the second on, the generated frame kept from the last few */
   for (int f = 0; f < frameCount; f++)
      frame(f > 0, f == frameCount - 1, f >= frameCount - 4);
   const float lastShift[2] = {shifts[frameCount - 1][0], shifts[frameCount - 1][1]}; /* the last frame's */
   waitForPresents(&swapchainContext);
   CHECK(SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(device)));
   UINT shown = lastPresentCount();
   printf("frame generation: %u frames shown for %d presents, %d present callbacks (%d generated), %d frame generation "
          "callbacks\n", shown, frameCount, presentCallbacks, generatedCallbacks, frameGenerationCallbacks);
   CHECK(shown == 2 * frameCount - 1);
   CHECK(frameGenerationCallbacks == frameCount - 1);
   if (noCallback)
      CHECK(presentCallbacks == 0);
   else
      CHECK(presentCallbacks == 2 * frameCount - 1 && generatedCallbacks == frameCount - 1);
   CHECK(capturedGenerated);

   /* Score the moving scene against the exact image and a bilinear upscale */
   const uint16_t *pixels = NULL;
   D3D12_RANGE readRange = {0, (SIZE_T)(2 * outputBytes)};
   CHECK(SUCCEEDED(ID3D12Resource_Map(readback, 0, &readRange, (void **)&pixels)));
   if (!pixels) return 1;
   static float lowRes[renderSize][renderSize];
   for (int y = 0; y < renderSize; y++)
      for (int x = 0; x < renderSize; x++)
         lowRes[y][x] = pattern(x + 0.5f - lastShift[0], y + 0.5f - lastShift[1]);
   double upscaleSum = 0, bilinearSum = 0;
   long compared = 0;
   const float scale = (float)renderSize / outputSize;
   for (int y = 16; y < outputSize - 16; y++)
      for (int x = 16; x < outputSize - 16; x++) {
         float rx = (x + 0.5f) * scale, ry = (y + 0.5f) * scale;
         float want = pattern(rx - lastShift[0], ry - lastShift[1]);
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

   /* The generated frame: at this speed a cross-fade comes closer than the upscale's own error allows, so it only
    * has to beat repeating the frame (the faster motion below holds it to the cross-fade) */
   const uint16_t *generatedPixels = pixels + outputBytes / 2;
   double generatedError, repeatError, blendError;
   scoreGenerated(generatedPixels, capturedFrameID, &generatedError, &repeatError, &blendError);
   /* FFX_TEST_DUMP=<prefix>: the upscaled and generated frames as PPM images, for looking at */
   const char *dump = getenv("FFX_TEST_DUMP");
   if (dump) {
      char path[MAX_PATH];
      for (int image = 0; image < 2; image++) {
         snprintf(path, sizeof(path), "%s%s.ppm", dump, image ? "generated" : "upscaled");
         FILE *out = fopen(path, "wb");
         if (!out)
            continue;
         fprintf(out, "P6 %d %d 255\n", outputSize, outputSize);
         const uint16_t *source = image ? generatedPixels : pixels;
         for (int i = 0; i < outputSize * outputSize; i++)
            for (int c = 0; c < 3; c++) {
               float v = fromHalf(source[i * 4 + c]);
               v = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
               fputc((int)((v < 0 ? 0 : (v > 1 ? 1 : v)) * 255 + 0.5f), out);
            }
         fclose(out);
      }
   }
   ID3D12Resource_Unmap(readback, 0, NULL);
   printf("frame generation through FSR 3.1 (D3D12, %s): generated frame %llu error %.4f, repeating that frame %.4f, "
          "cross-fade %.4f\n", versionName, (unsigned long long)capturedFrameID, generatedError, repeatError,
          blendError);
   CHECK(generatedError > 0 && generatedError < repeatError);

   /* Faster motion (about half the pattern's wavelength a frame): a cross-fade ghosts, and repeating the frame is
    * further off still. The first frame moves as before; the generated frames kept are from well after it. */
   velocity[0] = 1.5f, velocity[1] = 1.0f;
   capturedGenerated = 0;
   for (int f = 0; f < fastFrames; f++)
      frame(TRUE, FALSE, f >= fastFrames - 4);
   waitForPresents(&swapchainContext);
   CHECK(capturedGenerated && capturedFrameID >= (uint64_t)(frames - fastFrames + 2));
   pixels = NULL;
   CHECK(SUCCEEDED(ID3D12Resource_Map(readback, 0, &readRange, (void **)&pixels)));
   if (!pixels) return 1;
   scoreGenerated(pixels + outputBytes / 2, capturedFrameID, &generatedError, &repeatError, &blendError);
   ID3D12Resource_Unmap(readback, 0, NULL);
   printf("faster motion: generated frame %llu error %.4f, repeating that frame %.4f, cross-fade %.4f\n",
          (unsigned long long)capturedFrameID, generatedError, repeatError, blendError);
   CHECK(generatedError > 0 && generatedError < repeatError && generatedError < blendError);

   /* ResizeBuffers: refused while the game holds a buffer, then the buffers are new and the index starts over */
   CHECK(IDXGISwapChain4_ResizeBuffers(swapchain, 0, 0, 0, DXGI_FORMAT_UNKNOWN, 0) == DXGI_ERROR_INVALID_CALL);
   releaseBuffers();
   CHECK(IDXGISwapChain4_ResizeBuffers(swapchain, 0, 0, 0, DXGI_FORMAT_UNKNOWN, 0) == S_OK);
   CHECK(IDXGISwapChain4_GetCurrentBackBufferIndex(swapchain) == 0);
   expectedIndex = 0;
   getBuffers();
   if (failures) return 1;
   UINT before = lastPresentCount();
   const int generatedBefore = generatedCallbacks;
   for (int f = 0; f < 4; f++)
      frame(TRUE, FALSE, FALSE);
   waitForPresents(&swapchainContext);
   UINT after = lastPresentCount();
   printf("after ResizeBuffers: %u frames shown for 4 presents\n", after - before);
   CHECK(after - before == 8);
   if (!noCallback)
      CHECK(generatedCallbacks - generatedBefore == 4);

   /* Generation off: one real present per frame */
   before = after;
   const int generatedOff = generatedCallbacks, frameGenerationOff = frameGenerationCallbacks;
   for (int f = 0; f < 2; f++)
      frame(FALSE, FALSE, FALSE);
   waitForPresents(&swapchainContext);
   after = lastPresentCount();
   printf("generation off: %u frames shown for 2 presents\n", after - before);
   CHECK(after - before == 2);
   CHECK(generatedCallbacks == generatedOff && frameGenerationCallbacks == frameGenerationOff);
   CHECK(SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(device)));

   /* The contexts, then the game's swapchain reference: the proxy goes with it */
   releaseBuffers();
   CHECK(destroyContext(&fg, NULL) == FFX_API_RETURN_OK);
   CHECK(destroyContext(&swapchainContext, NULL) == FFX_API_RETURN_OK);
   CHECK(IDXGISwapChain4_Release(swapchain) == 0);
   CHECK(destroyContext(&upscale, NULL) == FFX_API_RETURN_OK);
   IDXGIFactory2_Release(factory);
   DestroyWindow(window);
   printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
