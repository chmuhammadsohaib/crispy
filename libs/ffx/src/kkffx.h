/*
 * crispier-ffx: shared state of the FidelityFX API provider (ffxProvider.c) and its frame generation (ffxFrameGeneration.c).
 */
#ifndef KKFFX_H
#define KKFFX_H 1

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include "ffx_api.h"
#include "ffx_api_types.h"
#include "vk/ffx_api_vk.h"
/* The FFX headers are C++ first: C needs the typedef */
typedef struct VkQueueInfoFFXAPI VkQueueInfoFFXAPI;
#include "ffx_upscale.h"
#include "ffx_framegeneration.h"
#include "vk/ffx_api_framegeneration_vk.h"

#include "kk_mfx_channel.h"

#ifdef KKFFX_DX12
/* amd_fidelityfx_dx12.dll: the same provider for D3D12 games on vkd3d-proton. The game's ID3D12Device leads to the
 * VkDevice behind it, resources are ID3D12Resources and command lists ID3D12GraphicsCommandLists
 * (common/kk_vkd3d.h). Frame generation works as on Vulkan: the game renders into replacement back buffers of a
 * proxy IDXGISwapChain4 (ffxSwapChainD3D12.c) that presents them, and the frames generated between them, on the real
 * swapchain (DXVK's dxgi over vkd3d-proton's). KK_FFX_D3D12_FG=0 refuses it, as before. */
#include <string.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include "kk_vkd3d.h"
/* dx12/ffx_api_dx12.h's backend description; the header itself clashes with the Vulkan one's allocator types */
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 FFX_API_MAKE_BACKEND_SUB_ID(FFX_API_BACKEND_ID_DX12, 0x02)
struct ffxCreateBackendDX12Desc {
   ffxCreateContextDescHeader header;
   ID3D12Device *device;
};
/* dx12/ffx_api_framegeneration_dx12.h's types (FFX_API_BACKEND_ID_DX12 is 0); its structures are declared in
 * ffxSwapChainD3D12.c. 0x3000b is a create description (the version), not a query. */
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12            0x00030001u
#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12   0x00030002u
#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONCOMMANDLIST_DX12 0x00030003u
#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12     0x00030004u
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12             0x00030005u
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12        0x00030006u
#define FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12     0x00030007u
#define FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12             0x00030008u
#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12         0x00030009u
#define FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12_V2      0x0003000au
#define FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12         0x0003000bu
extern KkVkd3d kkv;
#endif

/* Every context this provider hands out starts with this */
#define KKFFX_CONTEXT_MAGIC 0x5846464Bu /* "KFFX" */
enum ContextKind { contextUpscale = 1, contextFrameGeneration, contextSwapchain };

typedef struct ContextHeader {
   uint32_t magic;
   uint32_t kind; /* enum ContextKind */
   uint32_t id;
} ContextHeader;

/* The game's device and the functions this provider calls on it (see vkInit) */
#define KKFFX_DEVICE_FUNCTIONS(X) \
   X(vkCreateCuModuleNVX) X(vkCreateCuFunctionNVX) X(vkDestroyCuModuleNVX) X(vkDestroyCuFunctionNVX) \
   X(vkCmdCuLaunchKernelNVX) X(vkGetImageViewHandle64NVX) X(vkCreateImageView) X(vkDestroyImageView) \
   X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) \
   X(vkBindImageMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
   X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyImage) \
   X(vkCmdBlitImage) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) X(vkCreateSemaphore) \
   X(vkDestroySemaphore) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) \
   X(vkGetFenceStatus) X(vkGetDeviceQueue) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) \
   X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkSetHdrMetadataEXT)

typedef struct Vk {
   CRITICAL_SECTION lock;
   VkDevice device;
   VkPhysicalDevice physicalDevice;
   BOOL ready; /* the device has the NVX channel */
#define KKFFX_DECLARE(name) PFN_##name name;
   KKFFX_DEVICE_FUNCTIONS(KKFFX_DECLARE)
#undef KKFFX_DECLARE
   PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties;
   PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
   VkCuModuleNVX module;
   VkCuFunctionNVX upscaleFunction;
   VkCuFunctionNVX interpolateFunction;
} Vk;

extern Vk vk;

/* ffxProvider.c */
void logLine(const char *format, ...) __attribute__((format(printf, 1, 2)));
BOOL logThrottled(LONG *counter); /* the first few calls, then every 3600th */
const ffxApiHeader *nextDesc(const ffxApiHeader *header);
BOOL vkInit(VkDevice device, VkPhysicalDevice physicalDevice, PFN_vkGetDeviceProcAddr gdpa);
BOOL ensureFunction(const char *name, VkCuFunctionNVX *function);
VkFormat vkFormatFor(const struct FfxApiResource *resource);
BOOL isDepthFormat(VkFormat format);
/* An image view of an FfxApiResource (a VkImage), kept alive long enough for the GPU, as an NVX handle; 0 if the
 * resource is empty or the view can't be made */
