/*
 * crispier-ffx frame generation swapchain for D3D12 (amd_fidelityfx_dx12.dll only): FSR 3.1's DX12 frame generation
 * swapchain (dx12/ffx_api_framegeneration_dx12.h) as a proxy IDXGISwapChain4 over the real one (DXVK's dxgi over
 * vkd3d-proton's swapchain).
 *
 * The game renders into replacement back buffers (what our GetBuffer hands out), so the index it sees advances once
 * per Present however many real presents a frame takes. Each Present records one command list on the game's queue:
 * with frame generation, the frame generated between the previous frame and this one goes into one real buffer and
 * this frame into the next, through the game's present callback when it set one, and both are presented in that
 * order; without it (disabled, or no prepare for the frame), the frame is copied into one real buffer. vkd3d queues
 * its present work behind our list on the same queue, so no fence sits between them.
 *
 * Presents with a generated frame are forced to sync interval 1 without tearing (KK_FFX_KEEP_PRESENT_MODE=1 keeps the
 * game's); the others are the game's own. With KK_FFX_PACING=1, a swapchain we create gets a queue of its own and a
 * presenter thread that shows the real frame half a frame interval after the generated one, as on Vulkan; a wrapped
 * swapchain can't (its queue is the game's), and an exclusive fullscreen one presents both at once (DXVK leaves
 * fullscreen from inside a present, which would wait for the game's window thread).
 *
 * A UI resource registered without a present callback is blended over every presented frame, as AMD's swapchain does
 * (ffxUiCompositeD3D12.hlsl; KK_FFX_UI_COMPOSE=0 leaves it out).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h> /* this file defines the IIDs the provider uses */
#define COBJMACROS
#define WIDL_C_INLINE_WRAPPERS
#define CONST_VTABLE /* our vtable is const */
#include "kkffx.h"
#include "ffxUiCompositeD3D12.h"

#include <stdlib.h>
#include <string.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

/* dx12/ffx_api_framegeneration_dx12.h's descriptions, field for field */
struct ffxCreateContextDescFrameGenerationSwapChainWrapDX12 {
   ffxCreateContextDescHeader header;
   IDXGISwapChain4 **swapchain; /* in: the game's; out: the proxy (the game's reference is taken over) */
   ID3D12CommandQueue *gameQueue;
};
struct ffxCreateContextDescFrameGenerationSwapChainNewDX12 {
   ffxCreateContextDescHeader header;
   IDXGISwapChain4 **swapchain; /* out */
   DXGI_SWAP_CHAIN_DESC *desc;
   IDXGIFactory *dxgiFactory;
   ID3D12CommandQueue *gameQueue;
};
struct ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 {
   ffxCreateContextDescHeader header;
   IDXGISwapChain4 **swapchain; /* out */
   HWND hwnd;
   DXGI_SWAP_CHAIN_DESC1 *desc;
   DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreenDesc; /* may be NULL */
   IDXGIFactory *dxgiFactory;
   ID3D12CommandQueue *gameQueue;
};
struct ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 {
   ffxConfigureDescHeader header;
   struct FfxApiResource uiResource; /* may be empty */
   uint32_t flags;                   /* FfxApiUiCompositionFlags */
};
struct ffxQueryDescFrameGenerationSwapChainInterpolationCommandListDX12 {
   ffxQueryDescHeader header;
   void **pOutCommandList; /* ID3D12GraphicsCommandList * */
};
struct ffxQueryDescFrameGenerationSwapChainInterpolationTextureDX12 {
   ffxQueryDescHeader header;
   struct FfxApiResource *pOutTexture;
};
struct ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 {
   ffxDispatchDescHeader header;
};
struct ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 {
   ffxConfigureDescHeader header;
   uint64_t key; /* FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_*: the Vulkan header's values are the same */
   uint64_t u64;
   void *ptr;
};
struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12 {
   ffxQueryDescHeader header;
   struct FfxApiEffectMemoryUsage *gpuMemoryUsageFrameGenerationSwapchain;
};
struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12V2 {
   ffxQueryDescHeader header;
   void *device;
   struct FfxApiDimensions2D displaySize;
   uint32_t backBufferFormat;
   uint32_t backBufferCount;
   struct FfxApiDimensions2D uiResourceSize;
   uint32_t uiResourceFormat;
   uint32_t flags;
   struct FfxApiEffectMemoryUsage *gpuMemoryUsageFrameGenerationSwapchain;
};

enum { maxBuffers = DXGI_MAX_SWAP_CHAIN_BUFFERS, frameSlots = 3, pacerJobs = 4, maxDirtyRects = 16 };

/* A real present for the presenter thread, with a copy of its parameters */
typedef struct PacedPresent {
   UINT interval, flags;
   BOOL one, hasParameters; /* Present1, and its parameters */
   DXGI_PRESENT_PARAMETERS parameters;
   RECT dirtyRects[maxDirtyRects], scrollRect;
   POINT scrollOffset;
   LONGLONG due; /* QueryPerformanceCounter ticks */
} PacedPresent;

struct SwapChainD3D12 {
   IDXGISwapChain4 iface;  /* first: what games hold */
   ContextHeader header;   /* the ffx context (contextSwapchain): *context = &header */
   volatile LONG refs;     /* COM references, the context's one included */
   const char *kind;       /* how it was made, for the log */
   IDXGISwapChain4 *real;  /* DXVK's swapchain over vkd3d-proton's; ours to release */
   ID3D12Device *device;
   ID3D12CommandQueue *gameQueue;    /* where our lists run, without pacing */
   ID3D12CommandQueue *presentQueue; /* the real swapchain's queue */
   ID3D12CommandQueue *ownQueue;     /* KK_FFX_PACING: made for the real swapchain, our lists run there too */
   DXGI_SWAP_CHAIN_DESC1 desc;       /* the real one's, refreshed on ResizeBuffers */
   /* What the game renders into (GetBuffer), and which one is current */
   UINT count, current;
   UINT resizes; /* ResizeBuffers calls that rebuilt the buffers: one may run inside our own Present */
   ID3D12Resource *buffers[maxBuffers];
   ID3D12Resource *realBuffers[maxBuffers]; /* our references to the real ones, dropped around ResizeBuffers */
   /* The generated frame */
   ID3D12Resource *generated;
   D3D12_RESOURCE_STATES generatedState; /* UNORDERED_ACCESS, or COMMON when the format has no typed UAV */
   /* Our recording: one list, an allocator per frame slot, one fence signalled after each list */
   ID3D12GraphicsCommandList *list;
   ID3D12CommandAllocator *allocators[frameSlots];
   UINT64 slotValue[frameSlots];
   ID3D12Fence *fence;
   UINT64 fenceValue, previousListValue;
   HANDLE fenceEvent;
   uint64_t lists;    /* lists opened */
   unsigned openSlot;
   BOOL listOpen;     /* reset ahead of the present */
   BOOL listQueried;  /* ... by the interpolation command list query, which may have recorded generation into it */
   LONG queriedInterpolations;
   ID3D12Fence *gameFence; /* KK_FFX_PACING: the game's frame done on its queue, before our list on ours */
   UINT64 gameFenceValue;
   /* Waiting for our GPU work, from any thread (frame generation's graveyard waits with fgLock held) */
   CRITICAL_SECTION idleLock;
   ID3D12Fence *idleFence;
   UINT64 idleValue;
   HANDLE idleEvent;
   HANDLE latency; /* the real swapchain's waitable object, when it has one (our own handle) */
   uint64_t presents, lastGenerated;
   volatile LONG64 presentedFrames; /* frames shown, real and generated */
   DXGI_COLOR_SPACE_TYPE colorSpace;
   float minMaxLuminance[2];
   struct FfxApiResource ui;
   uint32_t uiFlags;
   /* The UI resource over presented frames, without a present callback: made on first use, for one buffer format */
   ID3D12RootSignature *uiRoot;
   ID3D12PipelineState *uiPipelines[2]; /* straight alpha, premultiplied */
   DXGI_FORMAT uiFormat;
   ID3D12DescriptorHeap *uiViews, *uiTargets; /* two SRVs (shader visible) and two RTVs per frame slot */
   UINT uiViewSize, uiTargetSize;
   unsigned uiComposed; /* in the open list */
   BOOL uiFailed, uiLogged;
   BOOL presentCallback; /* the last present went through the game's present callback */
   FfxWaitCallbackFunc waitCallback;
   struct FrameGeneration *frameGeneration;
   LONG unknownInterfaces;
   CRITICAL_SECTION lock; /* recursive: the callbacks we call may query us */
   /* Frame pacing (KK_FFX_PACING=1, a queue of our own): the presenter thread makes the real presents */
   SRWLOCK pacerLock;
   CONDITION_VARIABLE pacerChanged;
   HANDLE pacer;
   BOOL stopPacer;
   PacedPresent jobs[pacerJobs];
   unsigned jobHead, jobCount;
   HRESULT pacedStatus; /* a failed paced present, reported by the next one */
   BOOL pacingHeld;     /* exclusive fullscreen: both presents made at once */
   const char *volatile pacerDoing; /* what the presenter thread is blocked in, for KK_FFX_TIMING */
   LONGLONG lastPresentCall, frequency;
   double interval; /* ticks between the game's presents, smoothed */
   double gapSum;   /* generated to real present, for the log */
   LONG gaps;
};

static const IDXGISwapChain4Vtbl proxyVtbl;
static SRWLOCK lastLock = SRWLOCK_INIT;
static SwapChainD3D12 *lastSwapchainD3D12; /* for queries without a swapchain context */

static SwapChainD3D12 *fromIface(IDXGISwapChain4 *iface)
{
   return CONTAINING_RECORD(iface, SwapChainD3D12, iface);
}

static SwapChainD3D12 *fromHeader(ContextHeader *header)
{
   return CONTAINING_RECORD(header, SwapChainD3D12, header);
}

SwapChainD3D12 *swapChainD3D12From(void *dxgiSwapChain)
{
   IDXGISwapChain4 *iface = dxgiSwapChain;
   return iface && iface->lpVtbl == &proxyVtbl ? fromIface(iface) : NULL;
}

static LONGLONG now(void)
{
   LARGE_INTEGER t;
   QueryPerformanceCounter(&t);
   return t.QuadPart;
}

static HRESULT worse(HRESULT a, HRESULT b)
{
   if (FAILED(a))
      return a;
   if (FAILED(b))
      return b;
   return a != S_OK ? a : b;
}

