/*
 * crispier-ffx frame generation: FSR 3.1's frame generation and its Vulkan swapchain replacement, through Crispier's
 * MetalFX frame interpolator (KK_MFX_FUNCTION_INTERPOLATE).
 *
 * The game renders into replacement images (what our vkGetSwapchainImagesKHR hands out). Each prepare dispatch copies
 * the frame's depth and motion vectors on the game's command buffer and queues the frame's camera values. Each present
 * then takes two images of the real swapchain: the frame generated between the previous frame and this one goes into
 * the first, this frame into the second, and both are presented in that order. The game's frame generation and present
 * callbacks are called when it sets them, as AMD's swapchain does. Without frame generation (disabled, or no prepare
 * for the frame) a present is a copy into one real image.
 *
 * The real swapchain is FIFO (KK_FFX_KEEP_PRESENT_MODE=1 keeps the game's mode). Presents go through a presenter
 * thread on the queue the game gives for presenting, which shows the generated frame at once and the real one half a
 * frame interval later, so frames reach the display evenly spaced instead of in pairs (KK_FFX_PACING=0: both at once,
 * on the game's queue).
 *
 * The D3D12 build (KKFFX_DX12, amd_fidelityfx_dx12.dll) shares the frame generation context: prepare copies depth and
 * motion into ID3D12Resources on the game's command list, and the interpolation is recorded into the Vulkan command
 * buffer behind an ID3D12GraphicsCommandList. Its swapchain is a proxy IDXGISwapChain4 in ffxSwapChainD3D12.c; the
 * Vulkan swapchain replacement below isn't built there.
 */

#include "kkffx.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#define SWAPCHAIN_MAGIC 0x4353464Bu /* "KFSC" */
#ifdef KKFFX_DX12
/* A prepare retires up to two copies, freed 2 * prepareSlots prepares later: the graveyard holds all of them */
enum { maxImages = 8, frameSlots = 3, prepareSlots = 4, graveyardSize = 2 * (2 * prepareSlots + 1) };
#else
enum { maxImages = 8, frameSlots = 3, prepareSlots = 4, graveyardSize = 16 };
#endif

typedef struct FrameGeneration FrameGeneration;

/* One prepare dispatch: the frame's copies of depth and motion, and its camera */
typedef struct Prepared {
   uint64_t frameID;
#ifdef KKFFX_DX12
   ID3D12Resource *depth, *motion;
   struct FfxApiResource depthCopy, motionCopy; /* the copies, with the game's descriptions */
#else
   VkImage depth, motion;
   VkDeviceMemory depthMemory, motionMemory;
   VkFormat depthFormat, motionFormat;
   uint32_t depthWidth, depthHeight, motionWidth, motionHeight;
#endif
   struct FfxApiDimensions2D renderSize;
   struct FfxApiFloatCoords2D jitter, motionVectorScale;
   float frameTimeDelta, cameraNear, cameraFar, cameraFov;
   BOOL reset;
} Prepared;

struct FrameGeneration {
   ContextHeader header;
   uint32_t createFlags;
   struct FfxApiDimensions2D displaySize, maxRenderSize;
   uint32_t backBufferFormat;
   /* ffxConfigureDescFrameGeneration */
   BOOL enabled, onlyPresentGenerated;
#ifdef KKFFX_DX12
   SwapChainD3D12 *swapchain; /* cleared under fgLock before the swapchain goes away */
#else
   struct Swapchain *swapchain;
#endif
   FfxApiPresentCallbackFunc presentCallback;
   void *presentCallbackContext;
   FfxApiFrameGenerationDispatchFunc frameGenerationCallback;
   void *frameGenerationCallbackContext;
   uint64_t configuredFrameID;
   /* The frame without its UI, when the game gives one (DOOM: The Dark Ages does): interpolated instead of the
    * presented frame, which goes to MetalFX as a UI texture composited over it, so MetalFX takes the UI out of the
    * interpolation and lays it over the generated frame (the HUD and reticle otherwise move with the scene) */
   struct FfxApiResource hudless;
   /* Prepared frames waiting for their present, oldest first */
   Prepared slots[prepareSlots];
   unsigned slotNext;  /* next slot to fill */
   unsigned queued;    /* prepared, not yet presented */
   uint64_t prepares;
#ifdef KKFFX_DX12
   struct {
      ID3D12Resource *resource;
      uint64_t retiredAt; /* prepares count */
   } graveyard[graveyardSize];
   FrameGeneration *nextLive; /* liveFrameGenerations */
#else
   struct {
      VkImage image;
      VkDeviceMemory memory;
      uint64_t retiredAt; /* prepares count */
   } graveyard[graveyardSize];
#endif
   LONG interpolations;
};

#ifndef KKFFX_DX12

typedef struct Swapchain {
   ContextHeader header;
   uint32_t magic; /* SWAPCHAIN_MAGIC, also checked through the VkSwapchainKHR handle */
   VkDevice device;
   VkSwapchainKHR real;
   VkFormat format;
   VkExtent2D extent;
   const VkAllocationCallbacks *allocator;
   VkQueueInfoFFXAPI gameQueue, presentQueue;
   uint32_t realCount;
   VkImage realImages[16];
   /* What the game renders into */
   uint32_t count;
   VkImage images[maxImages];
   VkDeviceMemory memories[maxImages];
   struct {
      unsigned slot;
      uint64_t serial;
   } imageUse[maxImages];
   uint32_t nextAcquire;
   /* The generated frame */
   VkImage generated;
   VkDeviceMemory generatedMemory;
   VkCommandPool pool; /* of the game queue's family: the frame command buffers are submitted there */
   struct {
      VkCommandBuffer cmd;
      VkFence fence;
      VkSemaphore acquired[2], done[2];
      uint64_t serial;
   } frames[frameSlots];
   uint64_t presents;    /* present calls */
   uint64_t presentedFrames; /* frames shown, real and generated */
   uint64_t lastGenerated; /* the present that last generated a frame */
   VkResult status;      /* VK_SUBOPTIMAL_KHR or an error from the real swapchain, reported to the game */
   struct FfxApiResource ui;
   uint32_t uiFlags;
   FrameGeneration *frameGeneration;
   CRITICAL_SECTION lock;
   /* Frame pacing: the presenter thread does every acquire and present on the real swapchain, in order. The game
    * thread acquiring there itself deadlocked: Metal has three drawables, so the second acquire of a frame waits for
    * a present the presenter thread had yet to make. */
   CRITICAL_SECTION realLock; /* acquires and presents on the real swapchain without the presenter thread */
   SRWLOCK pacerLock;
   CONDITION_VARIABLE pacerChanged;
   HANDLE pacer;
   VkQueue pacedQueue;
   BOOL stopPacer;
   struct {
      BOOL acquire;   /* an acquire, signalling wait, instead of a present */
      uint32_t index;
      VkSemaphore wait;
      LONGLONG due; /* QueryPerformanceCounter ticks */
      unsigned slot;
      uint64_t serial; /* the frame slot's serial, set on its last present */
   } jobs[8];
   unsigned jobHead, jobCount;
   const char *volatile pacerDoing; /* what the presenter thread is blocked in, for KK_FFX_TIMING */
   uint64_t acquiresQueued, acquiresDone; /* acquires done by the presenter thread, and their result */
   uint32_t acquiredIndex;
   VkResult acquiredStatus;
   uint64_t slotIssued[frameSlots]; /* the last serial whose presents were all issued, per slot */
   LONGLONG lastPresentCall, frequency;
   double interval; /* ticks between the game's presents, smoothed */
   double gapSum;   /* generated to real present, for the log */
   LONG gaps;
} Swapchain;
#endif

static CRITICAL_SECTION fgLock;
static INIT_ONCE fgLockOnce = INIT_ONCE_STATIC_INIT;
#ifdef KKFFX_DX12
static FrameGeneration *liveFrameGenerations; /* under fgLock: where a swapchain going away is forgotten */
#else
static Swapchain *lastSwapchain;
#endif
static LONG nextId = 1000;

static BOOL CALLBACK initFgLock(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
   InitializeCriticalSection(&fgLock);
   return TRUE;
}

static void lockFg(void)
{
   InitOnceExecuteOnce(&fgLockOnce, initFgLock, NULL, NULL);
   EnterCriticalSection(&fgLock);
}

static void unlockFg(void)
{
   LeaveCriticalSection(&fgLock);
}

#ifndef KKFFX_DX12
static Swapchain *fromHandle(VkSwapchainKHR handle)
{
   Swapchain *swapchain = (Swapchain *)(uintptr_t)handle;
   return swapchain && swapchain->magic == SWAPCHAIN_MAGIC ? swapchain : NULL;
}

static VkSwapchainKHR toHandle(Swapchain *swapchain)
{
   return (VkSwapchainKHR)(uintptr_t)swapchain;
}