uint64_t resourceHandle(const struct FfxApiResource *resource, BOOL storage);
typedef struct {
   VkImage image;
   VkImageAspectFlags aspect;
   VkImageLayout from, to;
} ImageTransition;
void imageBarriers(VkCommandBuffer cmd, uint32_t count, const ImageTransition *transitions);
VkImageLayout layoutForState(uint32_t state, BOOL depth);
BOOL makeImage(VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage, VkImage *image,
               VkDeviceMemory *memory);
void destroyImage(VkImage *image, VkDeviceMemory *memory);
void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to);
struct FfxApiResource resourceFromImage(VkImage image, VkFormat format, uint32_t width, uint32_t height,
                                        uint32_t state);
float envFloat(const char *name, float fallback);
BOOL envFlag(const char *name, BOOL fallback);

/* ffxFrameGeneration.c */
ffxReturnCode_t frameGenerationCreate(ffxContext *context, const ffxCreateContextDescHeader *desc);
ffxReturnCode_t frameGenerationDestroy(ContextHeader *context);
ffxReturnCode_t frameGenerationConfigure(ContextHeader *context, const ffxConfigureDescHeader *desc);
ffxReturnCode_t frameGenerationQuery(ContextHeader *context, ffxQueryDescHeader *desc);
ffxReturnCode_t frameGenerationDispatch(ContextHeader *context, const ffxDispatchDescHeader *desc);

#ifdef KKFFX_DX12
struct FrameGeneration;
typedef struct SwapChainD3D12 SwapChainD3D12;

/* ffxProvider.c */
BOOL dx12Open(ID3D12Device *device);
void fullBarrier(VkCommandBuffer commandBuffer);
D3D12_RESOURCE_STATES d3d12StateFor(uint32_t state);   /* AMD's ffxGetDX12StateFromResourceState */
uint32_t ffxFormatForDxgi(DXGI_FORMAT format);         /* ffxApiGetSurfaceFormatDX12 is C++ only */
struct FfxApiResource resourceFromD3D12(ID3D12Resource *resource, uint32_t state);
typedef struct {
   ID3D12Resource *resource;
   D3D12_RESOURCE_STATES from, to;
} D3D12Transition;
/* Transitions recorded in one ResourceBarrier call (vkd3d flushes its barriers per call); unchanged states are left
 * out */
void d3d12Transitions(ID3D12GraphicsCommandList *list, uint32_t count, const D3D12Transition *transitions);

/* ffxSwapChainD3D12.c: the frame generation swapchain, a proxy IDXGISwapChain4 */
ffxReturnCode_t swapChainD3D12Create(ffxContext *context, const ffxCreateContextDescHeader *desc);
ffxReturnCode_t swapChainD3D12Destroy(ContextHeader *context);
ffxReturnCode_t swapChainD3D12Configure(ContextHeader *context, const ffxConfigureDescHeader *desc);
ffxReturnCode_t swapChainD3D12Query(ContextHeader *context, ffxQueryDescHeader *desc);
ffxReturnCode_t swapChainD3D12Dispatch(ContextHeader *context, const ffxDispatchDescHeader *desc);
SwapChainD3D12 *swapChainD3D12From(void *dxgiSwapChain); /* NULL unless it is one of ours */
BOOL swapChainD3D12Ref(SwapChainD3D12 *swapchain);       /* a reference, unless the last one is already gone */
void swapChainD3D12Unref(SwapChainD3D12 *swapchain);
void swapChainD3D12Attach(SwapChainD3D12 *swapchain, struct FrameGeneration *fg); /* presents use fg from now on */
void swapChainD3D12Detach(SwapChainD3D12 *swapchain, struct FrameGeneration *fg); /* ... no longer, if they did */
void swapChainD3D12WaitIdle(SwapChainD3D12 *swapchain); /* our GPU work done; without the swapchain's lock, so fgLock
                                                         * may be held */

/* ffxFrameGeneration.c, for the swapchain's presents (called with the swapchain's lock held) */
typedef struct FrameGenerationPresent {
   uint64_t frameID; /* in: the present count; out: the prepared frame's, when there is one */
   FfxApiPresentCallbackFunc presentCallback;
   void *presentCallbackContext;
} FrameGenerationPresent;
BOOL frameGenerationBegin(struct FrameGeneration *fg, FrameGenerationPresent *present); /* TRUE: generate */
ffxReturnCode_t frameGenerationGenerate(struct FrameGeneration *fg, struct ffxDispatchDescFrameGeneration *dispatch);
void frameGenerationEnd(struct FrameGeneration *fg);
LONG frameGenerationInterpolations(struct FrameGeneration *fg);
/* Forgets the swapchain in every frame generation context (fg NULL) or in fg; the swapchain is going away */
void frameGenerationDetach(struct FrameGeneration *fg, SwapChainD3D12 *swapchain);
#endif

#endif /* KKFFX_H */