static void waitFence(SwapChainD3D12 *swapchain, ID3D12Fence *fence, HANDLE event, UINT64 value, const char *what)
{
   if (!value || ID3D12Fence_GetCompletedValue(fence) >= value)
      return;
   if (FAILED(ID3D12Fence_SetEventOnCompletion(fence, value, event)))
      return;
   /* Once at 5 s without KK_FFX_TIMING: a wait that never ends otherwise leaves nothing in the log */
   for (unsigned seconds = 1; WaitForSingleObject(event, 1000) == WAIT_TIMEOUT; seconds++)
      if (seconds == 5 || envFlag("KK_FFX_TIMING", FALSE))
         logLine("   timing: swapchain %u: %s: fence at %llu, waiting for %llu, not there after %u s", swapchain->header.id,
                 what, (unsigned long long)ID3D12Fence_GetCompletedValue(fence), (unsigned long long)value, seconds);
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Frame pacing */

static DWORD WINAPI pacerThread(void *parameter)
{
   SwapChainD3D12 *swapchain = parameter;
   for (;;) {
      swapchain->pacerDoing = "waiting for jobs";
      AcquireSRWLockExclusive(&swapchain->pacerLock);
      while (!swapchain->jobCount && !swapchain->stopPacer)
         SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, INFINITE, 0);
      if (!swapchain->jobCount) {
         ReleaseSRWLockExclusive(&swapchain->pacerLock);
         return 0;
      }
      PacedPresent job = swapchain->jobs[swapchain->jobHead];
      ReleaseSRWLockExclusive(&swapchain->pacerLock);

      swapchain->pacerDoing = "sleep until due";
      /* Sleep most of the way, then yield until the moment */
      for (LONGLONG left = job.due - now(); left > 0; left = job.due - now()) {
         const LONGLONG ms = left * 1000 / swapchain->frequency;
         Sleep(ms > 2 ? (DWORD)(ms - 1) : 0);
      }
      if (job.hasParameters) {
         job.parameters.pDirtyRects = job.parameters.DirtyRectsCount ? job.dirtyRects : NULL;
         job.parameters.pScrollRect = job.parameters.pScrollRect ? &job.scrollRect : NULL;
         job.parameters.pScrollOffset = job.parameters.pScrollOffset ? &job.scrollOffset : NULL;
      }
      DXGI_PRESENT_PARAMETERS none = {0};
      swapchain->pacerDoing = "Present";
      /* DXVK serializes presents on its swapchain; the game thread drains us before its next one anyway */
      const HRESULT hr = job.one ? IDXGISwapChain4_Present1(swapchain->real, job.interval, job.flags,
                                                            job.hasParameters ? &job.parameters : &none)
                                 : IDXGISwapChain4_Present(swapchain->real, job.interval, job.flags);
      /* The frame's second present made, vkd3d will release the frame latency object for it: the game waits on it
       * once a frame, so the extra count goes here (the handle lasts until teardown, which stops us first) */
      if (SUCCEEDED(hr) && swapchain->latency) {
         swapchain->pacerDoing = "frame latency object";
         static LONG logCount;
         if (WaitForSingleObject(swapchain->latency, 1000) == WAIT_TIMEOUT && logThrottled(&logCount))
            logLine("   swapchain %u: the frame latency object wasn't signalled within 1 s", swapchain->header.id);
      }
      AcquireSRWLockExclusive(&swapchain->pacerLock);
      if (FAILED(hr))
         swapchain->pacedStatus = hr;
      else if (hr != DXGI_STATUS_OCCLUDED)
         InterlockedIncrement64(&swapchain->presentedFrames);
      swapchain->jobHead = (swapchain->jobHead + 1) % pacerJobs;
      swapchain->jobCount--;
      WakeAllConditionVariable(&swapchain->pacerChanged);
      ReleaseSRWLockExclusive(&swapchain->pacerLock);
   }
}

static void queuePacedPresent(SwapChainD3D12 *swapchain, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS *params,
                              BOOL one, LONGLONG due)
{
   AcquireSRWLockExclusive(&swapchain->pacerLock);
   while (swapchain->jobCount == pacerJobs)
      SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, INFINITE, 0);
   PacedPresent *job = &swapchain->jobs[(swapchain->jobHead + swapchain->jobCount) % pacerJobs];
   memset(job, 0, sizeof(*job));
   job->interval = interval;
   job->flags = flags;
   job->one = one;
   job->due = due;
   if (one && params) {
      job->hasParameters = TRUE;
      job->parameters = *params;
      job->parameters.DirtyRectsCount = params->pDirtyRects ? MIN(params->DirtyRectsCount, maxDirtyRects) : 0;
      if (job->parameters.DirtyRectsCount)
         memcpy(job->dirtyRects, params->pDirtyRects, job->parameters.DirtyRectsCount * sizeof(RECT));
      if (params->pScrollRect)
         job->scrollRect = *params->pScrollRect;
      if (params->pScrollOffset)
         job->scrollOffset = *params->pScrollOffset;
   }
   swapchain->jobCount++;
   WakeAllConditionVariable(&swapchain->pacerChanged);
   ReleaseSRWLockExclusive(&swapchain->pacerLock);
}

/* The presenter thread's presents all issued; their status for the next present */
static HRESULT drainPacer(SwapChainD3D12 *swapchain)
{
   AcquireSRWLockExclusive(&swapchain->pacerLock);
   while (swapchain->jobCount)
      if (!SleepConditionVariableSRW(&swapchain->pacerChanged, &swapchain->pacerLock, 1000, 0) &&
          envFlag("KK_FFX_TIMING", FALSE))
         logLine("   timing: draining, %u presents left (due in %.1f ms), presenter in %s", swapchain->jobCount,
                 (double)(swapchain->jobs[swapchain->jobHead].due - now()) * 1000.0 / swapchain->frequency,
                 swapchain->pacerDoing ? swapchain->pacerDoing : "?");
   const HRESULT status = swapchain->pacedStatus;
   swapchain->pacedStatus = S_OK;
   ReleaseSRWLockExclusive(&swapchain->pacerLock);
   return status;
}

static void startPacer(SwapChainD3D12 *swapchain, BOOL wrapped)
{
   if (!swapchain->ownQueue) {
      logLine("   swapchain %u: frame pacing off (%s)", swapchain->header.id,
              wrapped ? "no present queue of its own" : "KK_FFX_PACING=1 turns it on");
      return;
   }
   swapchain->pacer = CreateThread(NULL, 0, pacerThread, swapchain, 0, NULL);
   logLine("   swapchain %u: frame pacing on its own present queue %p%s", swapchain->header.id,
           (void *)swapchain->ownQueue, swapchain->pacer ? "" : " (no thread: off)");
}

/* As on Vulkan: a thread presenting can be killed holding Wine or driver locks when the process exits */
static void stopPacer(SwapChainD3D12 *swapchain)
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

/* ------------------------------------------------------------------------------------------------------------ */
/* Buffers and recording */

void swapChainD3D12WaitIdle(SwapChainD3D12 *swapchain)
{
   EnterCriticalSection(&swapchain->idleLock);
   const UINT64 value = ++swapchain->idleValue;
   /* After our lists (the present queue waits for them) and vkd3d's queued presents (its queue thread keeps order) */
   if (SUCCEEDED(ID3D12CommandQueue_Signal(swapchain->presentQueue, swapchain->idleFence, value)))
      waitFence(swapchain, swapchain->idleFence, swapchain->idleEvent, value, "idle");
   LeaveCriticalSection(&swapchain->idleLock);
}

static void releaseBuffers(SwapChainD3D12 *swapchain)
{
   for (UINT i = 0; i < maxBuffers; i++) {
      if (swapchain->buffers[i])
         ID3D12Resource_Release(swapchain->buffers[i]);
      if (swapchain->realBuffers[i])
         ID3D12Resource_Release(swapchain->realBuffers[i]);
      swapchain->buffers[i] = swapchain->realBuffers[i] = NULL;
   }
   if (swapchain->generated)
      ID3D12Resource_Release(swapchain->generated);
   swapchain->generated = NULL;
   swapchain->count = 0;
}

static void releaseUiComposition(SwapChainD3D12 *swapchain)
{
   for (unsigned i = 0; i < 2; i++) {
      if (swapchain->uiPipelines[i])
         ID3D12PipelineState_Release(swapchain->uiPipelines[i]);
      swapchain->uiPipelines[i] = NULL;
   }
   if (swapchain->uiRoot)
      ID3D12RootSignature_Release(swapchain->uiRoot);
   if (swapchain->uiViews)
      ID3D12DescriptorHeap_Release(swapchain->uiViews);
   if (swapchain->uiTargets)
      ID3D12DescriptorHeap_Release(swapchain->uiTargets);
   swapchain->uiRoot = NULL;
   swapchain->uiViews = swapchain->uiTargets = NULL;
}

static HRESULT makeBuffer(SwapChainD3D12 *swapchain, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                          ID3D12Resource **buffer)
{
   const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                       D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
   const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                                     swapchain->desc.Width, swapchain->desc.Height, 1, 1, swapchain->desc.Format, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
   return ID3D12Device_CreateCommittedResource(swapchain->device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
                                               &IID_ID3D12Resource, (void **)buffer);
}

/* The game's buffers, made as vkd3d makes its own (dxgi_vk_swap_chain_allocate_user_buffer), so they're treated
 * alike down to sRGB render target views of UNORM buffers; the generated frame's; our references to the real ones */