static VkImageAspectFlags aspectOf(VkFormat format)
{
   if (format == VK_FORMAT_D32_SFLOAT_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT ||
       format == VK_FORMAT_D16_UNORM_S8_UINT)
      return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   return isDepthFormat(format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}
#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* Interpolation */

#ifdef KKFFX_DX12
/* A prepared copy is an ID3D12Resource with the game's description: a view of it like of the game's own */
static uint64_t preparedHandle(const struct FfxApiResource *copy)
{
   return resourceHandle(copy, FALSE);
}
#else
static uint64_t imageHandle(VkImage image, VkFormat format, uint32_t width, uint32_t height, BOOL storage)
{
   struct FfxApiResource resource = resourceFromImage(image, format, width, height, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   /* resourceFromImage marks depth formats, so vkFormatFor gives the depth format back */
   return resourceHandle(&resource, storage);
}
#endif

/* The prepared frame a present uses, or NULL; called with fgLock held */
static Prepared *oldestPrepared(FrameGeneration *fg)
{
   if (!fg->queued)
      return NULL;
   return &fg->slots[(fg->slotNext + prepareSlots - fg->queued) % prepareSlots];
}

/* ffxDispatchDescFrameGeneration: one generated frame into outputs[0], between the previous presentColor and this */
#ifndef KKFFX_DX12
static VkResult acquireNextImage(VkDevice device, VkSwapchainKHR handle, uint64_t timeout, VkSemaphore semaphore,
                                 VkFence fence, uint32_t *index);
static VkResult queuePresent(VkQueue queue, const VkPresentInfoKHR *presentInfo);
#endif

static ffxReturnCode_t interpolate(FrameGeneration *fg, const struct ffxDispatchDescFrameGeneration *dispatch)
{
   if (!dispatch->commandList || !dispatch->presentColor.resource || !dispatch->outputs[0].resource)
      return FFX_API_RETURN_ERROR_PARAMETER;
   if (!ensureFunction(KK_MFX_FUNCTION_INTERPOLATE, &vk.interpolateFunction))
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   lockFg();
   Prepared *prepared = oldestPrepared(fg);
   if (!prepared || !prepared->depth || !prepared->motion) {
      unlockFg();
      return FFX_API_RETURN_ERROR_PARAMETER;
   }
   const BOOL displayMotion = (fg->createFlags & FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) != 0;
   uint32_t width = dispatch->presentColor.description.width, height = dispatch->presentColor.description.height;
   uint32_t x = 0, y = 0;
   if (dispatch->generationRect.width > 0 && dispatch->generationRect.height > 0) {
      x = (uint32_t)dispatch->generationRect.left;
      y = (uint32_t)dispatch->generationRect.top;
      width = (uint32_t)dispatch->generationRect.width;
      height = (uint32_t)dispatch->generationRect.height;
   }
   uint32_t inputWidth = displayMotion ? width : prepared->renderSize.width;
   uint32_t inputHeight = displayMotion ? height : prepared->renderSize.height;
#ifdef KKFFX_DX12
   const uint32_t motionWidth = prepared->motionCopy.description.width;
   const uint32_t motionHeight = prepared->motionCopy.description.height;
   const uint32_t depthWidth = prepared->depthCopy.description.width;
   const uint32_t depthHeight = prepared->depthCopy.description.height;
   if (!inputWidth || !inputHeight) {
      inputWidth = motionWidth;
      inputHeight = motionHeight;
   }
#else
   if (!inputWidth || !inputHeight) {
      inputWidth = prepared->motionWidth;
      inputHeight = prepared->motionHeight;
   }
#endif
   /* DOOM: The Dark Ages gives the display size as the render size, with a motion scale to match, while its depth and
    * motion are at render size: MetalFX gets the textures' size, and the scale follows it */
   float mvScaleX = prepared->motionVectorScale.x, mvScaleY = prepared->motionVectorScale.y;
#ifdef KKFFX_DX12
   const uint32_t textureWidth = MIN(motionWidth, depthWidth);
   const uint32_t textureHeight = MIN(motionHeight, depthHeight);
#else
   const uint32_t textureWidth = MIN(prepared->motionWidth, prepared->depthWidth);
   const uint32_t textureHeight = MIN(prepared->motionHeight, prepared->depthHeight);
#endif
   if (inputWidth > textureWidth || inputHeight > textureHeight) {
      mvScaleX *= (float)textureWidth / (float)inputWidth;
      mvScaleY *= (float)textureHeight / (float)inputHeight;
      inputWidth = textureWidth;
      inputHeight = textureHeight;
   }
   float cameraFar = prepared->cameraFar;
   if (!isfinite(cameraFar) || cameraFar > 1.0e6f)
      cameraFar = 1.0e6f;
   /* The HUD-less frame, when it's the presented frame's size (KK_FFX_HUDLESS=0: interpolate the presented frame) */
   const BOOL hudless = fg->hudless.resource && fg->hudless.description.width == dispatch->presentColor.description.width &&
                        fg->hudless.description.height == dispatch->presentColor.description.height &&
                        envFlag("KK_FFX_HUDLESS", TRUE);
   struct kk_mfx_interpolate_params block = {
      .magic = KK_MFX_INTERPOLATE_MAGIC,
      .version = KK_MFX_INTERPOLATE_VERSION,
      .color = resourceHandle(hudless ? &fg->hudless : &dispatch->presentColor, FALSE),
      .ui = hudless ? resourceHandle(&dispatch->presentColor, FALSE) : 0,
#ifdef KKFFX_DX12
      .depth = preparedHandle(&prepared->depthCopy),
      .motion = preparedHandle(&prepared->motionCopy),
#else
      .depth = imageHandle(prepared->depth, prepared->depthFormat, prepared->depthWidth, prepared->depthHeight, FALSE),
      .motion = imageHandle(prepared->motion, prepared->motionFormat, prepared->motionWidth, prepared->motionHeight,
                            FALSE),
#endif
      .output = resourceHandle(&dispatch->outputs[0], TRUE),
      .width = width,
      .height = height,
      .color_x = x,
      .color_y = y,
      .output_x = x,
      .output_y = y,
      .input_width = inputWidth,
      .input_height = inputHeight,
      .mv_scale_x = mvScaleX,
      .mv_scale_y = mvScaleY,
      .jitter_x = prepared->jitter.x * envFloat("KK_FFX_JITTER_X", 1.0f),
      .jitter_y = prepared->jitter.y * envFloat("KK_FFX_JITTER_Y", 1.0f),
      .delta_time = prepared->frameTimeDelta > 0.0f && prepared->frameTimeDelta < 250.0f
                       ? prepared->frameTimeDelta / 1000.0f
                       : 0.0f,
      .near_plane = prepared->cameraNear,
      .far_plane = cameraFar,
      .fov = prepared->cameraFov,
      .aspect_ratio = (float)width / (float)height,
      .flags = ((dispatch->reset || prepared->reset) ? KK_MFX_INTERPOLATE_RESET : 0) |
               ((fg->createFlags & FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED) ? KK_MFX_INTERPOLATE_DEPTH_INVERTED : 0),
   };
   /* An inverted infinite depth has near and far swapped in some engines: MetalFX wants near < far */
   if (block.near_plane > block.far_plane) {
      float swap = block.near_plane;
      block.near_plane = block.far_plane;
      block.far_plane = swap;
   }
   unlockFg();
   const LONG count = InterlockedIncrement(&fg->interpolations);
   if (count <= 3 || count % 3600 == 0)
      logLine("   frame generation %u: interpolation %ld, %ux%u at %u,%u, motion %ux%u scale %.3f,%.3f, jitter %.3f,%.3f, "
              "near %.3f far %.1f fov %.3f, dt %.4f s, reset %d (dispatch %d, prepare %d)%s", fg->header.id, count, width,
              height, x, y, inputWidth, inputHeight, block.mv_scale_x, block.mv_scale_y, block.jitter_x,
              block.jitter_y, block.near_plane, block.far_plane, block.fov, block.delta_time,
              (block.flags & KK_MFX_INTERPOLATE_RESET) != 0, dispatch->reset, prepared->reset,
              hudless ? ", HUD-less color with the presented frame as UI" : "");
   if (!block.color || !block.depth || !block.motion || !block.output) {
      if (count <= 16)
         logLine("   frame generation %u: a resource is missing (color %d depth %d motion %d output %d)", fg->header.id,
                 block.color != 0, block.depth != 0, block.motion != 0, block.output != 0);
      return FFX_API_RETURN_ERROR_PARAMETER;
   }
   const VkCuLaunchInfoNVX launch = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, NULL, vk.interpolateFunction, 1, 1, 1, 1, 1,
                                     1, 0, sizeof(block), (const void *const *)&block, 0, NULL};
#ifdef KKFFX_DX12
   /* The Vulkan command buffer behind the list, asked for on every dispatch (as upscaleDispatch does) */
   ID3D12GraphicsCommandList *list = dispatch->commandList;
   VkCommandBuffer commandBuffer = kkv_begin(&kkv, list);
   if (!commandBuffer) {
      if (count <= 16)
         logLine("   frame generation %u: no Vulkan command buffer behind list %p", fg->header.id, (void *)list);
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   }
   fullBarrier(commandBuffer);
   vk.vkCmdCuLaunchKernelNVX(commandBuffer, &launch);
   fullBarrier(commandBuffer);
   kkv_end(&kkv, list);
#else
   vk.vkCmdCuLaunchKernelNVX((VkCommandBuffer)dispatch->commandList, &launch);
#endif
   return FFX_API_RETURN_OK;
}

#ifdef KKFFX_DX12
/* Copies of a prepared resource, remade when its size or format changes. The old one may still be in flight, so it
 * waits in the graveyard for a few frames. Called with fgLock held. */
static void bury(FrameGeneration *fg, ID3D12Resource **resource)
{
   if (!*resource)
      return;
   for (unsigned i = 0; i < graveyardSize; i++) {
      ID3D12Resource *old = fg->graveyard[i].resource;
      if (old && fg->prepares - fg->graveyard[i].retiredAt > 2 * prepareSlots) {
         old->lpVtbl->Release(old);
         fg->graveyard[i].resource = NULL;
      }
      if (!fg->graveyard[i].resource) {
         fg->graveyard[i].resource = *resource;
         fg->graveyard[i].retiredAt = fg->prepares;
         *resource = NULL;
         return;
      }
   }
   /* A full graveyard means prepares failed between size changes: fall back to waiting for our presents' GPU work
    * (not vkDeviceWaitIdle: it needs every VkQueue to itself, and vkd3d's queue threads submit meanwhile) */
   if (fg->swapchain) {
      swapChainD3D12WaitIdle(fg->swapchain);
      (*resource)->lpVtbl->Release(*resource);
      *resource = NULL;
      return;
   }
   /* Without a swapchain to wait for, the oldest copy goes in its place: the last present more likely read this one */
   static LONG logCount;
   if (InterlockedIncrement(&logCount) == 1)
      logLine("   frame generation %u: prepared copies change size every frame, and there's no swapchain to wait for",
              fg->header.id);
   unsigned oldest = 0;
   for (unsigned i = 1; i < graveyardSize; i++)
      if (fg->graveyard[i].retiredAt < fg->graveyard[oldest].retiredAt)
         oldest = i;
   fg->graveyard[oldest].resource->lpVtbl->Release(fg->graveyard[oldest].resource);
   fg->graveyard[oldest].resource = *resource;
   fg->graveyard[oldest].retiredAt = fg->prepares;
   *resource = NULL;
}

/* Prepared resources are copied into ID3D12Resources of the game's device, so resourceHandle takes them like the
 * game's own. Depth keeps its depth-stencil flag: a depth to color copy would be a format conversion. */
static BOOL copyPrepared(FrameGeneration *fg, ID3D12GraphicsCommandList *list, const struct FfxApiResource *source,
                         ID3D12Resource **copy, struct FfxApiResource *copied)
{
   ID3D12Resource *src = source->resource;
   if (!src)
      return FALSE;
   D3D12_RESOURCE_DESC d;
   src->lpVtbl->GetDesc(src, &d);
   if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1) {
      static LONG logCount;
      if (InterlockedIncrement(&logCount) <= 4)
         logLine("   frame generation %u: prepared resource %p isn't a single-sample 2D texture (dimension %d, %u "
                 "samples)", fg->header.id, (void *)src, d.Dimension, d.SampleDesc.Count);
      return FALSE;
   }
   /* Already a copy source (FFX GENERIC_READ or COPY_SRC): no transition */
   const D3D12_RESOURCE_STATES before = d3d12StateFor(source->state);
   const BOOL readable = (before & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
   const D3D12_RESOURCE_STATES graphicsOnly = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE |
                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   /* Compute lists can't transition from those */
   if (!readable && (before & graphicsOnly) && list->lpVtbl->GetType(list) == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
      static LONG logCount;
      if (InterlockedIncrement(&logCount) <= 4)
         logLine("   frame generation %u: prepare on a compute list with %p in graphics state 0x%x: not copied",
                 fg->header.id, (void *)src, before);
      return FALSE;
   }
   ID3D12Resource *old = *copy;
   BOOL fresh = FALSE;
   if (old) {
      D3D12_RESOURCE_DESC o;
      old->lpVtbl->GetDesc(old, &o);
      if (o.Width != d.Width || o.Height != d.Height || o.Format != d.Format)
         bury(fg, copy);
   }
   if (!*copy) {
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, d.Width, d.Height, 1, 1, d.Format, {1, 0},
                                        D3D12_TEXTURE_LAYOUT_UNKNOWN, d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
      void *made = NULL;
      const HRESULT hr = kkv.device->lpVtbl->CreateCommittedResource(kkv.device, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                                     D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                                     &IID_ID3D12Resource, &made);
      if (FAILED(hr) || !made) {
         logLine("   frame generation %u: a %llux%u copy (DXGI format %d) failed: 0x%lx", fg->header.id,
                 (unsigned long long)d.Width, d.Height, d.Format, (unsigned long)hr);
         return FALSE;
      }
      *copy = made;
      fresh = TRUE;
   }
   d3d12Transitions(list, 2, (const D3D12Transition[]){
      {readable ? NULL : src, before, D3D12_RESOURCE_STATE_COPY_SOURCE},
      {fresh ? NULL : *copy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST}});
   /* Subresource 0: mip 0, layer 0, plane 0 (the depth of depth-stencil formats) */
   const D3D12_TEXTURE_COPY_LOCATION to = {*copy, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
   const D3D12_TEXTURE_COPY_LOCATION from = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
   list->lpVtbl->CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
   d3d12Transitions(list, 2, (const D3D12Transition[]){
      {*copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE},
      {readable ? NULL : src, D3D12_RESOURCE_STATE_COPY_SOURCE, before}});
   /* The game's description keeps its declared format (dx12ViewFormat reads typeless color with it); the size is the
    * texture's own */
   *copied = *source;
   copied->resource = *copy;
   copied->description.width = (uint32_t)d.Width;
   copied->description.height = d.Height;
   copied->state = FFX_API_RESOURCE_STATE_COMPUTE_READ;
   return TRUE;
}
#else
/* Copies of a prepared resource, remade when its size or format changes. The old image may still be in flight, so
 * it waits in the graveyard for a few frames. Called with fgLock held. */
static void bury(FrameGeneration *fg, VkImage *image, VkDeviceMemory *memory)
{
   if (!*image)
      return;
   for (unsigned i = 0; i < graveyardSize; i++) {
      if (fg->graveyard[i].image && fg->prepares - fg->graveyard[i].retiredAt > 2 * prepareSlots)
         destroyImage(&fg->graveyard[i].image, &fg->graveyard[i].memory);
      if (!fg->graveyard[i].image) {
         fg->graveyard[i].image = *image;
         fg->graveyard[i].memory = *memory;
         fg->graveyard[i].retiredAt = fg->prepares;
         *image = VK_NULL_HANDLE;
         *memory = VK_NULL_HANDLE;
         return;
      }
   }
   /* A full graveyard means sizes change every frame: fall back to waiting */
   vk.vkDeviceWaitIdle(vk.device);
   destroyImage(image, memory);
}

static BOOL copyPrepared(FrameGeneration *fg, VkCommandBuffer cmd, const struct FfxApiResource *source, VkImage *copy,
                         VkDeviceMemory *memory, VkFormat *format, uint32_t *width, uint32_t *height)
{
   if (!source->resource)
      return FALSE;
   const VkFormat sourceFormat = vkFormatFor(source);
   const uint32_t sourceWidth = source->description.width, sourceHeight = source->description.height;
   if (sourceFormat == VK_FORMAT_UNDEFINED || !sourceWidth || !sourceHeight)
      return FALSE;
   if (!*copy || *format != sourceFormat || *width != sourceWidth || *height != sourceHeight) {
      bury(fg, copy, memory);
      if (!makeImage(sourceFormat, sourceWidth, sourceHeight,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                     copy, memory))
         return FALSE;
      *format = sourceFormat;
      *width = sourceWidth;
      *height = sourceHeight;
   }
   const BOOL depth = isDepthFormat(sourceFormat);
   const VkImageAspectFlags aspect = aspectOf(sourceFormat);
   const VkImageLayout sourceLayout = layoutForState(source->state, depth);
   imageBarriers(cmd, 2, (const ImageTransition[]){
      {(VkImage)source->resource, aspect, sourceLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
      {*copy, aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
   const VkImageCopy region = {
      .srcSubresource = {depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .dstSubresource = {depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .extent = {sourceWidth, sourceHeight, 1},
   };
   vk.vkCmdCopyImage(cmd, (VkImage)source->resource, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *copy,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
   imageBarriers(cmd, 2, (const ImageTransition[]){
      {*copy, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {(VkImage)source->resource, aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sourceLayout}});
   return TRUE;
}
#endif

static ffxReturnCode_t prepare(FrameGeneration *fg, const struct ffxDispatchDescFrameGenerationPrepareV2 *dispatch,
                               BOOL v2)
{
   static LONG logCount;
   const BOOL logThis = logThrottled(&logCount);
   if (!dispatch->commandList)
      return FFX_API_RETURN_ERROR_PARAMETER;
#ifdef KKFFX_DX12
   ID3D12GraphicsCommandList *list = dispatch->commandList;
#else
   VkCommandBuffer cmd = (VkCommandBuffer)dispatch->commandList;
#endif
   lockFg();
   /* Without presents (frame generation off in the game's swapchain) the oldest prepare makes room */
   if (fg->queued == prepareSlots)
      fg->queued--;
   Prepared *slot = &fg->slots[fg->slotNext];
#ifdef KKFFX_DX12
   BOOL ok = copyPrepared(fg, list, &dispatch->depth, &slot->depth, &slot->depthCopy) &&
             copyPrepared(fg, list, &dispatch->motionVectors, &slot->motion, &slot->motionCopy);
#else
   BOOL ok = copyPrepared(fg, cmd, &dispatch->depth, &slot->depth, &slot->depthMemory, &slot->depthFormat,
                          &slot->depthWidth, &slot->depthHeight) &&
             copyPrepared(fg, cmd, &dispatch->motionVectors, &slot->motion, &slot->motionMemory, &slot->motionFormat,
                          &slot->motionWidth, &slot->motionHeight);
#endif
   if (ok) {
      slot->frameID = dispatch->frameID;
      slot->renderSize = dispatch->renderSize;
      slot->jitter = dispatch->jitterOffset;
      slot->motionVectorScale = dispatch->motionVectorScale;
      slot->frameTimeDelta = dispatch->frameTimeDelta;
      slot->cameraNear = dispatch->cameraNear;
      slot->cameraFar = dispatch->cameraFar;
      slot->cameraFov = dispatch->cameraFovAngleVertical;
      slot->reset = v2 ? dispatch->reset : FALSE;
      fg->slotNext = (fg->slotNext + 1) % prepareSlots;
      fg->queued++;
      fg->prepares++;
   }
   unlockFg();
   if (logThis)
      logLine("   frame generation %u: prepare%s frame %llu, render %ux%u, jitter %.3f,%.3f, mv scale %.3f,%.3f, "
              "dt %.2f ms, near %.3f far %.1f fov %.3f, reset %d, depth %ux%u fmt %d, motion %ux%u fmt %d%s",
              fg->header.id, v2 ? "V2" : "", (unsigned long long)dispatch->frameID, dispatch->renderSize.width,
              dispatch->renderSize.height, dispatch->jitterOffset.x, dispatch->jitterOffset.y,
              dispatch->motionVectorScale.x, dispatch->motionVectorScale.y, dispatch->frameTimeDelta,
              dispatch->cameraNear, dispatch->cameraFar, dispatch->cameraFovAngleVertical, v2 ? dispatch->reset : 0,
              dispatch->depth.description.width, dispatch->depth.description.height,
#ifdef KKFFX_DX12
              (int)slot->depthCopy.description.format,
#else
              slot->depthFormat,
#endif
              dispatch->motionVectors.description.width, dispatch->motionVectors.description.height,
#ifdef KKFFX_DX12
              (int)slot->motionCopy.description.format,
#else
              slot->motionFormat,
#endif
              ok ? "" : " (copy failed)");
   return ok ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_PARAMETER;
}

#ifndef KKFFX_DX12
/* ------------------------------------------------------------------------------------------------------------ */
/* The swapchain */

static VkResult submit(Swapchain *swapchain, VkQueue queue, const VkSubmitInfo *info, VkFence fence)
{
   if (!queue && swapchain->gameQueue.submitFunc)
      return swapchain->gameQueue.submitFunc(1, info, fence);
   return vk.vkQueueSubmit(queue ? queue : swapchain->gameQueue.queue, 1, info, fence);
}

static void destroyReplacement(Swapchain *swapchain)
{
   for (uint32_t i = 0; i < swapchain->count; i++)
      destroyImage(&swapchain->images[i], &swapchain->memories[i]);
   swapchain->count = 0;
   destroyImage(&swapchain->generated, &swapchain->generatedMemory);
}

static void destroyFrames(Swapchain *swapchain)
{
   for (unsigned i = 0; i < frameSlots; i++) {
      if (swapchain->frames[i].fence)
         vk.vkWaitForFences(swapchain->device, 1, &swapchain->frames[i].fence, VK_TRUE, UINT64_MAX);
   }
   for (unsigned i = 0; i < frameSlots; i++) {
      if (swapchain->frames[i].fence)
         vk.vkDestroyFence(swapchain->device, swapchain->frames[i].fence, NULL);
      for (unsigned j = 0; j < 2; j++) {
         if (swapchain->frames[i].acquired[j])
            vk.vkDestroySemaphore(swapchain->device, swapchain->frames[i].acquired[j], NULL);
         if (swapchain->frames[i].done[j])
            vk.vkDestroySemaphore(swapchain->device, swapchain->frames[i].done[j], NULL);
      }
   }
   memset(swapchain->frames, 0, sizeof(swapchain->frames));
   if (swapchain->pool)
      vk.vkDestroyCommandPool(swapchain->device, swapchain->pool, NULL);
   swapchain->pool = VK_NULL_HANDLE;
}

/* A command pool of the given family with a command buffer per frame slot */
static BOOL makePool(Swapchain *swapchain, uint32_t family)
{
   const VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                             VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
   if (vk.vkCreateCommandPool(swapchain->device, &poolInfo, NULL, &swapchain->pool) != VK_SUCCESS)
      return FALSE;
   for (unsigned i = 0; i < frameSlots; i++) {
      const VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                                        swapchain->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
      if (vk.vkAllocateCommandBuffers(swapchain->device, &allocateInfo, &swapchain->frames[i].cmd) != VK_SUCCESS)
         return FALSE;
   }
   return TRUE;
}

static BOOL makeFrames(Swapchain *swapchain)
{
   if (!makePool(swapchain, swapchain->gameQueue.familyIndex))
      return FALSE;
   for (unsigned i = 0; i < frameSlots; i++) {
      const VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
      const VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, NULL, 0};
      if (vk.vkCreateFence(swapchain->device, &fenceInfo, NULL, &swapchain->frames[i].fence) != VK_SUCCESS)
         return FALSE;
      for (unsigned j = 0; j < 2; j++) {
         if (vk.vkCreateSemaphore(swapchain->device, &semaphoreInfo, NULL, &swapchain->frames[i].acquired[j]) !=
                VK_SUCCESS ||
             vk.vkCreateSemaphore(swapchain->device, &semaphoreInfo, NULL, &swapchain->frames[i].done[j]) != VK_SUCCESS)
            return FALSE;
      }
   }
   return TRUE;
}

static const void *findNext(const void *chain, VkStructureType type)
{
   for (const VkBaseInStructure *s = chain; s; s = s->pNext)
      if (s->sType == type)
         return s;
   return NULL;
}

/* (Re)creates the real swapchain and the images the game renders into. oldSwapchain (the game's own swapchain on
 * the first creation, our previous real one on recreation) is retired into the new one; only ours is destroyed here,
 * the game's stays the game's to destroy. */
static VkResult build(Swapchain *swapchain, const VkSwapchainCreateInfoKHR *createInfo, VkSwapchainKHR oldSwapchain,
                      BOOL destroyOld)
{
   VkSwapchainCreateInfoKHR info = *createInfo;
   VkSwapchainKHR retired = oldSwapchain;
   info.oldSwapchain = retired;
   info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   /* One more image for the generated frame */
   info.minImageCount = createInfo->minImageCount + 1;
   if (vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR) {
      VkSurfaceCapabilitiesKHR caps;
      if (vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physicalDevice, createInfo->surface, &caps) == VK_SUCCESS &&
          caps.maxImageCount && info.minImageCount > caps.maxImageCount)
         info.minImageCount = caps.maxImageCount;
   }
   if (!envFlag("KK_FFX_KEEP_PRESENT_MODE", FALSE))
      info.presentMode = VK_PRESENT_MODE_FIFO_KHR;

   VkSwapchainKHR real = VK_NULL_HANDLE;
   VkResult result = vk.vkCreateSwapchainKHR(swapchain->device, &info, swapchain->allocator, &real);
   logLine("   real swapchain %ux%u format %d, %u images (game asked %u), present mode %d (game %d), old %p: %d",
           info.imageExtent.width, info.imageExtent.height, info.imageFormat, info.minImageCount,
           createInfo->minImageCount, info.presentMode, createInfo->presentMode, (void *)retired, result);
   if (result != VK_SUCCESS)
      return result;
   if (retired && destroyOld)
      vk.vkDestroySwapchainKHR(swapchain->device, retired, swapchain->allocator);

   swapchain->real = real;
   swapchain->format = createInfo->imageFormat;
   swapchain->extent = createInfo->imageExtent;
   swapchain->realCount = 16;
   result = vk.vkGetSwapchainImagesKHR(swapchain->device, real, &swapchain->realCount, swapchain->realImages);
   if (result < 0)
      return result;

   /* The game's images: what it asked for, as images it can render into and MetalFX can read */
   uint32_t count = createInfo->minImageCount < 2 ? 2 : createInfo->minImageCount;
   if (count > maxImages)
      count = maxImages;
   const VkImageFormatListCreateInfo *formatList =
      (createInfo->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
         ? findNext(createInfo->pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
         : NULL;
   VkImageFormatListCreateInfo formatListCopy;
   if (formatList) {
      formatListCopy = *formatList;
      formatListCopy.pNext = NULL;
   }
   for (uint32_t i = 0; i < count; i++) {
      const VkImageCreateInfo imageInfo = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .pNext = formatList ? &formatListCopy : NULL,
         .flags = (createInfo->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT
                                                                                   : 0,
         .imageType = VK_IMAGE_TYPE_2D,
         .format = createInfo->imageFormat,
         .extent = {createInfo->imageExtent.width, createInfo->imageExtent.height, 1},
         .mipLevels = 1,
         .arrayLayers = createInfo->imageArrayLayers ? createInfo->imageArrayLayers : 1,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = createInfo->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      };
      result = vk.vkCreateImage(swapchain->device, &imageInfo, NULL, &swapchain->images[i]);
      if (result != VK_SUCCESS)
         return result;
      VkMemoryRequirements requirements;
      vk.vkGetImageMemoryRequirements(swapchain->device, swapchain->images[i], &requirements);
      VkPhysicalDeviceMemoryProperties properties;
      vk.vkGetPhysicalDeviceMemoryProperties(vk.physicalDevice, &properties);
      uint32_t type = 0;
      for (uint32_t t = 0; t < properties.memoryTypeCount; t++) {
         if ((requirements.memoryTypeBits & (1u << t)) &&
             (properties.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type = t;
            break;
         }
      }
      const VkMemoryAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, requirements.size, type};
      result = vk.vkAllocateMemory(swapchain->device, &allocateInfo, NULL, &swapchain->memories[i]);
      if (result == VK_SUCCESS)
         result = vk.vkBindImageMemory(swapchain->device, swapchain->images[i], swapchain->memories[i], 0);
      if (result != VK_SUCCESS)
         return result;
      swapchain->imageUse[i].serial = 0;
      swapchain->count = i + 1;
   }
   swapchain->nextAcquire = 0;
   if (!makeImage(createInfo->imageFormat, createInfo->imageExtent.width, createInfo->imageExtent.height,
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                  &swapchain->generated, &swapchain->generatedMemory))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   swapchain->status = VK_SUCCESS;
   swapchain->lastGenerated = 0;
   logLine("   swapchain %u: %u replacement images of %ux%u, %u real", swapchain->header.id, swapchain->count,
           swapchain->extent.width, swapchain->extent.height, swapchain->realCount);
   return VK_SUCCESS;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Frame pacing */

static LONGLONG now(void)
{
   LARGE_INTEGER t;
   QueryPerformanceCounter(&t);
   return t.QuadPart;
}

/* KK_FFX_TIMING: logs waits on the present path longer than 20 ms */
static void timed(Swapchain *swapchain, const char *what, LONGLONG start)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = envFlag("KK_FFX_TIMING", FALSE);
   const double ms = (double)(now() - start) * 1000.0 / swapchain->frequency;
   if (enabled && ms > 20.0)
      logLine("   timing: present %llu %s took %.1f ms", (unsigned long long)swapchain->presents, what, ms);
}

static DWORD WINAPI pacerThread(void *parameter)
{
   Swapchain *swapchain = parameter;
   for (;;) {
      swapchain->pacerDoing = "waiting for jobs";
      AcquireSRWLockExclusive(&swapchain->pacerLock);
      while (!swapchain->jobCount && !swapchain->stopPacer)
         SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, INFINITE, 0);
      if (!swapchain->jobCount) {
         ReleaseSRWLockExclusive(&swapchain->pacerLock);
         return 0;
      }
      const unsigned head = swapchain->jobHead;
      const BOOL acquire = swapchain->jobs[head].acquire;
      const uint32_t index = swapchain->jobs[head].index;
      const VkSemaphore wait = swapchain->jobs[head].wait;
      const LONGLONG due = swapchain->jobs[head].due;
      const unsigned slot = swapchain->jobs[head].slot;
      const uint64_t serial = swapchain->jobs[head].serial;
      ReleaseSRWLockExclusive(&swapchain->pacerLock);

      if (acquire) {
         uint32_t acquired = 0;
         const LONGLONG t = now();
         swapchain->pacerDoing = "acquire";
         const VkResult result = swapchain->real ? vk.vkAcquireNextImageKHR(swapchain->device, swapchain->real,
                                                                           UINT64_MAX, wait, VK_NULL_HANDLE, &acquired)
                                                 : VK_ERROR_OUT_OF_DATE_KHR;
         timed(swapchain, "pacer acquire", t);
         AcquireSRWLockExclusive(&swapchain->pacerLock);
         swapchain->acquiredIndex = acquired;
         swapchain->acquiredStatus = result;
         swapchain->acquiresDone++;
         swapchain->jobHead = (head + 1) % 8;
         swapchain->jobCount--;
         WakeAllConditionVariable(&swapchain->pacerChanged);
         ReleaseSRWLockExclusive(&swapchain->pacerLock);
         continue;
      }

      swapchain->pacerDoing = "sleep until due";
      /* Sleep most of the way, then yield until the moment */
      for (LONGLONG left = due - now(); left > 0; left = due - now()) {
         const LONGLONG ms = left * 1000 / swapchain->frequency;
         Sleep(ms > 2 ? (DWORD)(ms - 1) : 0);
      }
      const LONGLONG t = now();
      swapchain->pacerDoing = "realLock";
      EnterCriticalSection(&swapchain->realLock);
      swapchain->pacerDoing = "vkQueuePresentKHR";
      const VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &wait, 1, &swapchain->real, &index,
                                        NULL};
      const VkResult result = swapchain->real ? vk.vkQueuePresentKHR(swapchain->pacedQueue, &present)
                                              : VK_ERROR_OUT_OF_DATE_KHR;
      LeaveCriticalSection(&swapchain->realLock);
      timed(swapchain, "pacer present", t);

      AcquireSRWLockExclusive(&swapchain->pacerLock);
      if (result != VK_SUCCESS)
         swapchain->status = result;
      swapchain->presentedFrames++;
      if (serial)
         swapchain->slotIssued[slot] = serial;
      swapchain->jobHead = (head + 1) % 8;
      swapchain->jobCount--;
      WakeAllConditionVariable(&swapchain->pacerChanged);
      ReleaseSRWLockExclusive(&swapchain->pacerLock);
   }
}

/* A present for the presenter thread; serial marks the last one of a frame slot's use */
static void queuePacedPresent(Swapchain *swapchain, uint32_t index, VkSemaphore wait, LONGLONG due, unsigned slot,
                              uint64_t serial)
{
   AcquireSRWLockExclusive(&swapchain->pacerLock);
   while (swapchain->jobCount == 8)
      SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, INFINITE, 0);
   const unsigned tail = (swapchain->jobHead + swapchain->jobCount) % 8;
   swapchain->jobs[tail].acquire = FALSE;
   swapchain->jobs[tail].index = index;
   swapchain->jobs[tail].wait = wait;
   swapchain->jobs[tail].due = due;
   swapchain->jobs[tail].slot = slot;
   swapchain->jobs[tail].serial = serial;
   swapchain->jobCount++;
   WakeAllConditionVariable(&swapchain->pacerChanged);
   ReleaseSRWLockExclusive(&swapchain->pacerLock);
}

/* An image of the real swapchain, signalling semaphore: by the presenter thread after the presents queued before,
 * or here when there's none */
static VkResult acquireReal(Swapchain *swapchain, VkSemaphore semaphore, uint32_t *index)
{
   if (!swapchain->pacer) {
      EnterCriticalSection(&swapchain->realLock);
      const VkResult result =
         vk.vkAcquireNextImageKHR(swapchain->device, swapchain->real, UINT64_MAX, semaphore, VK_NULL_HANDLE, index);
      LeaveCriticalSection(&swapchain->realLock);
      return result;
   }
   AcquireSRWLockExclusive(&swapchain->pacerLock);
   while (swapchain->jobCount == 8)
      SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, INFINITE, 0);
   const unsigned tail = (swapchain->jobHead + swapchain->jobCount) % 8;
   swapchain->jobs[tail].acquire = TRUE;
   swapchain->jobs[tail].wait = semaphore;
   swapchain->jobs[tail].serial = 0;
   swapchain->jobCount++;
   const uint64_t ticket = ++swapchain->acquiresQueued;
   WakeAllConditionVariable(&swapchain->pacerChanged);
   while (swapchain->acquiresDone < ticket)
      SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, INFINITE, 0);
   *index = swapchain->acquiredIndex;
   const VkResult result = swapchain->acquiredStatus;
   ReleaseSRWLockExclusive(&swapchain->pacerLock);
   return result;
}

/* Waits until the presents of a frame slot's previous use went out (its semaphores are free again) */
static void waitSlotIssued(Swapchain *swapchain, unsigned slot, uint64_t serial)
{
   AcquireSRWLockExclusive(&swapchain->pacerLock);
   while (swapchain->pacer && swapchain->slotIssued[slot] < serial)
      SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, INFINITE, 0);
   ReleaseSRWLockExclusive(&swapchain->pacerLock);
}

static void drainPacer(Swapchain *swapchain)
{
   AcquireSRWLockExclusive(&swapchain->pacerLock);
   while (swapchain->jobCount)
      if (!SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, 1000, 0) &&
          envFlag("KK_FFX_TIMING", FALSE))
         logLine("   timing: draining, %u jobs left (head: %s, due in %.1f ms), presenter in %s", swapchain->jobCount,
                 swapchain->jobs[swapchain->jobHead].acquire ? "acquire" : "present",
                 (double)(swapchain->jobs[swapchain->jobHead].due - now()) * 1000.0 / swapchain->frequency,
                 swapchain->pacerDoing ? swapchain->pacerDoing : "?");
   ReleaseSRWLockExclusive(&swapchain->pacerLock);
}

static void startPacer(Swapchain *swapchain)
{
   LARGE_INTEGER frequency;
   QueryPerformanceFrequency(&frequency);
   swapchain->frequency = frequency.QuadPart;
   const BOOL ownQueue = swapchain->presentQueue.queue && swapchain->presentQueue.queue != swapchain->gameQueue.queue;
   /* Opt in with KK_FFX_PACING=1: a thread presenting on the real swapchain can be killed holding Wine or driver locks
    * when the process exits, which then hangs the exit */
   if (!ownQueue || !envFlag("KK_FFX_PACING", FALSE)) {
      logLine("   swapchain %u: frame pacing off (%s)", swapchain->header.id,
              ownQueue ? "KK_FFX_PACING=1 turns it on" : "no present queue of its own");
      return;
   }
   swapchain->pacedQueue = swapchain->presentQueue.queue;
   swapchain->pacer = CreateThread(NULL, 0, pacerThread, swapchain, 0, NULL);
   logLine("   swapchain %u: frame pacing on the present queue %p", swapchain->header.id, (void *)swapchain->pacedQueue);
}

static void stopPacer(Swapchain *swapchain)
{
   if (!swapchain->pacer)
      return;
   AcquireSRWLockExclusive(&swapchain->pacerLock);
   swapchain->stopPacer = TRUE;
   WakeAllConditionVariable(&swapchain->pacerChanged);
   ReleaseSRWLockExclusive(&swapchain->pacerLock);
   WaitForSingleObject(swapchain->pacer, INFINITE);
   CloseHandle(swapchain->pacer);
   swapchain->pacer = NULL;
   swapchain->stopPacer = FALSE;
}

static void teardown(Swapchain *swapchain)
{
   drainPacer(swapchain);
   destroyFrames(swapchain);
   destroyReplacement(swapchain);
   if (swapchain->real)
      vk.vkDestroySwapchainKHR(swapchain->device, swapchain->real, swapchain->allocator);
   swapchain->real = VK_NULL_HANDLE;
}

/* --- The replacement functions the game calls instead of Vulkan's (ffxQueryDescSwapchainReplacementFunctionsVK) */

static Swapchain *swapchainForContext(void *context)
{
   ContextHeader *header = context;
   if (header && header->magic == KKFFX_CONTEXT_MAGIC && header->kind == contextSwapchain)
      return (Swapchain *)header;
   return lastSwapchain;
}

static VkResult createSwapchainFFX(VkDevice device, const VkSwapchainCreateInfoKHR *createInfo,
                                   const VkAllocationCallbacks *allocator, VkSwapchainKHR *pSwapchain, void *context)
{
   Swapchain *swapchain = swapchainForContext(context);
   logLine("replacement vkCreateSwapchainKHR: %ux%u, old %p, context %p", createInfo->imageExtent.width,
           createInfo->imageExtent.height, (void *)createInfo->oldSwapchain, context);
   if (!swapchain)
      return VK_ERROR_INITIALIZATION_FAILED;
   EnterCriticalSection(&swapchain->lock);
   drainPacer(swapchain);
   destroyFrames(swapchain);
   vk.vkDeviceWaitIdle(swapchain->device);
   destroyReplacement(swapchain);
   swapchain->allocator = allocator;
   /* Our real swapchain is retired into the new one; a foreign oldSwapchain (the game's own) is retired instead when
    * we have none */
   VkSwapchainKHR previous = swapchain->real;
   BOOL ours = previous != VK_NULL_HANDLE;
   if (!ours && createInfo->oldSwapchain && !fromHandle(createInfo->oldSwapchain))
      previous = createInfo->oldSwapchain;
   swapchain->real = VK_NULL_HANDLE;
   VkResult result = build(swapchain, createInfo, previous, ours);
   if (result == VK_SUCCESS && !makeFrames(swapchain))
      result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   LeaveCriticalSection(&swapchain->lock);
   if (result == VK_SUCCESS)
      *pSwapchain = toHandle(swapchain);
   return result;
}

static void destroySwapchainFFX(VkDevice device, VkSwapchainKHR handle, const VkAllocationCallbacks *allocator,
                                void *context)
{
   Swapchain *swapchain = fromHandle(handle);
   logLine("replacement vkDestroySwapchainKHR %p", (void *)handle);
   if (!swapchain) {
      if (handle)
         vk.vkDestroySwapchainKHR(device, handle, allocator);
      return;
   }
   EnterCriticalSection(&swapchain->lock);
   teardown(swapchain);
   LeaveCriticalSection(&swapchain->lock);
}

static VkResult getSwapchainImages(VkDevice device, VkSwapchainKHR handle, uint32_t *count, VkImage *images)
{
   Swapchain *swapchain = fromHandle(handle);
   if (!swapchain)
      return vk.vkGetSwapchainImagesKHR(device, handle, count, images);
   if (!images) {
      *count = swapchain->count;
      return VK_SUCCESS;
   }
   const uint32_t written = *count < swapchain->count ? *count : swapchain->count;
   memcpy(images, swapchain->images, written * sizeof(VkImage));
   *count = written;
   return written < swapchain->count ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult acquireNextImageImpl(VkDevice device, VkSwapchainKHR handle, uint64_t timeout, VkSemaphore semaphore,
                                 VkFence fence, uint32_t *index)
{
   Swapchain *swapchain = fromHandle(handle);
   if (!swapchain)
      return vk.vkAcquireNextImageKHR(device, handle, timeout, semaphore, fence, index);
   EnterCriticalSection(&swapchain->lock);
   if (swapchain->status < 0 || !swapchain->count) {
      VkResult status = swapchain->count ? swapchain->status : VK_ERROR_OUT_OF_DATE_KHR;
      LeaveCriticalSection(&swapchain->lock);
      return status;
   }
   const uint32_t i = swapchain->nextAcquire;
   swapchain->nextAcquire = (i + 1) % swapchain->count;
   /* The image is free once the present that read it is done. A semaphore or fence signalled on the game queue after
    * that present's submit (submit order) covers it on the GPU, so the CPU only waits when there's neither, or when
    * the game's own submit function might not keep that order. */
   const unsigned slot = swapchain->imageUse[i].slot;
   if (swapchain->imageUse[i].serial && swapchain->frames[slot].serial == swapchain->imageUse[i].serial &&
       ((!semaphore && !fence) || swapchain->gameQueue.submitFunc))
      vk.vkWaitForFences(device, 1, &swapchain->frames[slot].fence, VK_TRUE, UINT64_MAX);
   VkResult result = VK_SUCCESS;
   if (semaphore || fence) {
      const VkSubmitInfo info = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, semaphore ? 1 : 0,
                                 &semaphore};
      result = submit(swapchain, NULL, &info, fence);
   }
   *index = i;
   LeaveCriticalSection(&swapchain->lock);
   return result == VK_SUCCESS ? swapchain->status : result;
}

/* src into dst (a real swapchain image), through the game's present callback when it has one */
static void compose(Swapchain *swapchain, FrameGeneration *fg, VkCommandBuffer cmd, VkImage src,
                    VkImageLayout srcLayout, VkImage dst, BOOL generated, uint64_t frameID)
{
   const VkImageAspectFlags color = VK_IMAGE_ASPECT_COLOR_BIT;
   if (fg && fg->presentCallback) {
      imageBarriers(cmd, 2, (const ImageTransition[]){
         {src, color, srcLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {dst, color, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR}});
      ffxCallbackDescFrameGenerationPresent desc = {
         .header = {FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT, NULL},
         .device = vk.device,
         .commandList = cmd,
         .currentBackBuffer = resourceFromImage(src, swapchain->format, swapchain->extent.width,
                                                swapchain->extent.height, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ),
         .currentUI = swapchain->ui,
         .outputSwapChainBuffer = resourceFromImage(dst, swapchain->format, swapchain->extent.width,
                                                    swapchain->extent.height, FFX_API_RESOURCE_STATE_PRESENT),
         .isGeneratedFrame = generated,
         .frameID = frameID,
      };
      ffxReturnCode_t result = fg->presentCallback(&desc, fg->presentCallbackContext);
      if (result != FFX_API_RETURN_OK)
         logLine("   the game's present callback returned %u", result);
      imageBarrier(cmd, src, color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, srcLayout);
      return;
   }
   imageBarriers(cmd, 2, (const ImageTransition[]){
      {src, color, srcLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
      {dst, color, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}});
   const VkImageCopy region = {
      .srcSubresource = {color, 0, 0, 1},
      .dstSubresource = {color, 0, 0, 1},
      .extent = {swapchain->extent.width, swapchain->extent.height, 1},
   };
   vk.vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                     &region);
   imageBarriers(cmd, 2, (const ImageTransition[]){
      {dst, color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR},
      {src, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcLayout}});
}

static VkResult worse(VkResult a, VkResult b)
{
   if (a < 0)
      return a;
   if (b < 0)
      return b;
   return a != VK_SUCCESS ? a : b;
}

static VkResult queuePresentImpl(VkQueue queue, const VkPresentInfoKHR *presentInfo)
{
   Swapchain *swapchain = presentInfo->swapchainCount == 1 ? fromHandle(presentInfo->pSwapchains[0]) : NULL;
   if (!swapchain)
      return vk.vkQueuePresentKHR(queue, presentInfo);
   static LONG logCount;
   const BOOL logThis = logThrottled(&logCount);
   EnterCriticalSection(&swapchain->lock);
   const uint32_t r = presentInfo->pImageIndices[0];
   const VkPipelineStageFlags stages[8] = {
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
   VkSemaphore waits[8];
   uint32_t waitCount = 0;
   for (uint32_t i = 0; i < presentInfo->waitSemaphoreCount && waitCount < 6; i++)
      waits[waitCount++] = presentInfo->pWaitSemaphores[i];
   swapchain->presents++;
   const unsigned slotIndex = (unsigned)(swapchain->presents % frameSlots);
   typeof(swapchain->frames[0]) *frame = &swapchain->frames[slotIndex];
   /* The game's present cadence, for pacing the real frame after the generated one */
   const LONGLONG callTime = now();
   if (swapchain->lastPresentCall) {
      const double gap = (double)(callTime - swapchain->lastPresentCall);
      if (gap < 0.25 * swapchain->frequency)
         swapchain->interval = swapchain->interval > 0.0 ? 0.9 * swapchain->interval + 0.1 * gap : gap;
   }
   swapchain->lastPresentCall = callTime;
   /* The slot's semaphores are free once the presenter thread issued its last presents */
   LONGLONG t = now();
   waitSlotIssued(swapchain, slotIndex, frame->serial);
   timed(swapchain, "slot wait", t);

   if (r >= swapchain->count || !swapchain->real) {
      /* Nothing to show; still consume the game's semaphores */
      vk.vkWaitForFences(swapchain->device, 1, &frame->fence, VK_TRUE, UINT64_MAX);
      vk.vkResetFences(swapchain->device, 1, &frame->fence);
      const VkSubmitInfo info = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, waitCount, waits, stages, 0, NULL, 0, NULL};
      vk.vkQueueSubmit(queue, 1, &info, frame->fence);
      LeaveCriticalSection(&swapchain->lock);
      return VK_ERROR_OUT_OF_DATE_KHR;
   }

   t = now();
   vk.vkWaitForFences(swapchain->device, 1, &frame->fence, VK_TRUE, UINT64_MAX);
   timed(swapchain, "frame fence", t);
   vk.vkResetFences(swapchain->device, 1, &frame->fence);

   /* Frame generation for this present: on, a prepare waiting for it, and the interpolator there */
   FrameGeneration *fg = swapchain->frameGeneration;
   lockFg();
   BOOL generate = fg && fg->enabled && fg->queued && !envFlag("KK_FFX_FG_OFF", FALSE);
   uint64_t frameID = fg && fg->queued ? oldestPrepared(fg)->frameID : swapchain->presents;
   unlockFg();
   if (generate && !ensureFunction(KK_MFX_FUNCTION_INTERPOLATE, &vk.interpolateFunction))
      generate = FALSE;

   uint32_t a = 0, b = 0;
   t = now();
   VkResult status = acquireReal(swapchain, frame->acquired[0], &a);
   timed(swapchain, "acquire 1", t);
   if (status < 0) {
      const VkSubmitInfo info = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, waitCount, waits, stages, 0, NULL, 0, NULL};
      vk.vkQueueSubmit(queue, 1, &info, frame->fence);
      swapchain->status = status;
      if (fg) {
         lockFg();
         if (fg->queued)
            fg->queued--;
         unlockFg();
      }
      LeaveCriticalSection(&swapchain->lock);
      logLine("   present: acquiring the real image failed (%d)", status);
      return status;
   }
   waits[waitCount++] = frame->acquired[0];
   if (generate) {
      t = now();
      VkResult second = acquireReal(swapchain, frame->acquired[1], &b);
      timed(swapchain, "acquire 2", t);
      if (second < 0) {
         generate = FALSE;
         status = worse(status, second);
      } else {
         waits[waitCount++] = frame->acquired[1];
         status = worse(status, second);
      }
   }

   VkCommandBuffer cmd = frame->cmd;
   vk.vkResetCommandBuffer(cmd, 0);
   const VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                           VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
   vk.vkBeginCommandBuffer(cmd, &begin);
   if (generate) {
      imageBarrier(cmd, swapchain->generated, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_GENERAL);
      struct ffxDispatchDescFrameGeneration dispatch = {
         .header = {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION, NULL},
         .commandList = cmd,
         .presentColor = resourceFromImage(swapchain->images[r], swapchain->format, swapchain->extent.width,
                                           swapchain->extent.height, FFX_API_RESOURCE_STATE_PRESENT),
         .numGeneratedFrames = 1,
         /* MetalFX keeps the previous frame itself: after a present without generation it's stale */
         .reset = swapchain->lastGenerated + 1 != swapchain->presents,
         .generationRect = {0, 0, (int32_t)swapchain->extent.width, (int32_t)swapchain->extent.height},
         .frameID = frameID,
      };
      dispatch.outputs[0] = resourceFromImage(swapchain->generated, swapchain->format, swapchain->extent.width,
                                              swapchain->extent.height, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
      ffxReturnCode_t result = fg->frameGenerationCallback
                                  ? fg->frameGenerationCallback(&dispatch, fg->frameGenerationCallbackContext)
                                  : interpolate(fg, &dispatch);
      if (result != FFX_API_RETURN_OK) {
         if (logThis)
            logLine("   present %llu: frame generation failed (%u), presenting the real frame twice",
                    (unsigned long long)swapchain->presents, result);
         /* The second image is acquired: show this frame in both */
         compose(swapchain, fg, cmd, swapchain->images[r], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, swapchain->realImages[a],
                 FALSE, frameID);
      } else {
         compose(swapchain, fg, cmd, swapchain->generated, VK_IMAGE_LAYOUT_GENERAL, swapchain->realImages[a], TRUE,
                 frameID);
         swapchain->lastGenerated = swapchain->presents;
      }
      compose(swapchain, fg, cmd, swapchain->images[r], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, swapchain->realImages[b], FALSE,
              frameID);
   } else {
      compose(swapchain, fg, cmd, swapchain->images[r], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, swapchain->realImages[a], FALSE,
              frameID);
   }
   vk.vkEndCommandBuffer(cmd);

   const uint32_t signalCount = generate ? 2 : 1;
   const VkSubmitInfo info = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, waitCount, waits, stages, 1, &cmd, signalCount,
                              frame->done};
   /* On the game queue, whose family the command buffers are of: the queue the game presents on may be of any
    * family, and Vulkan can't tell which. Its semaphores are waited on all the same. */
   t = now();
   VkResult result = submit(swapchain, NULL, &info, frame->fence);
   timed(swapchain, "submit", t);
   frame->serial = swapchain->presents;
   swapchain->imageUse[r].slot = slotIndex;
   swapchain->imageUse[r].serial = swapchain->presents;
   if (fg) {
      lockFg();
      if (fg->queued)
         fg->queued--;
      unlockFg();
   }
   if (result != VK_SUCCESS) {
      LeaveCriticalSection(&swapchain->lock);
      logLine("   present: submit failed (%d)", result);
      return result;
   }

   if (swapchain->pacer) {
      /* The generated frame now, the real one half a frame interval later */
      const LONGLONG delay = generate ? (LONGLONG)(swapchain->interval * 0.5) : 0;
      const LONGLONG maxDelay = swapchain->frequency / 20; /* 50 ms */
      const LONGLONG start = now();
      queuePacedPresent(swapchain, a, frame->done[0], start, slotIndex, generate ? 0 : swapchain->presents);
      if (generate) {
         queuePacedPresent(swapchain, b, frame->done[1], start + (delay < maxDelay ? delay : maxDelay), slotIndex,
                           swapchain->presents);
         swapchain->gapSum += (double)(delay < maxDelay ? delay : maxDelay) * 1000.0 / swapchain->frequency;
         swapchain->gaps++;
      }
      status = worse(status, swapchain->status);
   } else {
      VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &frame->done[0], 1, &swapchain->real,
                                  &a, NULL};
      status = worse(status, vk.vkQueuePresentKHR(queue, &present));
      swapchain->presentedFrames++;
      if (generate) {
         present.pWaitSemaphores = &frame->done[1];
         present.pImageIndices = &b;
         status = worse(status, vk.vkQueuePresentKHR(queue, &present));
         swapchain->presentedFrames++;
      }
   }
   if ((swapchain->presents % 600 == 0 || swapchain->presents == 30) && swapchain->gaps)
      logLine("   swapchain %u: game presents every %.1f ms, real frames paced %.1f ms after generated ones",
              swapchain->header.id, swapchain->interval * 1000.0 / swapchain->frequency,
              swapchain->gapSum / swapchain->gaps);
   if (status != VK_SUCCESS)
      swapchain->status = status;
   if (presentInfo->pResults)
      presentInfo->pResults[0] = status;
   if (logThis || swapchain->presents % 1800 == 0)
      logLine("   present %llu: image %u -> real %u%s%u, %s, %s, status %d", (unsigned long long)swapchain->presents, r,
              a, generate ? " (generated) + " : "", generate ? b : 0, generate ? "frame generation" : "no generation",
              fg && fg->presentCallback ? "game's present callback" : "copy", status);
   LeaveCriticalSection(&swapchain->lock);
   return status;
}

static void setHdrMetadata(VkDevice device, uint32_t count, const VkSwapchainKHR *handles,
                           const VkHdrMetadataEXT *metadata)
{
   if (!vk.vkSetHdrMetadataEXT)
      return;
   for (uint32_t i = 0; i < count; i++) {
      Swapchain *swapchain = fromHandle(handles[i]);
      VkSwapchainKHR real = swapchain ? swapchain->real : handles[i];
      if (real)
         vk.vkSetHdrMetadataEXT(device, 1, &real, &metadata[i]);
   }
}

static uint64_t getLastPresentCount(VkSwapchainKHR handle)
{
   Swapchain *swapchain = fromHandle(handle);
   return swapchain ? swapchain->presentedFrames : 0;
}
#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* Contexts */

#ifndef KKFFX_DX12
static ffxReturnCode_t swapchainCreate(ffxContext *context, const struct ffxCreateContextDescFrameGenerationSwapChainVK *desc)
{
   VkSwapchainKHR old = desc->swapchain ? *desc->swapchain : VK_NULL_HANDLE;
   logLine("   frame generation swapchain: game swapchain %p, %ux%u format %d, %u images, present mode %d, game queue "
           "%p/%u (submit %p), present %p/%u, async %p/%u, acquire %p/%u", (void *)old,
           desc->createInfo.imageExtent.width, desc->createInfo.imageExtent.height, desc->createInfo.imageFormat,
           desc->createInfo.minImageCount, desc->createInfo.presentMode, (void *)desc->gameQueue.queue,
           desc->gameQueue.familyIndex, (void *)desc->gameQueue.submitFunc, (void *)desc->presentQueue.queue,
           desc->presentQueue.familyIndex, (void *)desc->asyncComputeQueue.queue, desc->asyncComputeQueue.familyIndex,
           (void *)desc->imageAcquireQueue.queue, desc->imageAcquireQueue.familyIndex);
   if (!desc->swapchain || !desc->device || !desc->gameQueue.queue)
      return FFX_API_RETURN_ERROR_PARAMETER;
   if (!vkInit(desc->device, desc->physicalDevice, NULL) || !vk.vkCreateSwapchainKHR)
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   Swapchain *swapchain = calloc(1, sizeof(*swapchain));
   if (!swapchain)
      return FFX_API_RETURN_ERROR_MEMORY;
   swapchain->header = (ContextHeader){KKFFX_CONTEXT_MAGIC, contextSwapchain, (uint32_t)InterlockedIncrement(&nextId)};
   swapchain->magic = SWAPCHAIN_MAGIC;
   swapchain->device = desc->device;
   swapchain->allocator = desc->allocator;
   swapchain->gameQueue = desc->gameQueue;
   swapchain->presentQueue = desc->presentQueue.queue ? desc->presentQueue : desc->gameQueue;
   InitializeCriticalSection(&swapchain->lock);
   InitializeCriticalSection(&swapchain->realLock);
   InitializeSRWLock(&swapchain->pacerLock);
   InitializeConditionVariable(&swapchain->pacerChanged);
   VkResult result = build(swapchain, &desc->createInfo, old, FALSE);
   if (result == VK_SUCCESS && !makeFrames(swapchain))
      result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (result != VK_SUCCESS) {
      logLine("   frame generation swapchain failed: %d", result);
      teardown(swapchain);
      DeleteCriticalSection(&swapchain->lock);
      DeleteCriticalSection(&swapchain->realLock);
      free(swapchain);
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   }
   startPacer(swapchain);
   *desc->swapchain = toHandle(swapchain);
   lockFg();
   lastSwapchain = swapchain;
   unlockFg();
   *context = swapchain;
   logLine("   swapchain context %u: handle %p", swapchain->header.id, (void *)swapchain);
   return FFX_API_RETURN_OK;
}
#endif

ffxReturnCode_t frameGenerationCreate(ffxContext *context, const ffxCreateContextDescHeader *desc)
{
#ifdef KKFFX_DX12
   for (const ffxApiHeader *h = desc; h; h = nextDesc(h)) {
      if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12 ||
          h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12 ||
          h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12)
         return swapChainD3D12Create(context, desc);
   }
   const struct ffxCreateContextDescFrameGeneration *create = NULL;
   const struct ffxCreateBackendDX12Desc *backend = NULL;
   for (const ffxApiHeader *h = desc; h; h = nextDesc(h)) {
      if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION)
         create = (const void *)h;
      else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12)
         backend = (const void *)h;
   }
   if (!create)
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   logLine("   frame generation: flags 0x%x, display %ux%u, max render %ux%u, back buffer format %u, D3D12 device %p",
           create->flags, create->displaySize.width, create->displaySize.height, create->maxRenderSize.width,
           create->maxRenderSize.height, create->backBufferFormat, backend ? (void *)backend->device : NULL);
   /* As on Vulkan, a context without a backend description works on the device the provider already has */
   if (backend && (!dx12Open(backend->device) || !vkInit(kkv.vkDevice, kkv.physicalDevice, NULL)))
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
#else
   for (const ffxApiHeader *h = desc; h; h = nextDesc(h)) {
      if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK)
         return swapchainCreate(context, (const void *)h);
   }
   const struct ffxCreateContextDescFrameGeneration *create = NULL;
   VkDevice device = VK_NULL_HANDLE;
   VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
   PFN_vkGetDeviceProcAddr gdpa = NULL;
   for (const ffxApiHeader *h = desc; h; h = nextDesc(h)) {
      if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION) {
         create = (const void *)h;
      } else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK) {
         const struct ffxCreateBackendVKDesc *backend = (const void *)h;
         device = backend->deviceContext.vkDevice;
         physicalDevice = backend->deviceContext.vkPhysicalDevice;
         gdpa = backend->deviceContext.vkDeviceProcAddr;
      } else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED) {
         /* FSR 3.1.4 games (DOOM: The Dark Ages) chain the older description */
         const struct ffxCreateBackendVKDesc_DEPRECATED *backend = (const void *)h;
         device = backend->vkDevice;
         physicalDevice = backend->vkPhysicalDevice;
         gdpa = backend->vkDeviceProcAddr;
      }
   }
   if (!create)
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   logLine("   frame generation: flags 0x%x, display %ux%u, max render %ux%u, back buffer format %u, device %p",
           create->flags, create->displaySize.width, create->displaySize.height, create->maxRenderSize.width,
           create->maxRenderSize.height, create->backBufferFormat, (void *)device);
   if (device && !vkInit(device, physicalDevice, gdpa))
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
#endif
   if (!vk.ready || !ensureFunction(KK_MFX_FUNCTION_INTERPOLATE, &vk.interpolateFunction))
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   FrameGeneration *fg = calloc(1, sizeof(*fg));
   if (!fg)
      return FFX_API_RETURN_ERROR_MEMORY;
   fg->header = (ContextHeader){KKFFX_CONTEXT_MAGIC, contextFrameGeneration, (uint32_t)InterlockedIncrement(&nextId)};
   fg->createFlags = create->flags;
   fg->displaySize = create->displaySize;
   fg->maxRenderSize = create->maxRenderSize;
   fg->backBufferFormat = create->backBufferFormat;