static HRESULT makeBuffers(SwapChainD3D12 *swapchain)
{
   const UINT count = MIN(swapchain->desc.BufferCount, maxBuffers);
   BOOL uav = (swapchain->desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) != 0;
   HRESULT hr = S_OK;
   for (UINT i = 0; i < count; i++) {
      hr = makeBuffer(swapchain,
                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | (uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : 0),
                      D3D12_RESOURCE_STATE_PRESENT, &swapchain->buffers[i]);
      if (FAILED(hr) && uav) {
         logLine("   swapchain %u: no unordered access for DXGI format %d (0x%lx): buffers without it",
                 swapchain->header.id, swapchain->desc.Format, (unsigned long)hr);
         uav = FALSE;
         hr = makeBuffer(swapchain, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT,
                         &swapchain->buffers[i]);
      }
      if (FAILED(hr))
         goto fail;
   }
   /* MetalFX writes the generated frame through the image, with or without a storage view (as on Vulkan) */
   swapchain->generatedState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   hr = makeBuffer(swapchain, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &swapchain->generated);
   if (FAILED(hr)) {
      logLine("   swapchain %u: generated frame without unordered access (DXGI format %d, 0x%lx)", swapchain->header.id,
              swapchain->desc.Format, (unsigned long)hr);
      swapchain->generatedState = D3D12_RESOURCE_STATE_COMMON;
      hr = makeBuffer(swapchain, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON,
                      &swapchain->generated);
      if (FAILED(hr))
         goto fail;
   }
   for (UINT i = 0; i < count; i++) {
      hr = IDXGISwapChain4_GetBuffer(swapchain->real, i, &IID_ID3D12Resource, (void **)&swapchain->realBuffers[i]);
      if (FAILED(hr))
         goto fail;
   }
   swapchain->count = count;
   logLine("   swapchain %u: %u replacement buffers of %ux%u, DXGI format %d, usage 0x%x, flags 0x%x",
           swapchain->header.id, count, swapchain->desc.Width, swapchain->desc.Height, swapchain->desc.Format,
           (unsigned)swapchain->desc.BufferUsage, swapchain->desc.Flags);
   return S_OK;
fail:
   logLine("   swapchain %u: making its buffers failed: 0x%lx", swapchain->header.id, (unsigned long)hr);
   releaseBuffers(swapchain);
   return hr;
}

static BOOL makeCommands(SwapChainD3D12 *swapchain)
{
   ID3D12Device *device = swapchain->device;
   for (unsigned i = 0; i < frameSlots; i++)
      if (FAILED(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
                                                     (void **)&swapchain->allocators[i])))
         return FALSE;
   if (FAILED(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, swapchain->allocators[0], NULL,
                                             &IID_ID3D12GraphicsCommandList, (void **)&swapchain->list)) ||
       FAILED(ID3D12GraphicsCommandList_Close(swapchain->list)))
      return FALSE;
   if (FAILED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&swapchain->fence)) ||
       FAILED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                       (void **)&swapchain->idleFence)))
      return FALSE;
   if (swapchain->ownQueue && FAILED(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                                              (void **)&swapchain->gameFence)))
      return FALSE;
   swapchain->fenceEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
   swapchain->idleEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
   return swapchain->fenceEvent && swapchain->idleEvent;
}

/* Our list, reset unless the interpolation command list query already did; called with the lock held */
static ID3D12GraphicsCommandList *openList(SwapChainD3D12 *swapchain)
{
   if (swapchain->listOpen)
      return swapchain->list;
   const unsigned slot = (unsigned)(swapchain->lists % frameSlots);
   waitFence(swapchain, swapchain->fence, swapchain->fenceEvent, swapchain->slotValue[slot], "frame slot");
   HRESULT hr = ID3D12CommandAllocator_Reset(swapchain->allocators[slot]);
   if (SUCCEEDED(hr))
      hr = ID3D12GraphicsCommandList_Reset(swapchain->list, swapchain->allocators[slot], NULL);
   if (FAILED(hr)) {
      logLine("   swapchain %u: resetting its command list failed: 0x%lx", swapchain->header.id, (unsigned long)hr);
      return NULL;
   }
   swapchain->lists++;
   swapchain->openSlot = slot;
   swapchain->uiComposed = 0;
   swapchain->listOpen = TRUE;
   swapchain->listQueried = FALSE;
   return swapchain->list;
}

/* Our list after the game's frame, and the present queue after our list. readsGame: the list reads more of the game's
 * resources than its back buffer (the UI resource, or whatever the present callback samples). */
static void submitList(SwapChainD3D12 *swapchain, BOOL readsGame)
{
   ID3D12CommandQueue *queue = swapchain->ownQueue ? swapchain->ownQueue : swapchain->gameQueue;
   const HRESULT hr = ID3D12GraphicsCommandList_Close(swapchain->list);
   swapchain->listOpen = FALSE;
   swapchain->listQueried = FALSE;
   if (swapchain->ownQueue) {
      /* The game's frame, and the prepare copies on its list, are on its queue */
      ID3D12CommandQueue_Signal(swapchain->gameQueue, swapchain->gameFence, ++swapchain->gameFenceValue);
      ID3D12CommandQueue_Wait(queue, swapchain->gameFence, swapchain->gameFenceValue);
   }
   if (SUCCEEDED(hr))
      ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&swapchain->list);
   else
      logLine("   swapchain %u: closing its command list failed: 0x%lx", swapchain->header.id, (unsigned long)hr);
   ID3D12CommandQueue_Signal(queue, swapchain->fence, ++swapchain->fenceValue);
   swapchain->slotValue[swapchain->openSlot] = swapchain->fenceValue;
   if (swapchain->presentQueue != queue)
      ID3D12CommandQueue_Wait(swapchain->presentQueue, swapchain->fence, swapchain->fenceValue);
   if (swapchain->ownQueue) {
      /* The game's next frame renders into the buffer after this one: the list before ours read it last (with two
       * buffers; with more, an older one did), and its prepare copies don't reach the slots ours read. Its UI goes
       * into the same resource as this frame's, though: then it waits for ours. */
      if (readsGame)
         ID3D12CommandQueue_Wait(swapchain->gameQueue, swapchain->fence, swapchain->fenceValue);
      else if (swapchain->previousListValue)
         ID3D12CommandQueue_Wait(swapchain->gameQueue, swapchain->fence, swapchain->previousListValue);
      swapchain->previousListValue = swapchain->fenceValue;
   }
}

/* ------------------------------------------------------------------------------------------------------------ */
/* The UI resource over presented frames (without a present callback, as AMD's swapchain composites it) */

/* The pipelines for the buffers' format, made on first use (again after a ResizeBuffers that changed the format, when
 * nothing in flight uses the old ones). Called with the lock held. */
static BOOL makeUiComposition(SwapChainD3D12 *swapchain)
{
   const DXGI_FORMAT format = swapchain->desc.Format;
   if (swapchain->uiFailed)
      return FALSE;
   if (swapchain->uiPipelines[0] && swapchain->uiFormat == format)
      return TRUE;
   ID3D12Device *device = swapchain->device;
   const char *failed = NULL;
   HRESULT hr = S_OK;
   /* The root signature is the one the shaders carry */
   if (!swapchain->uiRoot &&
       FAILED(hr = ID3D12Device_CreateRootSignature(device, 0, uiCompositePS, sizeof(uiCompositePS),
                                                    &IID_ID3D12RootSignature, (void **)&swapchain->uiRoot)))
      failed = "root signature";
   if (!failed && !swapchain->uiViews) {
      const D3D12_DESCRIPTOR_HEAP_DESC views = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * frameSlots,
                                                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
      const D3D12_DESCRIPTOR_HEAP_DESC targets = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2 * frameSlots,
                                                  D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
      if (FAILED(hr = ID3D12Device_CreateDescriptorHeap(device, &views, &IID_ID3D12DescriptorHeap,
                                                        (void **)&swapchain->uiViews)) ||
          FAILED(hr = ID3D12Device_CreateDescriptorHeap(device, &targets, &IID_ID3D12DescriptorHeap,
                                                        (void **)&swapchain->uiTargets)))
         failed = "descriptor heaps";
      swapchain->uiViewSize =
         ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      swapchain->uiTargetSize = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   }
   for (unsigned i = 0; !failed && i < 2; i++) {
      if (swapchain->uiPipelines[i])
         ID3D12PipelineState_Release(swapchain->uiPipelines[i]);
      swapchain->uiPipelines[i] = NULL;
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {
         .pRootSignature = swapchain->uiRoot,
         .VS = {uiCompositeVS, sizeof(uiCompositeVS)},
         .PS = {uiCompositePS, sizeof(uiCompositePS)},
         .SampleMask = 0xffffffffu,
         .RasterizerState = {.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE,
                             .DepthClipEnable = TRUE},
         .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
         .NumRenderTargets = 1,
         .RTVFormats = {format},
         .SampleDesc = {1, 0},
      };
      /* lerp(frame, ui, ui.a), or frame * (1 - ui.a) + ui premultiplied; the frame's alpha stays */
      desc.BlendState.RenderTarget[0] = (D3D12_RENDER_TARGET_BLEND_DESC){
         .BlendEnable = TRUE,
         .SrcBlend = i ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA,
         .DestBlend = D3D12_BLEND_INV_SRC_ALPHA,
         .BlendOp = D3D12_BLEND_OP_ADD,
         .SrcBlendAlpha = D3D12_BLEND_ZERO,
         .DestBlendAlpha = D3D12_BLEND_ONE,
         .BlendOpAlpha = D3D12_BLEND_OP_ADD,
         .LogicOp = D3D12_LOGIC_OP_NOOP,
         .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                                  D3D12_COLOR_WRITE_ENABLE_BLUE,
      };
      if (FAILED(hr = ID3D12Device_CreateGraphicsPipelineState(device, &desc, &IID_ID3D12PipelineState,
                                                               (void **)&swapchain->uiPipelines[i])))
         failed = "pipelines";
   }
   if (failed) {
      logLine("   swapchain %u: no UI composition (%s for DXGI format %d: 0x%lx): the UI resource isn't shown",
              swapchain->header.id, failed, format, (unsigned long)hr);
      releaseUiComposition(swapchain);
      swapchain->uiFailed = TRUE;
      return FALSE;
   }
   swapchain->uiFormat = format;
   return TRUE;
}

/* A view format for the UI resource: its own, or a typeless one's usual one */
static DXGI_FORMAT uiViewFormat(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
   case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
   case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
   case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
   default: return format;
   }
}

/* The UI resource to blend over this present's frames, or NULL; called with the lock held */
static ID3D12Resource *uiToCompose(SwapChainD3D12 *swapchain, const FrameGenerationPresent *present)
{
   ID3D12Resource *ui = swapchain->ui.resource;
   if (!ui || present->presentCallback || !envFlag("KK_FFX_UI_COMPOSE", TRUE))
      return NULL;
   /* What a 2D texture view can read */
   const D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(ui);
   if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
       desc.SampleDesc.Count != 1 || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
      static LONG logCount;
      if (logThrottled(&logCount))
         logLine("   swapchain %u: the UI resource %p (dimension %d, %u layers, %u samples, flags 0x%x) can't be "
                 "blended over frames", swapchain->header.id, (void *)ui, desc.Dimension, desc.DepthOrArraySize,
                 desc.SampleDesc.Count, desc.Flags);
      return NULL;
   }
   if (!makeUiComposition(swapchain))
      return NULL;
   if (!swapchain->uiLogged) {
      swapchain->uiLogged = TRUE;
      logLine("   swapchain %u: the UI resource %p is blended over presented frames (%s alpha)", swapchain->header.id,
              (void *)ui, swapchain->uiFlags & FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA
                             ? "premultiplied"
                             : "straight");
   }
   return ui;
}

/* ui over dst, a real buffer in RENDER_TARGET, inside both (out of bounds reads are undefined on Metal); ui is readable
 * by pixel shaders */
static void drawUi(SwapChainD3D12 *swapchain, ID3D12GraphicsCommandList *list, ID3D12Resource *ui, ID3D12Resource *dst)
{
   /* Two of each per list: the descriptors in use stay until the frame slot comes round again */
   const unsigned index = swapchain->openSlot * 2 + MIN(swapchain->uiComposed, 1u);
   swapchain->uiComposed++;
   const D3D12_RESOURCE_DESC uiDesc = ID3D12Resource_GetDesc(ui);
   const UINT width = (UINT)MIN(uiDesc.Width, (UINT64)swapchain->desc.Width);
   const UINT height = MIN(uiDesc.Height, swapchain->desc.Height);
   D3D12_CPU_DESCRIPTOR_HANDLE view = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(swapchain->uiViews);
   D3D12_GPU_DESCRIPTOR_HANDLE viewGpu = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(swapchain->uiViews);
   D3D12_CPU_DESCRIPTOR_HANDLE target = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(swapchain->uiTargets);
   view.ptr += (SIZE_T)index * swapchain->uiViewSize;
   viewGpu.ptr += (UINT64)index * swapchain->uiViewSize;
   target.ptr += (SIZE_T)index * swapchain->uiTargetSize;
   const D3D12_SHADER_RESOURCE_VIEW_DESC viewDesc = {uiViewFormat(uiDesc.Format), D3D12_SRV_DIMENSION_TEXTURE2D,
                                                     D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                                     .Texture2D = {0, 1, 0, 0.0f}};
   const D3D12_RENDER_TARGET_VIEW_DESC targetDesc = {swapchain->desc.Format, D3D12_RTV_DIMENSION_TEXTURE2D,
                                                     .Texture2D = {0, 0}};
   ID3D12Device_CreateShaderResourceView(swapchain->device, ui, &viewDesc, view);
   ID3D12Device_CreateRenderTargetView(swapchain->device, dst, &targetDesc, target);
   const D3D12_VIEWPORT viewport = {0.0f, 0.0f, (float)swapchain->desc.Width, (float)swapchain->desc.Height, 0.0f,
                                    1.0f};
   const D3D12_RECT scissor = {0, 0, (LONG)width, (LONG)height};
   const BOOL premultiplied = (swapchain->uiFlags & FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA) != 0;
   ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &swapchain->uiViews);
   ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, swapchain->uiRoot);
   ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 0, viewGpu);
   ID3D12GraphicsCommandList_SetPipelineState(list, swapchain->uiPipelines[premultiplied]);
   ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D12GraphicsCommandList_RSSetViewports(list, 1, &viewport);
   ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &scissor);
   ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &target, FALSE, NULL);
   ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
}

/* src into dst (a real buffer), through the game's present callback when it has one, with AMD's states: the output as
 * it will be presented, the input readable by pixel and compute shaders. Without one, the UI resource is blended over
 * the copy (ui, from uiToCompose). */
static void compose(SwapChainD3D12 *swapchain, const FrameGenerationPresent *present, ID3D12GraphicsCommandList *list,
                    ID3D12Resource *src, D3D12_RESOURCE_STATES srcState, ID3D12Resource *dst, BOOL generated,
                    ID3D12Resource *ui)
{
   const D3D12_RESOURCE_STATES readable =
      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   if (present->presentCallback) {
      d3d12Transitions(list, 1, (const D3D12Transition[]){{src, srcState, readable}});
      ffxCallbackDescFrameGenerationPresentPremulAlpha premultiplied = {
         .header = {FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT_PREMUL_ALPHA, NULL},
         .usePremulAlpha = (swapchain->uiFlags & FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA) != 0,
      };
      ffxCallbackDescFrameGenerationPresent desc = {
         .header = {FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT, &premultiplied.header},
         .device = swapchain->device,
         .commandList = list,
         .currentBackBuffer = resourceFromD3D12(src, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ),
         .currentUI = swapchain->ui,
         .outputSwapChainBuffer = resourceFromD3D12(dst, FFX_API_RESOURCE_STATE_PRESENT),
         .isGeneratedFrame = generated,
         .frameID = present->frameID,
      };
      const ffxReturnCode_t result = present->presentCallback(&desc, present->presentCallbackContext);
      static LONG logCount;
      if (result != FFX_API_RETURN_OK && logThrottled(&logCount))
         logLine("   the game's present callback returned %u", result);
      d3d12Transitions(list, 1, (const D3D12Transition[]){{src, readable, srcState}});
      return;
   }
   d3d12Transitions(list, 2, (const D3D12Transition[]){
      {src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE},
      {dst, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST}});
   ID3D12GraphicsCommandList_CopyResource(list, dst, src);
   if (!ui) {
      d3d12Transitions(list, 2, (const D3D12Transition[]){
         {dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT},
         {src, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState}});
      return;
   }
   /* The UI resource is in the state it was registered with */
   const D3D12_RESOURCE_STATES uiState = d3d12StateFor(swapchain->ui.state);
   d3d12Transitions(list, 3, (const D3D12Transition[]){
      {dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET},
      {src, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState},
      {ui, uiState, readable}});
   drawUi(swapchain, list, ui, dst);
   d3d12Transitions(list, 2, (const D3D12Transition[]){
      {dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT},
      {ui, readable, uiState}});
}