#ifdef KKFFX_DX12
   lockFg();
   fg->nextLive = liveFrameGenerations;
   liveFrameGenerations = fg;
   unlockFg();
#endif
   *context = fg;
   logLine("   frame generation context %u: MetalFX frame interpolation", fg->header.id);
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t frameGenerationDestroy(ContextHeader *context)
{
#ifdef KKFFX_DX12
   if (context->kind == contextSwapchain)
      return swapChainD3D12Destroy(context);
   FrameGeneration *fg = (FrameGeneration *)context;
   lockFg();
   /* A reference keeps the swapchain while it's detached: the game may release its last one meanwhile. One whose
    * last reference just went is waiting for its GPU work in teardown, and forgets us (frameGenerationDetach, which
    * finds us in the live list) once that's done: our copies are released after that. */
   while (fg->swapchain && !swapChainD3D12Ref(fg->swapchain)) {
      unlockFg();
      Sleep(1);
      lockFg();
   }
   for (FrameGeneration **link = &liveFrameGenerations; *link; link = &(*link)->nextLive)
      if (*link == fg) {
         *link = fg->nextLive;
         break;
      }
   SwapChainD3D12 *swapchain = fg->swapchain;
   fg->swapchain = NULL;
   unlockFg();
   /* The swapchain may still present with this context's state; its presents' GPU work reads the copies */
   if (swapchain) {
      swapChainD3D12Detach(swapchain, fg);
      swapChainD3D12WaitIdle(swapchain);
      swapChainD3D12Unref(swapchain);
   }
   for (unsigned i = 0; i < prepareSlots; i++) {
      if (fg->slots[i].depth)
         fg->slots[i].depth->lpVtbl->Release(fg->slots[i].depth);
      if (fg->slots[i].motion)
         fg->slots[i].motion->lpVtbl->Release(fg->slots[i].motion);
   }
   for (unsigned i = 0; i < graveyardSize; i++)
      if (fg->graveyard[i].resource)
         fg->graveyard[i].resource->lpVtbl->Release(fg->graveyard[i].resource);
   fg->header.magic = 0;
   free(fg);
   return FFX_API_RETURN_OK;
#else
   if (context->kind == contextSwapchain) {
      Swapchain *swapchain = (Swapchain *)context;
      EnterCriticalSection(&swapchain->lock);
      teardown(swapchain);
      stopPacer(swapchain);
      LeaveCriticalSection(&swapchain->lock);
      lockFg();
      if (lastSwapchain == swapchain)
         lastSwapchain = NULL;
      if (swapchain->frameGeneration && swapchain->frameGeneration->swapchain == swapchain)
         swapchain->frameGeneration->swapchain = NULL;
      unlockFg();
      DeleteCriticalSection(&swapchain->lock);
      DeleteCriticalSection(&swapchain->realLock);
      swapchain->magic = 0;
      swapchain->header.magic = 0;
      free(swapchain);
      return FFX_API_RETURN_OK;
   }
   FrameGeneration *fg = (FrameGeneration *)context;
   lockFg();
   Swapchain *swapchain = fg->swapchain;
   unlockFg();
   /* The swapchain may still present with this context's state */
   if (swapchain) {
      EnterCriticalSection(&swapchain->lock);
      swapchain->frameGeneration = NULL;
      LeaveCriticalSection(&swapchain->lock);
   }
   vk.vkDeviceWaitIdle(vk.device);
   for (unsigned i = 0; i < prepareSlots; i++) {
      destroyImage(&fg->slots[i].depth, &fg->slots[i].depthMemory);
      destroyImage(&fg->slots[i].motion, &fg->slots[i].motionMemory);
   }
   for (unsigned i = 0; i < graveyardSize; i++)
      destroyImage(&fg->graveyard[i].image, &fg->graveyard[i].memory);
   fg->header.magic = 0;
   free(fg);
   return FFX_API_RETURN_OK;
#endif
}