static uint32_t transferFunction(DXGI_COLOR_SPACE_TYPE colorSpace)
{
   switch (colorSpace) {
   case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ;
   case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
   default: return FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
   }
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Present */

static HRESULT presentImpl(SwapChainD3D12 *swapchain, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS *params,
                           BOOL one)
{
   /* An occlusion test presents nothing */
   if (flags & DXGI_PRESENT_TEST)
      return one ? IDXGISwapChain4_Present1(swapchain->real, interval, flags, params)
                 : IDXGISwapChain4_Present(swapchain->real, interval, flags);
   static LONG logCount;
   const BOOL logThis = logThrottled(&logCount);
   EnterCriticalSection(&swapchain->lock);
   swapchain->presents++;
   /* The game's present cadence, for pacing the real frame after the generated one */
   const LONGLONG callTime = now();
   if (swapchain->lastPresentCall) {
      const double gap = (double)(callTime - swapchain->lastPresentCall);
      if (gap < 0.25 * swapchain->frequency)
         swapchain->interval = swapchain->interval > 0.0 ? 0.9 * swapchain->interval + 0.1 * gap : gap;
   }
   swapchain->lastPresentCall = callTime;
   /* The previous frame's real present went out: the real index is read after it */
   HRESULT status = drainPacer(swapchain);
   if (!swapchain->count) {
      LeaveCriticalSection(&swapchain->lock);
      return DXGI_ERROR_INVALID_CALL;
   }
   const UINT r = swapchain->current;

   /* Frame generation for this present: on, a prepare waiting for it, and the interpolator there */
   struct FrameGeneration *fg = swapchain->frameGeneration;
   FrameGenerationPresent present = {swapchain->presents};
   BOOL generate = fg && frameGenerationBegin(fg, &present) && swapchain->count >= 2;
   swapchain->presentCallback = present.presentCallback != NULL;
   /* Two presents a frame want vsync, so they're shown a refresh apart; a present of the game's frame alone is the
    * game's own, down to its interval and tearing */
   if (generate) {
      if (!envFlag("KK_FFX_KEEP_PRESENT_MODE", FALSE)) {
         interval = 1;
         flags &= ~(UINT)DXGI_PRESENT_ALLOW_TEARING;
      }
      /* A refused second present would drop the real frame, and a retry would interpolate it from itself */
      flags &= ~(UINT)DXGI_PRESENT_DO_NOT_WAIT;
   }
   /* The real indices, read now: vkd3d advances its index on every Present */
   const UINT a = IDXGISwapChain4_GetCurrentBackBufferIndex(swapchain->real) % swapchain->count;
   const UINT b = (a + 1) % swapchain->count;

   /* The game recorded its own generation into the list when it asked for it and interpolated since */
   const BOOL gameGenerated = swapchain->listOpen && swapchain->listQueried && fg &&
                              frameGenerationInterpolations(fg) != swapchain->queriedInterpolations;
   ID3D12GraphicsCommandList *list = openList(swapchain);
   if (!list) {
      if (fg)
         frameGenerationEnd(fg);
      LeaveCriticalSection(&swapchain->lock);
      return E_FAIL;
   }
   ID3D12Resource *frame = swapchain->buffers[r];
   ID3D12Resource *ui = uiToCompose(swapchain, &present);
   const D3D12_RESOURCE_STATES readable =
      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   if (generate) {
      /* The generated frame rests in its state (unordered access, or common without it) */
      d3d12Transitions(list, 1, (const D3D12Transition[]){{frame, D3D12_RESOURCE_STATE_PRESENT, readable}});
      ffxReturnCode_t result = FFX_API_RETURN_OK;
      if (!gameGenerated) {
         struct ffxDispatchDescFrameGeneration dispatch = {
            .header = {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION, NULL},
            .commandList = list,
            .presentColor = resourceFromD3D12(frame, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ),
            .numGeneratedFrames = 1,
            /* MetalFX keeps the previous frame itself: after a present without generation it's stale */
            .reset = swapchain->lastGenerated + 1 != swapchain->presents,
            .backbufferTransferFunction = transferFunction(swapchain->colorSpace),
            .minMaxLuminance = {swapchain->minMaxLuminance[0], swapchain->minMaxLuminance[1]},
            .generationRect = {0, 0, (int32_t)swapchain->desc.Width, (int32_t)swapchain->desc.Height},
            .frameID = present.frameID,
         };
         dispatch.outputs[0] = resourceFromD3D12(swapchain->generated, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
         result = frameGenerationGenerate(fg, &dispatch);
      }
      if (result != FFX_API_RETURN_OK) {
         if (logThis)
            logLine("   present %llu: frame generation failed (%u), presenting the real frame twice",
                    (unsigned long long)swapchain->presents, result);
         compose(swapchain, &present, list, frame, readable, swapchain->realBuffers[a], FALSE, ui);
      } else {
         compose(swapchain, &present, list, swapchain->generated, swapchain->generatedState, swapchain->realBuffers[a],
                 TRUE, ui);
         swapchain->lastGenerated = swapchain->presents;
      }
      compose(swapchain, &present, list, frame, readable, swapchain->realBuffers[b], FALSE, ui);
      d3d12Transitions(list, 1, (const D3D12Transition[]){{frame, readable, D3D12_RESOURCE_STATE_PRESENT}});
   } else {
      compose(swapchain, &present, list, frame, D3D12_RESOURCE_STATE_PRESENT, swapchain->realBuffers[a], FALSE, ui);
   }
   submitList(swapchain, present.presentCallback || ui);
   if (fg)
      frameGenerationEnd(fg);

   /* The game's window procedure may resize the swapchain inside a real present: DXVK leaves exclusive fullscreen
    * from an occluded one, and games call ResizeBuffers on WM_SIZE (our lock is recursive). The buffers and the index
    * are new then, and the rest of this frame is dropped. */
   const UINT resizes = swapchain->resizes;
   DXGI_PRESENT_PARAMETERS none = {0};
   HRESULT hr = generate ? IDXGISwapChain4_Present1(swapchain->real, interval, flags, &none)
                : one    ? IDXGISwapChain4_Present1(swapchain->real, interval, flags, params ? params : &none)
                         : IDXGISwapChain4_Present(swapchain->real, interval, flags);
   if (SUCCEEDED(hr) && hr != DXGI_STATUS_OCCLUDED)
      InterlockedIncrement64(&swapchain->presentedFrames);
   /* An occluded or failed first present skips the second: its buffer is rewritten next frame anyway */
   if (generate && hr == S_OK && swapchain->resizes == resizes) {
      /* The presenter thread's present would leave fullscreen from its thread, waiting for the game's window thread
       * while that waits for it (drainPacer): both at once instead. DXVK's GetFullscreenState changes nothing for
       * D3D12. */
      BOOL fullscreen = FALSE;
      if (swapchain->pacer && FAILED(IDXGISwapChain4_GetFullscreenState(swapchain->real, &fullscreen, NULL)))
         fullscreen = FALSE;
      if (swapchain->pacer && fullscreen != swapchain->pacingHeld) {
         swapchain->pacingHeld = fullscreen;
         logLine("   swapchain %u: %s", swapchain->header.id,
                 fullscreen ? "exclusive fullscreen: frame pacing held" : "windowed: frame pacing again");
      }
      if (swapchain->pacer && !fullscreen) {
         /* The real frame half a frame interval after the generated one; the presenter thread takes the frame
          * latency object's extra count after it */
         const LONGLONG delay = (LONGLONG)(swapchain->interval * 0.5), maxDelay = swapchain->frequency / 20; /* 50 ms */
         queuePacedPresent(swapchain, interval, flags, params, one, now() + MIN(delay, maxDelay));
         swapchain->gapSum += (double)MIN(delay, maxDelay) * 1000.0 / swapchain->frequency;
         swapchain->gaps++;
      } else {
         const HRESULT second = one ? IDXGISwapChain4_Present1(swapchain->real, interval, flags, params ? params : &none)
                                    : IDXGISwapChain4_Present(swapchain->real, interval, flags);
         if (SUCCEEDED(second) && second != DXGI_STATUS_OCCLUDED)
            InterlockedIncrement64(&swapchain->presentedFrames);
         /* vkd3d releases the frame latency object once per present it took (DXVK reports an occluded fullscreen
          * one after making it); the game waits on it once a frame, so the second's count is taken here */
         if (SUCCEEDED(second) && swapchain->latency && WaitForSingleObject(swapchain->latency, 1000) == WAIT_TIMEOUT &&
             logThis)
            logLine("   present %llu: the frame latency object wasn't signalled within 1 s",
                    (unsigned long long)swapchain->presents);
         hr = worse(hr, second);
      }
   }
   hr = worse(hr, status);
   const BOOL resized = swapchain->resizes != resizes;
   /* The game's frame is consumed either way (a resize started the index over) */
   if (!resized && swapchain->count)
      swapchain->current = (r + 1) % swapchain->count;
   /* The pacing delay averaged since the last of these lines, next to the cadence it came from (an average
    * since the start mixed in menus and loading screens) */
   if ((swapchain->presents % 600 == 0 || swapchain->presents == 30) && swapchain->gaps) {
      logLine("   swapchain %u: game presents every %.1f ms, real frames paced %.1f ms after generated ones",
              swapchain->header.id, swapchain->interval * 1000.0 / swapchain->frequency,
              swapchain->gapSum / swapchain->gaps);
      swapchain->gapSum = 0.0;
      swapchain->gaps = 0;
   }
   if (logThis || resized || swapchain->presents % 1800 == 0)
      logLine("   present %llu: buffer %u -> real %u%s%u, %s, %s, interval %u flags 0x%x, 0x%lx%s",
              (unsigned long long)swapchain->presents, r, a, generate ? " (generated) + " : "", generate ? b : 0,
              !generate ? "no generation" : gameGenerated ? "frame generation (the game's list)" : "frame generation",
              present.presentCallback ? "game's present callback" : ui ? "copy and UI" : "copy", interval, flags,
              (unsigned long)hr, resized ? ", resized inside it" : "");
   LeaveCriticalSection(&swapchain->lock);
   return hr;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Resizing */

static HRESULT resize(SwapChainD3D12 *swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
                      const UINT *nodeMasks, IUnknown *const *queues)
{
   EnterCriticalSection(&swapchain->lock);
   drainPacer(swapchain);
   swapChainD3D12WaitIdle(swapchain);
   /* vkd3d's rule (ChangeProperties): no buffer may still be referenced by the game */
   for (UINT i = 0; i < swapchain->count; i++) {
      ID3D12Resource_AddRef(swapchain->buffers[i]);
      if (ID3D12Resource_Release(swapchain->buffers[i]) > 1) {
         LeaveCriticalSection(&swapchain->lock);
         logLine("   swapchain %u: ResizeBuffers with buffer %u still referenced", swapchain->header.id, i);
         return DXGI_ERROR_INVALID_CALL;
      }
   }
   if (swapchain->listOpen) {
      ID3D12GraphicsCommandList_Close(swapchain->list);
      swapchain->listOpen = FALSE;
   }
   /* Our references to the real buffers would make vkd3d refuse too */
   swapchain->resizes++;
   releaseBuffers(swapchain);
   swapchain->uiFailed = FALSE; /* the UI pipelines follow the new format */
   const HRESULT hr = nodeMasks || queues ? IDXGISwapChain4_ResizeBuffers1(swapchain->real, count, width, height, format,
                                                                          flags, nodeMasks, queues)
                                          : IDXGISwapChain4_ResizeBuffers(swapchain->real, count, width, height, format,
                                                                          flags);
   IDXGISwapChain4_GetDesc1(swapchain->real, &swapchain->desc);
   makeBuffers(swapchain);
   /* Flip model after a resize; and MetalFX starts over at the new size */
   swapchain->current = 0;
   swapchain->lastGenerated = 0;
   logLine("   swapchain %u: ResizeBuffers(%u, %ux%u, format %d, flags 0x%x): 0x%lx, now %u buffers of %ux%u",
           swapchain->header.id, count, width, height, format, flags, (unsigned long)hr, swapchain->count,
           swapchain->desc.Width, swapchain->desc.Height);
   LeaveCriticalSection(&swapchain->lock);
   return hr;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Lifetime */

/* After the last reference. No Vulkan calls: the provider may have let go of the device already. */
static void teardown(SwapChainD3D12 *swapchain)
{
   logLine("   swapchain %u: released after %llu presents", swapchain->header.id,
           (unsigned long long)swapchain->presents);
   AcquireSRWLockExclusive(&lastLock);
   if (lastSwapchainD3D12 == swapchain)
      lastSwapchainD3D12 = NULL;
   ReleaseSRWLockExclusive(&lastLock);
   EnterCriticalSection(&swapchain->lock);
   drainPacer(swapchain);
   stopPacer(swapchain);
   if (swapchain->listOpen)
      ID3D12GraphicsCommandList_Close(swapchain->list);
   if (swapchain->presentQueue && swapchain->idleFence && swapchain->idleEvent)
      swapChainD3D12WaitIdle(swapchain);
   /* Our lists done with the prepared copies, frame generation contexts may release them; one destroyed meanwhile
    * waits for this (frameGenerationDestroy) */
   frameGenerationDetach(NULL, swapchain);
   releaseBuffers(swapchain);
   releaseUiComposition(swapchain);
   if (swapchain->list)
      ID3D12GraphicsCommandList_Release(swapchain->list);
   for (unsigned i = 0; i < frameSlots; i++)
      if (swapchain->allocators[i])
         ID3D12CommandAllocator_Release(swapchain->allocators[i]);
   if (swapchain->fence)
      ID3D12Fence_Release(swapchain->fence);
   if (swapchain->gameFence)
      ID3D12Fence_Release(swapchain->gameFence);
   if (swapchain->idleFence)
      ID3D12Fence_Release(swapchain->idleFence);
   if (swapchain->fenceEvent)
      CloseHandle(swapchain->fenceEvent);
   if (swapchain->idleEvent)
      CloseHandle(swapchain->idleEvent);
   if (swapchain->latency)
      CloseHandle(swapchain->latency);
   if (swapchain->real)
      IDXGISwapChain4_Release(swapchain->real);
   if (swapchain->ownQueue)
      ID3D12CommandQueue_Release(swapchain->ownQueue);
   if (swapchain->presentQueue)
      ID3D12CommandQueue_Release(swapchain->presentQueue);
   if (swapchain->gameQueue)
      ID3D12CommandQueue_Release(swapchain->gameQueue);
   if (swapchain->device)
      ID3D12Device_Release(swapchain->device);
   LeaveCriticalSection(&swapchain->lock);
   DeleteCriticalSection(&swapchain->lock);
   DeleteCriticalSection(&swapchain->idleLock);
   free(swapchain);
}

BOOL swapChainD3D12Ref(SwapChainD3D12 *swapchain)
{
   for (LONG refs = swapchain->refs; refs > 0; refs = swapchain->refs)
      if (InterlockedCompareExchange(&swapchain->refs, refs + 1, refs) == refs)
         return TRUE;
   return FALSE;
}

void swapChainD3D12Unref(SwapChainD3D12 *swapchain)
{
   IDXGISwapChain4_Release(&swapchain->iface);
}

void swapChainD3D12Attach(SwapChainD3D12 *swapchain, struct FrameGeneration *fg)
{
   if (swapchain->frameGeneration == fg)
      return;
   EnterCriticalSection(&swapchain->lock);
   swapchain->frameGeneration = fg;
   LeaveCriticalSection(&swapchain->lock);
}

void swapChainD3D12Detach(SwapChainD3D12 *swapchain, struct FrameGeneration *fg)
{
   EnterCriticalSection(&swapchain->lock);
   if (swapchain->frameGeneration == fg)
      swapchain->frameGeneration = NULL;
   LeaveCriticalSection(&swapchain->lock);
}

/* ------------------------------------------------------------------------------------------------------------ */
/* IDXGISwapChain4 */

#define REAL(iface) (fromIface(iface)->real)

static HRESULT STDMETHODCALLTYPE proxyQueryInterface(IDXGISwapChain4 *iface, REFIID riid, void **object)
{
   if (!object)
      return E_POINTER;
   if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDXGIObject) ||
       IsEqualIID(riid, &IID_IDXGIDeviceSubObject) || IsEqualIID(riid, &IID_IDXGISwapChain) ||
       IsEqualIID(riid, &IID_IDXGISwapChain1) || IsEqualIID(riid, &IID_IDXGISwapChain2) ||
       IsEqualIID(riid, &IID_IDXGISwapChain3) || IsEqualIID(riid, &IID_IDXGISwapChain4)) {
      IDXGISwapChain4_AddRef(iface);
      *object = iface;
      return S_OK;
   }
   /* Nothing else, as AMD's swapchain: the real one handed out would break COM identity, and its Present or GetBuffer
    * would get past ours */
   SwapChainD3D12 *swapchain = fromIface(iface);
   if (InterlockedIncrement(&swapchain->unknownInterfaces) <= 8)
      logLine("   swapchain %u: QueryInterface {%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}: not ours, refused",
              swapchain->header.id, (unsigned long)riid->Data1, riid->Data2, riid->Data3, riid->Data4[0], riid->Data4[1],
              riid->Data4[2], riid->Data4[3], riid->Data4[4], riid->Data4[5], riid->Data4[6], riid->Data4[7]);
   *object = NULL;
   return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE proxyAddRef(IDXGISwapChain4 *iface)
{
   return (ULONG)InterlockedIncrement(&fromIface(iface)->refs);
}

static ULONG STDMETHODCALLTYPE proxyRelease(IDXGISwapChain4 *iface)
{
   SwapChainD3D12 *swapchain = fromIface(iface);
   const LONG refs = InterlockedDecrement(&swapchain->refs);
   if (refs == 0)
      teardown(swapchain);
   return (ULONG)refs;
}

static HRESULT STDMETHODCALLTYPE proxySetPrivateData(IDXGISwapChain4 *iface, REFGUID guid, UINT size, const void *data)
{
   return IDXGISwapChain4_SetPrivateData(REAL(iface), guid, size, data);
}

static HRESULT STDMETHODCALLTYPE proxySetPrivateDataInterface(IDXGISwapChain4 *iface, REFGUID guid,
                                                              const IUnknown *object)
{
   return IDXGISwapChain4_SetPrivateDataInterface(REAL(iface), guid, object);
}

static HRESULT STDMETHODCALLTYPE proxyGetPrivateData(IDXGISwapChain4 *iface, REFGUID guid, UINT *size, void *data)
{
   return IDXGISwapChain4_GetPrivateData(REAL(iface), guid, size, data);
}

static HRESULT STDMETHODCALLTYPE proxyGetParent(IDXGISwapChain4 *iface, REFIID riid, void **parent)
{
   return IDXGISwapChain4_GetParent(REAL(iface), riid, parent);
}

static HRESULT STDMETHODCALLTYPE proxyGetDevice(IDXGISwapChain4 *iface, REFIID riid, void **device)
{
   return IDXGISwapChain4_GetDevice(REAL(iface), riid, device);
}

static HRESULT STDMETHODCALLTYPE proxyPresent(IDXGISwapChain4 *iface, UINT interval, UINT flags)
{
   return presentImpl(fromIface(iface), interval, flags, NULL, FALSE);
}

static HRESULT STDMETHODCALLTYPE proxyGetBuffer(IDXGISwapChain4 *iface, UINT index, REFIID riid, void **surface)
{
   SwapChainD3D12 *swapchain = fromIface(iface);
   if (!surface)
      return E_POINTER;
   EnterCriticalSection(&swapchain->lock);
   const HRESULT hr = index < swapchain->count ? ID3D12Resource_QueryInterface(swapchain->buffers[index], riid, surface)
                                               : DXGI_ERROR_INVALID_CALL;
   LeaveCriticalSection(&swapchain->lock);
   return hr;
}

/* The pacer's present out first. Without our lock: DXVK moves the window, and a game resizing in its window procedure
 * on another thread would wait for us. */
static HRESULT STDMETHODCALLTYPE proxySetFullscreenState(IDXGISwapChain4 *iface, WINBOOL fullscreen, IDXGIOutput *target)
{
   SwapChainD3D12 *swapchain = fromIface(iface);
   drainPacer(swapchain);
   const HRESULT hr = IDXGISwapChain4_SetFullscreenState(swapchain->real, fullscreen, target);
   logLine("   swapchain %u: SetFullscreenState(%d): 0x%lx", swapchain->header.id, fullscreen, (unsigned long)hr);
   return hr;
}

static HRESULT STDMETHODCALLTYPE proxyGetFullscreenState(IDXGISwapChain4 *iface, WINBOOL *fullscreen,
                                                         IDXGIOutput **target)
{
   return IDXGISwapChain4_GetFullscreenState(REAL(iface), fullscreen, target);
}

static HRESULT STDMETHODCALLTYPE proxyGetDesc(IDXGISwapChain4 *iface, DXGI_SWAP_CHAIN_DESC *desc)
{
   return IDXGISwapChain4_GetDesc(REAL(iface), desc);
}

static HRESULT STDMETHODCALLTYPE proxyResizeBuffers(IDXGISwapChain4 *iface, UINT count, UINT width, UINT height,
                                                    DXGI_FORMAT format, UINT flags)
{
   return resize(fromIface(iface), count, width, height, format, flags, NULL, NULL);
}

static HRESULT STDMETHODCALLTYPE proxyResizeTarget(IDXGISwapChain4 *iface, const DXGI_MODE_DESC *mode)
{
   return IDXGISwapChain4_ResizeTarget(REAL(iface), mode);
}

static HRESULT STDMETHODCALLTYPE proxyGetContainingOutput(IDXGISwapChain4 *iface, IDXGIOutput **output)
{
   return IDXGISwapChain4_GetContainingOutput(REAL(iface), output);
}

static HRESULT STDMETHODCALLTYPE proxyGetFrameStatistics(IDXGISwapChain4 *iface, DXGI_FRAME_STATISTICS *stats)
{
   return IDXGISwapChain4_GetFrameStatistics(REAL(iface), stats);
}

/* vkd3d counts real presents as they're made: two per generated frame */
static HRESULT STDMETHODCALLTYPE proxyGetLastPresentCount(IDXGISwapChain4 *iface, UINT *count)
{
   return IDXGISwapChain4_GetLastPresentCount(REAL(iface), count);
}

static HRESULT STDMETHODCALLTYPE proxyGetDesc1(IDXGISwapChain4 *iface, DXGI_SWAP_CHAIN_DESC1 *desc)
{
   return IDXGISwapChain4_GetDesc1(REAL(iface), desc);
}

static HRESULT STDMETHODCALLTYPE proxyGetFullscreenDesc(IDXGISwapChain4 *iface, DXGI_SWAP_CHAIN_FULLSCREEN_DESC *desc)
{
   return IDXGISwapChain4_GetFullscreenDesc(REAL(iface), desc);
}

static HRESULT STDMETHODCALLTYPE proxyGetHwnd(IDXGISwapChain4 *iface, HWND *hwnd)
{
   return IDXGISwapChain4_GetHwnd(REAL(iface), hwnd);
}

static HRESULT STDMETHODCALLTYPE proxyGetCoreWindow(IDXGISwapChain4 *iface, REFIID riid, void **window)
{
   return IDXGISwapChain4_GetCoreWindow(REAL(iface), riid, window);
}

static HRESULT STDMETHODCALLTYPE proxyPresent1(IDXGISwapChain4 *iface, UINT interval, UINT flags,
                                               const DXGI_PRESENT_PARAMETERS *params)
{
   return presentImpl(fromIface(iface), interval, flags, params, TRUE);
}

static WINBOOL STDMETHODCALLTYPE proxyIsTemporaryMonoSupported(IDXGISwapChain4 *iface)
{
   return IDXGISwapChain4_IsTemporaryMonoSupported(REAL(iface));
}

static HRESULT STDMETHODCALLTYPE proxyGetRestrictToOutput(IDXGISwapChain4 *iface, IDXGIOutput **output)
{
   return IDXGISwapChain4_GetRestrictToOutput(REAL(iface), output);
}

static HRESULT STDMETHODCALLTYPE proxySetBackgroundColor(IDXGISwapChain4 *iface, const DXGI_RGBA *color)
{
   return IDXGISwapChain4_SetBackgroundColor(REAL(iface), color);
}

static HRESULT STDMETHODCALLTYPE proxyGetBackgroundColor(IDXGISwapChain4 *iface, DXGI_RGBA *color)
{
   return IDXGISwapChain4_GetBackgroundColor(REAL(iface), color);
}

static HRESULT STDMETHODCALLTYPE proxySetRotation(IDXGISwapChain4 *iface, DXGI_MODE_ROTATION rotation)
{
   return IDXGISwapChain4_SetRotation(REAL(iface), rotation);
}

static HRESULT STDMETHODCALLTYPE proxyGetRotation(IDXGISwapChain4 *iface, DXGI_MODE_ROTATION *rotation)
{
   return IDXGISwapChain4_GetRotation(REAL(iface), rotation);
}

static HRESULT STDMETHODCALLTYPE proxySetSourceSize(IDXGISwapChain4 *iface, UINT width, UINT height)
{
   return IDXGISwapChain4_SetSourceSize(REAL(iface), width, height);
}

static HRESULT STDMETHODCALLTYPE proxyGetSourceSize(IDXGISwapChain4 *iface, UINT *width, UINT *height)
{
   return IDXGISwapChain4_GetSourceSize(REAL(iface), width, height);
}

static HRESULT STDMETHODCALLTYPE proxySetMaximumFrameLatency(IDXGISwapChain4 *iface, UINT latency)
{
   return IDXGISwapChain4_SetMaximumFrameLatency(REAL(iface), latency);
}

static HRESULT STDMETHODCALLTYPE proxyGetMaximumFrameLatency(IDXGISwapChain4 *iface, UINT *latency)
{
   return IDXGISwapChain4_GetMaximumFrameLatency(REAL(iface), latency);
}

static HANDLE STDMETHODCALLTYPE proxyGetFrameLatencyWaitableObject(IDXGISwapChain4 *iface)
{
   return IDXGISwapChain4_GetFrameLatencyWaitableObject(REAL(iface));
}

static HRESULT STDMETHODCALLTYPE proxySetMatrixTransform(IDXGISwapChain4 *iface, const DXGI_MATRIX_3X2_F *matrix)
{
   return IDXGISwapChain4_SetMatrixTransform(REAL(iface), matrix);
}

static HRESULT STDMETHODCALLTYPE proxyGetMatrixTransform(IDXGISwapChain4 *iface, DXGI_MATRIX_3X2_F *matrix)
{
   return IDXGISwapChain4_GetMatrixTransform(REAL(iface), matrix);
}

static UINT STDMETHODCALLTYPE proxyGetCurrentBackBufferIndex(IDXGISwapChain4 *iface)
{
   return fromIface(iface)->current;
}

static HRESULT STDMETHODCALLTYPE proxyCheckColorSpaceSupport(IDXGISwapChain4 *iface, DXGI_COLOR_SPACE_TYPE colorSpace,
                                                             UINT *support)
{
   return IDXGISwapChain4_CheckColorSpaceSupport(REAL(iface), colorSpace, support);
}

/* HDR passes through; the color space and luminance only reach the game's frame generation callback. MetalFX
 * interpolates the encoded values (PQ perceptually), kk_mfx_interpolate_params has no transfer function. */
static HRESULT STDMETHODCALLTYPE proxySetColorSpace1(IDXGISwapChain4 *iface, DXGI_COLOR_SPACE_TYPE colorSpace)
{
   SwapChainD3D12 *swapchain = fromIface(iface);
   const HRESULT hr = IDXGISwapChain4_SetColorSpace1(swapchain->real, colorSpace);
   if (SUCCEEDED(hr)) {
      if (swapchain->colorSpace != colorSpace)
         logLine("   swapchain %u: color space %d%s", swapchain->header.id, colorSpace,
                 colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? " (PQ: interpolated as encoded)" : "");
      swapchain->colorSpace = colorSpace;
   }
   return hr;
}

static HRESULT STDMETHODCALLTYPE proxyResizeBuffers1(IDXGISwapChain4 *iface, UINT count, UINT width, UINT height,
                                                     DXGI_FORMAT format, UINT flags, const UINT *nodeMasks,
                                                     IUnknown *const *queues)
{
   return resize(fromIface(iface), count, width, height, format, flags, nodeMasks, queues);
}

static HRESULT STDMETHODCALLTYPE proxySetHDRMetaData(IDXGISwapChain4 *iface, DXGI_HDR_METADATA_TYPE type, UINT size,
                                                     void *metadata)
{
   SwapChainD3D12 *swapchain = fromIface(iface);
   const HRESULT hr = IDXGISwapChain4_SetHDRMetaData(swapchain->real, type, size, metadata);
   if (SUCCEEDED(hr) && type == DXGI_HDR_METADATA_TYPE_HDR10 && metadata && size >= sizeof(DXGI_HDR_METADATA_HDR10)) {
      const DXGI_HDR_METADATA_HDR10 *hdr10 = metadata;
      EnterCriticalSection(&swapchain->lock);
      swapchain->minMaxLuminance[0] = (float)hdr10->MinMasteringLuminance / 10000.0f;
      swapchain->minMaxLuminance[1] = (float)hdr10->MaxMasteringLuminance;
      LeaveCriticalSection(&swapchain->lock);
   }
   return hr;
}

static const IDXGISwapChain4Vtbl proxyVtbl = {
   proxyQueryInterface,
   proxyAddRef,
   proxyRelease,
   proxySetPrivateData,
   proxySetPrivateDataInterface,
   proxyGetPrivateData,
   proxyGetParent,
   proxyGetDevice,
   proxyPresent,
   proxyGetBuffer,
   proxySetFullscreenState,
   proxyGetFullscreenState,
   proxyGetDesc,
   proxyResizeBuffers,
   proxyResizeTarget,
   proxyGetContainingOutput,
   proxyGetFrameStatistics,
   proxyGetLastPresentCount,
   proxyGetDesc1,
   proxyGetFullscreenDesc,
   proxyGetHwnd,
   proxyGetCoreWindow,
   proxyPresent1,
   proxyIsTemporaryMonoSupported,
   proxyGetRestrictToOutput,
   proxySetBackgroundColor,
   proxyGetBackgroundColor,
   proxySetRotation,
   proxyGetRotation,
   proxySetSourceSize,
   proxyGetSourceSize,
   proxySetMaximumFrameLatency,
   proxyGetMaximumFrameLatency,
   proxyGetFrameLatencyWaitableObject,
   proxySetMatrixTransform,
   proxyGetMatrixTransform,
   proxyGetCurrentBackBufferIndex,
   proxyCheckColorSpaceSupport,
   proxySetColorSpace1,
   proxyResizeBuffers1,
   proxySetHDRMetaData,
};

/* ------------------------------------------------------------------------------------------------------------ */
/* The swapchain context */

/* The real swapchain on queue: made from the game's description (vkd3d's buffers always take render target writes and
 * copies, and generated frames are copied into the real buffers, so nothing needs changing) */
static HRESULT makeReal(const ffxApiHeader *h, ID3D12CommandQueue *queue, IDXGISwapChain4 **real)
{
   *real = NULL;
   HRESULT hr;
   if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12) {
      const struct ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 *desc = (const void *)h;
      IDXGIFactory2 *factory2 = NULL;
      IDXGISwapChain1 *swapchain1 = NULL;
      hr = IDXGIFactory_QueryInterface(desc->dxgiFactory, &IID_IDXGIFactory2, (void **)&factory2);
      if (SUCCEEDED(hr)) {
         hr = IDXGIFactory2_CreateSwapChainForHwnd(factory2, (IUnknown *)queue, desc->hwnd, desc->desc,
                                                   desc->fullscreenDesc, NULL, &swapchain1);
         IDXGIFactory2_Release(factory2);
      }
      if (SUCCEEDED(hr)) {
         hr = IDXGISwapChain1_QueryInterface(swapchain1, &IID_IDXGISwapChain4, (void **)real);
         IDXGISwapChain1_Release(swapchain1);
      }
   } else {
      const struct ffxCreateContextDescFrameGenerationSwapChainNewDX12 *desc = (const void *)h;
      IDXGISwapChain *swapchain = NULL;
      hr = IDXGIFactory_CreateSwapChain(desc->dxgiFactory, (IUnknown *)queue, desc->desc, &swapchain);
      if (SUCCEEDED(hr)) {
         hr = IDXGISwapChain_QueryInterface(swapchain, &IID_IDXGISwapChain4, (void **)real);
         IDXGISwapChain_Release(swapchain);
      }
   }
   return hr;
}

ffxReturnCode_t swapChainD3D12Create(ffxContext *context, const ffxCreateContextDescHeader *desc)
{
   const ffxApiHeader *h = desc;
   while (h && h->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12 &&
          h->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12 &&
          h->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12)
      h = nextDesc(h);
   if (!h)
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   /* The three share swapchain right after the header; the game queue is last */
   const BOOL wrapped = h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12;
   IDXGISwapChain4 **out;
   ID3D12CommandQueue *gameQueue;
   BOOL complete;
   if (wrapped) {
      const struct ffxCreateContextDescFrameGenerationSwapChainWrapDX12 *wrap = (const void *)h;
      out = wrap->swapchain;
      gameQueue = wrap->gameQueue;
      complete = out && *out;
      logLine("   frame generation swapchain: wrapping %p, game queue %p", out ? (void *)*out : NULL, (void *)gameQueue);
   } else if (h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12) {
      const struct ffxCreateContextDescFrameGenerationSwapChainNewDX12 *create = (const void *)h;
      out = create->swapchain;
      gameQueue = create->gameQueue;
      complete = create->desc && create->dxgiFactory;
      if (create->desc)
         logLine("   frame generation swapchain: new, %ux%u format %d, %u buffers, swap effect %d, flags 0x%x, window %p, "
                 "windowed %d, game queue %p", create->desc->BufferDesc.Width, create->desc->BufferDesc.Height,
                 create->desc->BufferDesc.Format, create->desc->BufferCount, create->desc->SwapEffect,
                 create->desc->Flags, (void *)create->desc->OutputWindow, create->desc->Windowed, (void *)gameQueue);
   } else {
      const struct ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 *create = (const void *)h;
      out = create->swapchain;
      gameQueue = create->gameQueue;
      complete = create->desc && create->dxgiFactory && create->hwnd;
      if (create->desc)
         logLine("   frame generation swapchain: for window %p, %ux%u format %d, %u buffers, swap effect %d, flags 0x%x, "
                 "usage 0x%x, %s, game queue %p", (void *)create->hwnd, create->desc->Width, create->desc->Height,
                 create->desc->Format, create->desc->BufferCount, create->desc->SwapEffect, create->desc->Flags,
                 (unsigned)create->desc->BufferUsage, create->fullscreenDesc ? "fullscreen description" : "windowed",
                 (void *)gameQueue);
   }
   if (!out || !gameQueue || !complete)
      return FFX_API_RETURN_ERROR_PARAMETER;

   SwapChainD3D12 *swapchain = calloc(1, sizeof(*swapchain));
   if (!swapchain)
      return FFX_API_RETURN_ERROR_MEMORY;
   swapchain->iface.lpVtbl = &proxyVtbl;
   static LONG nextId = 3000;
   swapchain->header = (ContextHeader){KKFFX_CONTEXT_MAGIC, contextSwapchain, (uint32_t)InterlockedIncrement(&nextId)};
   swapchain->refs = 2; /* the game's and the context's */
   swapchain->kind = wrapped ? "wrapped" : h->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12
                                              ? "new"
                                              : "for a window";
   swapchain->colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
   InitializeCriticalSection(&swapchain->lock);
   InitializeCriticalSection(&swapchain->idleLock);
   InitializeSRWLock(&swapchain->pacerLock);
   InitializeConditionVariable(&swapchain->pacerChanged);
   LARGE_INTEGER frequency;
   QueryPerformanceFrequency(&frequency);
   swapchain->frequency = frequency.QuadPart;
   ID3D12CommandQueue_AddRef(gameQueue);
   swapchain->gameQueue = gameQueue;

   const char *failed = NULL;
   HRESULT hr = ID3D12CommandQueue_GetDevice(gameQueue, &IID_ID3D12Device, (void **)&swapchain->device);
   if (FAILED(hr))
      failed = "the game queue's device";
   /* Pacing needs a queue of its own for the real swapchain: a present delayed on the game's queue would be ordered
    * behind the game's next frame */
   if (!failed && !wrapped && envFlag("KK_FFX_PACING", FALSE)) {
      const D3D12_COMMAND_QUEUE_DESC queueDesc = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
                                                  D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
      if (FAILED(ID3D12Device_CreateCommandQueue(swapchain->device, &queueDesc, &IID_ID3D12CommandQueue,
                                                 (void **)&swapchain->ownQueue)))
         logLine("   swapchain %u: no present queue of its own: no pacing", swapchain->header.id);
   }
   if (!failed) {
      if (wrapped) {
         swapchain->real = *out; /* the game's reference, taken over */
      } else {
         hr = makeReal(h, swapchain->ownQueue ? swapchain->ownQueue : gameQueue, &swapchain->real);
         if (FAILED(hr))
            failed = "the real swapchain";
      }
   }
   if (!failed) {
      /* DXGI's GetDevice gives the queue a D3D12 swapchain was made with; DXVK's gives vkd3d's device instead. A
       * wrapped swapchain is then taken to present on the game queue, which is what the description calls it. */
      if (FAILED(IDXGISwapChain4_GetDevice(swapchain->real, &IID_ID3D12CommandQueue,
                                           (void **)&swapchain->presentQueue))) {
         swapchain->presentQueue = swapchain->ownQueue ? swapchain->ownQueue : gameQueue;
         ID3D12CommandQueue_AddRef(swapchain->presentQueue);
      }
      hr = IDXGISwapChain4_GetDesc1(swapchain->real, &swapchain->desc);
      if (FAILED(hr))
         failed = "its description";
   }
   if (!failed && !makeCommands(swapchain))
      failed = "command lists and fences";
   if (!failed && FAILED(hr = makeBuffers(swapchain)))
      failed = "buffers";
   if (failed) {
      logLine("   frame generation swapchain failed: %s (0x%lx)", failed, (unsigned long)hr);
      if (wrapped)
         swapchain->real = NULL; /* still the game's */
      teardown(swapchain);
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   }
   if (swapchain->desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
      swapchain->latency = IDXGISwapChain4_GetFrameLatencyWaitableObject(swapchain->real); /* a handle of our own */
   startPacer(swapchain, wrapped);
   *out = &swapchain->iface;
   *context = &swapchain->header;
   AcquireSRWLockExclusive(&lastLock);
   lastSwapchainD3D12 = swapchain;
   ReleaseSRWLockExclusive(&lastLock);
   logLine("   swapchain context %u (%s): proxy %p over %p, game queue %p, present queue %p%s", swapchain->header.id,
           swapchain->kind, (void *)&swapchain->iface, (void *)swapchain->real, (void *)gameQueue,
           (void *)swapchain->presentQueue, swapchain->latency ? ", frame latency object" : "");
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t swapChainD3D12Destroy(ContextHeader *context)
{
   SwapChainD3D12 *swapchain = fromHeader(context);
   EnterCriticalSection(&swapchain->lock);
   swapchain->header.magic = 0;
   swapchain->frameGeneration = NULL;
   LeaveCriticalSection(&swapchain->lock);
   /* Presents from here on leave frame generation alone; the GPU work of earlier ones reads its prepared copies, which
    * a frame generation context destroyed after this releases at once */
   drainPacer(swapchain);
   swapChainD3D12WaitIdle(swapchain);
   frameGenerationDetach(NULL, swapchain);
   logLine("   swapchain context %u destroyed%s", swapchain->header.id,
           swapchain->refs > 1 ? "; the game still holds the swapchain: presents pass through" : "");
   IDXGISwapChain4_Release(&swapchain->iface);
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t swapChainD3D12Configure(ContextHeader *context, const ffxConfigureDescHeader *desc)
{
   SwapChainD3D12 *swapchain = fromHeader(context);
   switch (desc->type) {
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12: {
      const struct ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 *ui = (const void *)desc;
      static LONG logCount;
      if (logThrottled(&logCount) && ui->uiResource.resource)
         logLine("   swapchain %u: UI resource %p %ux%u, flags 0x%x%s", swapchain->header.id, ui->uiResource.resource,
                 ui->uiResource.description.width, ui->uiResource.description.height, ui->flags,
                 swapchain->presentCallback           ? ""
                 : envFlag("KK_FFX_UI_COMPOSE", TRUE) ? " (no present callback: blended over presented frames)"
                                                      : " (no present callback, KK_FFX_UI_COMPOSE=0: not shown)");
      EnterCriticalSection(&swapchain->lock);
      swapchain->ui = ui->uiResource;
      swapchain->uiFlags = ui->flags;
      LeaveCriticalSection(&swapchain->lock);
      return FFX_API_RETURN_OK;
   }
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12: {
      const struct ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 *kv = (const void *)desc;
      static LONG logCount;
      if (kv->key == FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_WAITCALLBACK) {
         /* Kept; our waits are on our own fences */
         EnterCriticalSection(&swapchain->lock);
         swapchain->waitCallback = (FfxWaitCallbackFunc)kv->ptr;
         LeaveCriticalSection(&swapchain->lock);
         if (logThrottled(&logCount))
            logLine("   swapchain %u: wait callback %p (not used)", swapchain->header.id, kv->ptr);
      } else if (kv->key == FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING && kv->ptr) {
         const FfxApiSwapchainFramePacingTuning *tuning = kv->ptr;
         if (logThrottled(&logCount))
            logLine("   swapchain %u: frame pacing tuning (safety margin %.2f ms, variance %.2f, hybrid spin %d/%u, fence "
                    "wait %d): not used", swapchain->header.id, tuning->safetyMarginInMs, tuning->varianceFactor,
                    tuning->allowHybridSpin, tuning->hybridSpinTime, tuning->allowWaitForSingleObjectOnFence);
      } else if (logThrottled(&logCount)) {
         logLine("   swapchain %u: key %llu = %llu / %p (not used)", swapchain->header.id, (unsigned long long)kv->key,
                 (unsigned long long)kv->u64, kv->ptr);
      }
      return FFX_API_RETURN_OK;
   }
   default:
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   }
}

ffxReturnCode_t swapChainD3D12Query(ContextHeader *context, ffxQueryDescHeader *desc)
{
   switch (desc->type) {
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12: {
      struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12 *query = (void *)desc;
      if (query->gpuMemoryUsageFrameGenerationSwapchain)
         *query->gpuMemoryUsageFrameGenerationSwapchain = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12_V2: {
      struct ffxQueryFrameGenerationSwapChainGetGPUMemoryUsageDX12V2 *query = (void *)desc;
      if (query->gpuMemoryUsageFrameGenerationSwapchain)
         *query->gpuMemoryUsageFrameGenerationSwapchain = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
   default:
      break;
   }
   /* Without a swapchain context (as Vulkan games ask the texture), the swapchain made last */
   SwapChainD3D12 *swapchain = NULL;
   BOOL referenced = FALSE;
   if (context && context->kind == contextSwapchain) {
      swapchain = fromHeader(context);
   } else {
      AcquireSRWLockExclusive(&lastLock);
      if (lastSwapchainD3D12 && swapChainD3D12Ref(lastSwapchainD3D12)) {
         swapchain = lastSwapchainD3D12;
         referenced = TRUE;
      }
      ReleaseSRWLockExclusive(&lastLock);
   }
   if (!swapchain)
      return FFX_API_RETURN_ERROR_PARAMETER;
   ffxReturnCode_t result = FFX_API_RETURN_OK;
   EnterCriticalSection(&swapchain->lock);
   switch (desc->type) {
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONCOMMANDLIST_DX12: {
      /* Our list for the next present, opened now; the present records after whatever the game puts there */
      struct ffxQueryDescFrameGenerationSwapChainInterpolationCommandListDX12 *query = (void *)desc;
      const BOOL wasOpen = swapchain->listOpen;
      ID3D12GraphicsCommandList *list = query->pOutCommandList ? openList(swapchain) : NULL;
      if (!list) {
         result = query->pOutCommandList ? FFX_API_RETURN_ERROR_RUNTIME_ERROR : FFX_API_RETURN_ERROR_PARAMETER;
      } else {
         if (!wasOpen) {
            swapchain->listQueried = TRUE;
            swapchain->queriedInterpolations =
               swapchain->frameGeneration ? frameGenerationInterpolations(swapchain->frameGeneration) : 0;
         }
         *query->pOutCommandList = list;
      }
      break;
   }
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12: {
      struct ffxQueryDescFrameGenerationSwapChainInterpolationTextureDX12 *query = (void *)desc;
      if (!query->pOutTexture || !swapchain->generated) {
         result = FFX_API_RETURN_ERROR_PARAMETER;
         break;
      }
      *query->pOutTexture = resourceFromD3D12(swapchain->generated,
                                              swapchain->generatedState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                                 ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
                                                 : FFX_API_RESOURCE_STATE_COMMON);
      break;
   }
   default:
      result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
      break;
   }
   LeaveCriticalSection(&swapchain->lock);
   if (referenced)
      swapChainD3D12Unref(swapchain);
   return result;
}

ffxReturnCode_t swapChainD3D12Dispatch(ContextHeader *context, const ffxDispatchDescHeader *desc)
{
   if (desc->type != FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12)
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   SwapChainD3D12 *swapchain = fromHeader(context);
   EnterCriticalSection(&swapchain->lock);
   drainPacer(swapchain);
   swapChainD3D12WaitIdle(swapchain);
   LeaveCriticalSection(&swapchain->lock);
   return FFX_API_RETURN_OK;
}