ffxReturnCode_t frameGenerationConfigure(ContextHeader *context, const ffxConfigureDescHeader *desc)
{
#ifdef KKFFX_DX12
   if (context->kind == contextSwapchain)
      return swapChainD3D12Configure(context, desc);
#else
   if (context->kind == contextSwapchain) {
      Swapchain *swapchain = (Swapchain *)context;
      switch (desc->type) {
      case FFX_API_CONFIGURE_DESC_TYPE_FGSWAPCHAIN_REGISTERUIRESOURCE_VK: {
         const struct ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceVK *ui = (const void *)desc;
         static LONG logCount;
         if (logThrottled(&logCount) && ui->uiResource.resource)
            logLine("   swapchain %u: UI resource %p %ux%u, flags 0x%x%s", swapchain->header.id, ui->uiResource.resource,
                    ui->uiResource.description.width, ui->uiResource.description.height, ui->flags,
                    swapchain->frameGeneration && swapchain->frameGeneration->presentCallback
                       ? ""
                       : " (no present callback: the UI isn't composited)");
         EnterCriticalSection(&swapchain->lock);
         swapchain->ui = ui->uiResource;
         swapchain->uiFlags = ui->flags;
         LeaveCriticalSection(&swapchain->lock);
         return FFX_API_RETURN_OK;
      }
      case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_VK:
         return FFX_API_RETURN_OK;
      default:
         return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
      }
   }
#endif
   FrameGeneration *fg = (FrameGeneration *)context;
   switch (desc->type) {
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION: {
      const struct ffxConfigureDescFrameGeneration *config = (const void *)desc;
#ifdef KKFFX_DX12
      /* An IDXGISwapChain* of any version: our QueryInterface hands out the same pointer for all of them */
      SwapChainD3D12 *swapchain = swapChainD3D12From(config->swapChain);
#else
      Swapchain *swapchain = fromHandle((VkSwapchainKHR)(uintptr_t)config->swapChain);
#endif
      static LONG logCount;
      static BOOL lastEnabled = 2;
      if (logThrottled(&logCount) || lastEnabled != config->frameGenerationEnabled)
         logLine("   frame generation %u: %s, swapchain %p%s, present callback %p, frame generation callback %p, "
                 "HUD-less %p, flags 0x%x, only generated %d, frame %llu", fg->header.id,
                 config->frameGenerationEnabled ? "on" : "off", config->swapChain, swapchain ? "" : " (not ours)",
                 (void *)config->presentCallback, (void *)config->frameGenerationCallback,
                 config->HUDLessColor.resource, config->flags, config->onlyPresentGenerated,
                 (unsigned long long)config->frameID);
      lastEnabled = config->frameGenerationEnabled;
      lockFg();
      fg->enabled = config->frameGenerationEnabled;
      fg->onlyPresentGenerated = config->onlyPresentGenerated;
      fg->presentCallback = config->presentCallback;
      fg->presentCallbackContext = config->presentCallbackUserContext;
      fg->frameGenerationCallback = config->frameGenerationCallback;
      fg->frameGenerationCallbackContext = config->frameGenerationCallbackUserContext;
      fg->configuredFrameID = config->frameID;
      fg->hudless = config->HUDLessColor;
#ifdef KKFFX_DX12
      SwapChainD3D12 *previous = fg->swapchain;
      fg->swapchain = swapchain;
      /* The game holds the new one for this call; the previous one may be on its way out */
      if (previous && (previous == swapchain || !swapChainD3D12Ref(previous)))
         previous = NULL;
      unlockFg();
      if (swapchain)
         swapChainD3D12Attach(swapchain, fg);
      if (previous) {
         swapChainD3D12Detach(previous, fg);
         swapChainD3D12Unref(previous);
      }
#else
      Swapchain *previous = fg->swapchain;
      fg->swapchain = swapchain;
      unlockFg();
      if (swapchain && swapchain->frameGeneration != fg) {
         EnterCriticalSection(&swapchain->lock);
         swapchain->frameGeneration = fg;
         LeaveCriticalSection(&swapchain->lock);
      }
      if (previous && previous != swapchain) {
         EnterCriticalSection(&previous->lock);
         if (previous->frameGeneration == fg)
            previous->frameGeneration = NULL;
         LeaveCriticalSection(&previous->lock);
      }
#endif
      return FFX_API_RETURN_OK;
   }
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_KEYVALUE:
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_REGISTERDISTORTIONRESOURCE:
      return FFX_API_RETURN_OK;
   default:
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   }
}

ffxReturnCode_t frameGenerationQuery(ContextHeader *context, ffxQueryDescHeader *desc)
{
   switch (desc->type) {
#ifdef KKFFX_DX12
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONCOMMANDLIST_DX12:
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12:
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12:
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12_V2:
      return swapChainD3D12Query(context, desc);
#else
   case FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK: {
      struct ffxQueryDescSwapchainReplacementFunctionsVK *functions = (void *)desc;
      functions->pOutCreateSwapchainFFXAPI = createSwapchainFFX;
      functions->pOutDestroySwapchainFFXAPI = destroySwapchainFFX;
      functions->pOutGetSwapchainImagesKHR = getSwapchainImages;
      functions->pOutAcquireNextImageKHR = acquireNextImage;
      functions->pOutQueuePresentKHR = queuePresent;
      functions->pOutSetHdrMetadataEXT = setHdrMetadata;
      functions->pOutGetLastPresentCountFFXAPI = getLastPresentCount;
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_INTERPOLATIONTEXTURE_VK: {
      struct ffxQueryDescFrameGenerationSwapChainInterpolationTextureVK *query = (void *)desc;
      Swapchain *swapchain = context && context->kind == contextSwapchain ? (Swapchain *)context : lastSwapchain;
      if (!swapchain || !query->pOutTexture)
         return FFX_API_RETURN_ERROR_PARAMETER;
      *query->pOutTexture = resourceFromImage(swapchain->generated, swapchain->format, swapchain->extent.width,
                                              swapchain->extent.height, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
      return FFX_API_RETURN_OK;
   }
#endif
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE: {
      struct ffxQueryDescFrameGenerationGetGPUMemoryUsage *query = (void *)desc;
      if (query->gpuMemoryUsageFrameGeneration)
         *query->gpuMemoryUsageFrameGeneration = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2: {
      struct ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 *query = (void *)desc;
      if (query->gpuMemoryUsageFrameGeneration)
         *query->gpuMemoryUsageFrameGeneration = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
#ifndef KKFFX_DX12
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_VK: {
      struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageVK *query = (void *)desc;
      if (query->gpuMemoryUsageFrameGenerationSwapchain)
         *query->gpuMemoryUsageFrameGenerationSwapchain = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_VK_V2: {
      struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageVKV2 *query = (void *)desc;
      if (query->gpuMemoryUsageFrameGenerationSwapchain)
         *query->gpuMemoryUsageFrameGenerationSwapchain = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
#endif
   default:
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   }
}

static ffxReturnCode_t frameGenerationDispatchImpl(ContextHeader *context, const ffxDispatchDescHeader *desc)
{
#ifdef KKFFX_DX12
   if (context->kind == contextSwapchain)
      return swapChainD3D12Dispatch(context, desc);
#else
   if (context->kind == contextSwapchain) {
      if (desc->type != FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK)
         return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
      Swapchain *swapchain = (Swapchain *)context;
      EnterCriticalSection(&swapchain->lock);
      drainPacer(swapchain);
      for (unsigned i = 0; i < frameSlots; i++)
         if (swapchain->frames[i].fence) {
            VkResult r;
            while ((r = vk.vkWaitForFences(swapchain->device, 1, &swapchain->frames[i].fence, VK_TRUE,
                                           1000000000ull)) == VK_TIMEOUT && envFlag("KK_FFX_TIMING", FALSE))
               logLine("   timing: wait for presents: slot %u fence (serial %llu, presents %llu, status %d) not "
                       "signalled after 1 s", i, (unsigned long long)swapchain->frames[i].serial,
                       (unsigned long long)swapchain->presents, vk.vkGetFenceStatus(swapchain->device,
                                                                                    swapchain->frames[i].fence));
         }
      LeaveCriticalSection(&swapchain->lock);
      return FFX_API_RETURN_OK;
   }
#endif
   FrameGeneration *fg = (FrameGeneration *)context;
   switch (desc->type) {
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2:
      return prepare(fg, (const void *)desc, TRUE);
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE: {
      /* The old layout matches V2 up to the resources, with an unused reset */
      const struct ffxDispatchDescFrameGenerationPrepare *old = (const void *)desc;
      struct ffxDispatchDescFrameGenerationPrepareV2 v2 = {
         .header = old->header,
         .frameID = old->frameID,
         .flags = old->flags,
         .commandList = old->commandList,
         .renderSize = old->renderSize,
         .jitterOffset = old->jitterOffset,
         .motionVectorScale = old->motionVectorScale,
         .frameTimeDelta = old->frameTimeDelta,
         .cameraNear = old->cameraNear,
         .cameraFar = old->cameraFar,
         .cameraFovAngleVertical = old->cameraFovAngleVertical,
         .viewSpaceToMetersFactor = old->viewSpaceToMetersFactor,
         .depth = old->depth,
         .motionVectors = old->motionVectors,
      };
      return prepare(fg, &v2, FALSE);
   }
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION:
      return interpolate(fg, (const void *)desc);
   default:
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   }
}

/* KK_FFX_TIMING: a timeline of the game's calls around presents 10 to 13 */
static volatile LONG tracedPresents;
static BOOL tracing(void)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = envFlag("KK_FFX_TIMING", FALSE);
   return enabled && tracedPresents >= 10 && tracedPresents < 14;
}

#ifndef KKFFX_DX12
static VkResult acquireNextImage(VkDevice device, VkSwapchainKHR handle, uint64_t timeout, VkSemaphore semaphore,
                                 VkFence fence, uint32_t *index)
{
   if (tracing())
      logLine("   trace: acquire enter");
   const VkResult result = acquireNextImageImpl(device, handle, timeout, semaphore, fence, index);
   if (tracing())
      logLine("   trace: acquire exit (%u)", *index);
   return result;
}

static VkResult queuePresent(VkQueue queue, const VkPresentInfoKHR *presentInfo)
{
   InterlockedIncrement(&tracedPresents);
   if (tracing())
      logLine("   trace: present enter");
   const VkResult result = queuePresentImpl(queue, presentInfo);
   if (tracing())
      logLine("   trace: present exit");
   return result;
}
#endif

ffxReturnCode_t frameGenerationDispatch(ContextHeader *context, const ffxDispatchDescHeader *desc)
{
   if (tracing())
      logLine("   trace: dispatch 0x%x enter", (unsigned)desc->type);
   const ffxReturnCode_t result = frameGenerationDispatchImpl(context, desc);
   if (tracing())
      logLine("   trace: dispatch 0x%x exit", (unsigned)desc->type);
   return result;
}

#ifdef KKFFX_DX12
/* ------------------------------------------------------------------------------------------------------------ */
/* For the D3D12 swapchain's presents (ffxSwapChainD3D12.c), with its lock held */

/* Frame generation for this present: on, a prepare waiting for it, and the interpolator there. The game's present
 * callback is handed out either way: a present without generation still goes through it. */
BOOL frameGenerationBegin(FrameGeneration *fg, FrameGenerationPresent *present)
{
   lockFg();
   BOOL generate = fg->enabled && fg->queued && !envFlag("KK_FFX_FG_OFF", FALSE);
   if (fg->queued)
      present->frameID = oldestPrepared(fg)->frameID;
   present->presentCallback = fg->presentCallback;
   present->presentCallbackContext = fg->presentCallbackContext;
   unlockFg();
   if (generate && !ensureFunction(KK_MFX_FUNCTION_INTERPOLATE, &vk.interpolateFunction))
      generate = FALSE;
   return generate;
}

/* The game's frame generation callback when it set one (it hands the dispatch back to us), else ours */
ffxReturnCode_t frameGenerationGenerate(FrameGeneration *fg, struct ffxDispatchDescFrameGeneration *dispatch)
{
   lockFg();
   const FfxApiFrameGenerationDispatchFunc callback = fg->frameGenerationCallback;
   void *callbackContext = fg->frameGenerationCallbackContext;
   unlockFg();
   return callback ? callback(dispatch, callbackContext) : interpolate(fg, dispatch);
}

/* The present used its prepared frame (or let it go) */
void frameGenerationEnd(FrameGeneration *fg)
{
   lockFg();
   if (fg->queued)
      fg->queued--;
   unlockFg();
}

LONG frameGenerationInterpolations(FrameGeneration *fg)
{
   return InterlockedCompareExchange(&fg->interpolations, 0, 0);
}

void frameGenerationDetach(FrameGeneration *fg, SwapChainD3D12 *swapchain)
{
   lockFg();
   for (FrameGeneration *live = liveFrameGenerations; live; live = live->nextLive)
      if ((!fg || live == fg) && live->swapchain == swapchain)
         live->swapchain = NULL;
   unlockFg();
}
#endif
