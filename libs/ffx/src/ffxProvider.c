/*
 * crispier-ffx: an AMD FidelityFX API provider (amd_fidelityfx_vk.dll) for Crispier, Vulkan side.
 *
 * FSR 3.1 upscaling becomes a MetalFX temporal upscale and FSR frame generation a MetalFX frame interpolation, both
 * through Crispier's private NVX channel (kk_mfx_channel.h) on the game's own Vulkan device: every dispatch records
 * one vkCmdCuLaunchKernelNVX into the game's command buffer. Frame generation is in ffxFrameGeneration.c.
 *
 * The API is AMD's ffx-api (MIT, third_party/fidelityfx): five exports taking chains of typed descriptors.
 *
 * Environment:
 *   KK_FFX_LOG          log file, default C:\users\Public\crispier-ffx.log (appended)
 *   KK_FFX_PASSTHROUGH  Windows path of AMD's original DLL: log every call and hand it to that DLL instead
 *   KK_FFX_JITTER_X/Y   sign (or scale) applied to FSR's jitter before MetalFX (default 1)
 */

#include "kkffx.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Vk vk;
#ifdef KKFFX_DX12
KkVkd3d kkv;
#endif

/* ------------------------------------------------------------------------------------------------------------ */
/* Logging and environment */

static CRITICAL_SECTION logLock;
static FILE *logFile;
static ULONGLONG startTicks;

void logLine(const char *format, ...)
{
   EnterCriticalSection(&logLock);
   if (logFile) {
      fprintf(logFile, "[%8.3f t%05lu] ", (GetTickCount64() - startTicks) / 1000.0, GetCurrentThreadId());
      va_list args;
      va_start(args, format);
      vfprintf(logFile, format, args);
      va_end(args);
      fputc('\n', logFile);
      fflush(logFile);
   }
   LeaveCriticalSection(&logLock);
}

BOOL logThrottled(LONG *counter)
{
   LONG count = InterlockedIncrement(counter);
   return count <= 3 || count % 3600 == 0;
}

static void openLog(void)
{
   char logPath[MAX_PATH];
   DWORD length = GetEnvironmentVariableA("KK_FFX_LOG", logPath, sizeof(logPath));
   if (length == 0 || length >= sizeof(logPath))
      strcpy(logPath, "C:\\users\\Public\\crispier-ffx.log");
   logFile = fopen(logPath, "a");
}

/* Variables are read once: some are looked up every frame, and under Wine each lookup takes the PEB lock and scans the
 * whole environment. Callers pass string literals, so the name pointer is the key. */
static struct {
   const char *name;
   BOOL set;
   char value[32];
} envCache[32];
static SRWLOCK envLock = SRWLOCK_INIT;

static const char *envValue(const char *name)
{
   AcquireSRWLockShared(&envLock);
   for (unsigned i = 0; i < ARRAYSIZE(envCache) && envCache[i].name; i++)
      if (envCache[i].name == name) {
         const char *value = envCache[i].set ? envCache[i].value : NULL;
         ReleaseSRWLockShared(&envLock);
         return value;
      }
   ReleaseSRWLockShared(&envLock);

   char value[32];
   const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
   const BOOL set = length > 0 && length < sizeof(value);
   AcquireSRWLockExclusive(&envLock);
   for (unsigned i = 0; i < ARRAYSIZE(envCache); i++)
      if (!envCache[i].name || envCache[i].name == name) {
         if (!envCache[i].name) {
            envCache[i].set = set;
            memcpy(envCache[i].value, value, set ? length + 1 : 0);
            envCache[i].name = name;
         }
         const char *cached = envCache[i].set ? envCache[i].value : NULL;
         ReleaseSRWLockExclusive(&envLock);
         return cached;
      }
   ReleaseSRWLockExclusive(&envLock);
   return NULL; /* more variables than slots: never the case, read as unset */
}

float envFloat(const char *name, float fallback)
{
   const char *value = envValue(name);
   return value ? (float)atof(value) : fallback;
}

BOOL envFlag(const char *name, BOOL fallback)
{
   const char *value = envValue(name);
   return value ? value[0] == '1' || value[0] == 'y' || value[0] == 'Y' : fallback;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Pass-through to AMD's original (KK_FFX_PASSTHROUGH), for comparison runs */

static struct {
   HMODULE module;
   PfnFfxCreateContext createContext;
   PfnFfxDestroyContext destroyContext;
   PfnFfxConfigure configure;
   PfnFfxQuery query;
   PfnFfxDispatch dispatch;
} amd;

/* What AMD's runtime asks the device for: names that come back NULL are logged */
static PFN_vkGetDeviceProcAddr gameGdpa;
static PFN_vkVoidFunction VKAPI_CALL loggingGdpa(VkDevice device, const char *name)
{
   PFN_vkVoidFunction function = gameGdpa(device, name);
   if (!function)
      logLine("   AMD asked for %s: not there", name);
   return function;
}

/* AMD's runtime explains its failures through a create description's message callback */
static void amdMessage(uint32_t type, const wchar_t *message)
{
   logLine("   AMD %s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
}

static void loadPassthrough(void)
{
   wchar_t path[MAX_PATH];
   DWORD length = GetEnvironmentVariableW(L"KK_FFX_PASSTHROUGH", path, MAX_PATH);
   if (length == 0 || length >= MAX_PATH)
      return;
   amd.module = LoadLibraryW(path);
   if (amd.module) {
      amd.createContext = (PfnFfxCreateContext)(void *)GetProcAddress(amd.module, "ffxCreateContext");
      amd.destroyContext = (PfnFfxDestroyContext)(void *)GetProcAddress(amd.module, "ffxDestroyContext");
      amd.configure = (PfnFfxConfigure)(void *)GetProcAddress(amd.module, "ffxConfigure");
      amd.query = (PfnFfxQuery)(void *)GetProcAddress(amd.module, "ffxQuery");
      amd.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(amd.module, "ffxDispatch");
   }
   if (!amd.createContext || !amd.destroyContext || !amd.configure || !amd.query || !amd.dispatch) {
      logLine("pass-through: couldn't load %ls (error %lu); MetalFX provider instead", path, GetLastError());
      memset(&amd, 0, sizeof(amd));
      return;
   }
   logLine("pass-through: every call goes to %ls", path);
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Descriptor names, for the log */

static const char *descName(uint64_t type)
{
   switch (type) {
   case FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1: return "ConfigureGlobalDebug1";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED: return "CreateBackendVK(deprecated)";
   case FFX_API_QUERY_DESC_TYPE_GET_VERSIONS: return "QueryGetVersions";
   case FFX_API_DESC_TYPE_OVERRIDE_VERSION: return "OverrideVersion";
   case FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION: return "QueryGetProviderVersion";
   case FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG: return "ConfigureGlobalDebug";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK: return "CreateBackendVK";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_ALLOCATION_CALLBACKS: return "CreateBackendVKAllocationCallbacks";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE: return "CreateUpscale";
   case FFX_API_DISPATCH_DESC_TYPE_UPSCALE: return "DispatchUpscale";
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE: return "QueryUpscaleRatioFromQualityMode";
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE: return "QueryRenderResolutionFromQualityMode";
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT: return "QueryJitterPhaseCount";
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET: return "QueryJitterOffset";
   case FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK: return "DispatchGenerateReactiveMask";
   case FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE: return "ConfigureUpscaleKeyValue";
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE: return "QueryUpscaleGpuMemory";
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE_V2: return "QueryUpscaleGpuMemoryV2";
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS: return "QueryUpscaleResourceRequirements";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION: return "CreateUpscaleVersion";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION: return "CreateFrameGeneration";
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION: return "ConfigureFrameGeneration";
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION: return "DispatchFrameGeneration";
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE: return "DispatchFrameGenerationPrepare";
   case FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT: return "CallbackFrameGenerationPresent";
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_KEYVALUE: return "ConfigureFrameGenerationKeyValue";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE: return "QueryFrameGenerationGpuMemory";
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION_REGISTERDISTORTIONRESOURCE: return "ConfigureFrameGenerationDistortion";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS: return "CreateFrameGenerationHudless";
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_CAMERAINFO: return "DispatchFrameGenerationPrepareCameraInfo";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2: return "QueryFrameGenerationGpuMemoryV2";
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2: return "DispatchFrameGenerationPrepareV2";
   case FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT_PREMUL_ALPHA: return "CallbackPresentPremulAlpha";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION: return "CreateFrameGenerationVersion";
   case FFX_API_FRAME_GENERATION_CONFIG: return "FrameGenerationConfig";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK: return "CreateFgSwapchainVK";
   case FFX_API_CONFIGURE_DESC_TYPE_FGSWAPCHAIN_REGISTERUIRESOURCE_VK: return "ConfigureFgSwapchainRegisterUiVK";
   case FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_INTERPOLATIONCOMMANDLIST_VK: return "QueryFgSwapchainInterpolationCommandListVK";
   case FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_INTERPOLATIONTEXTURE_VK: return "QueryFgSwapchainInterpolationTextureVK";
   case FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK: return "QueryFgSwapchainFunctionsVK";
   case FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK: return "DispatchFgSwapchainWaitForPresentsVK";
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_VK: return "ConfigureFgSwapchainKeyValueVK";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_VK: return "QueryFgSwapchainGpuMemoryVK";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK: return "CreateFgSwapchainVersionVK";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_VK_V2: return "QueryFgSwapchainGpuMemoryVKV2";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_MODE_VK: return "CreateFgSwapchainModeVK";
#ifdef KKFFX_DX12
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12: return "CreateBackendDX12";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12: return "CreateFgSwapchainWrapDX12";
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12: return "ConfigureFgSwapchainRegisterUiDX12";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONCOMMANDLIST_DX12: return "QueryFgSwapchainInterpolationCommandListDX12";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_INTERPOLATIONTEXTURE_DX12: return "QueryFgSwapchainInterpolationTextureDX12";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_NEW_DX12: return "CreateFgSwapchainNewDX12";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12: return "CreateFgSwapchainForHwndDX12";
   case FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12: return "DispatchFgSwapchainWaitForPresentsDX12";
   case FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_KEYVALUE_DX12: return "ConfigureFgSwapchainKeyValueDX12";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12: return "QueryFgSwapchainGpuMemoryDX12";
   case FFX_API_QUERY_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_GPU_MEMORY_USAGE_DX12_V2: return "QueryFgSwapchainGpuMemoryDX12V2";
   case FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12: return "CreateFgSwapchainVersionDX12";
#endif
   default: return "?";
   }
}

/* The next header of a chain, or NULL. Games don't always clear pNext (DOOM: The Dark Ages passes descriptors whose
 * pNext holds unrelated data, which AMD's runtime never follows), so only plausible pointers are followed. */
const ffxApiHeader *nextDesc(const ffxApiHeader *header)
{
   const uintptr_t next = (uintptr_t)header->pNext;
   if (!next || (next & 7) || next < 0x10000 || next > 0x7fffffffffffull)
      return NULL;
   return (const ffxApiHeader *)next;
}

static void describeChain(char *buffer, size_t size, const ffxApiHeader *header)
{
   size_t used = 0;
   buffer[0] = 0;
   for (int i = 0; header && i < 16 && used + 1 < size; header = nextDesc(header), i++) {
      int written = snprintf(buffer + used, size - used, "%s%s(0x%llx)", i ? " -> " : "", descName(header->type),
                             (unsigned long long)header->type);
      if (written < 0)
         break;
      used += (size_t)written;
      if (header->pNext && !nextDesc(header)) {
         written = snprintf(buffer + used, size - used, " (pNext %p ignored)", (void *)header->pNext);
         if (written > 0)
            used += (size_t)written;
      }
   }
}

static const ffxApiHeader *findDesc(const ffxApiHeader *header, uint64_t type)
{
   for (int i = 0; header && i < 16; header = nextDesc(header), i++)
      if (header->type == type)
         return header;
   return NULL;
}

/* Call counts per descriptor type, for throttled logging of per-frame calls */
static LONG callCounts[64];
static LONG *callCounter(uint64_t type)
{
   return &callCounts[((type >> 16) * 31 + (type & 0xff)) % 64];
}

static void logResource(const char *name, const struct FfxApiResource *resource)
{
   if (!resource->resource) {
      logLine("      %s: none", name);
      return;
   }
   logLine("      %s: image %p %ux%u format %u type %u usage 0x%x state 0x%x", name, resource->resource,
           resource->description.width, resource->description.height, resource->description.format,
           resource->description.type, resource->description.usage, resource->state);
}

/* ------------------------------------------------------------------------------------------------------------ */
/* The game's device */

BOOL vkInit(VkDevice device, VkPhysicalDevice physicalDevice, PFN_vkGetDeviceProcAddr gdpa)
{
   if (!device)
      return FALSE;
   HMODULE vulkanDll = GetModuleHandleA("vulkan-1.dll");
   if (!vulkanDll)
      vulkanDll = LoadLibraryA("vulkan-1.dll");
   if (!gdpa)
      gdpa = vulkanDll ? (PFN_vkGetDeviceProcAddr)(void *)GetProcAddress(vulkanDll, "vkGetDeviceProcAddr") : NULL;
   if (!gdpa)
      return FALSE;
   EnterCriticalSection(&vk.lock);
   if (vk.device == device && vk.ready) {
      LeaveCriticalSection(&vk.lock);
      return TRUE;
   }
   if (vk.device && vk.device != device)
      logLine("   a new VkDevice %p (was %p)", (void *)device, (void *)vk.device);
   vk.device = device;
   vk.physicalDevice = physicalDevice;
   vk.module = VK_NULL_HANDLE;
   vk.upscaleFunction = VK_NULL_HANDLE;
   vk.interpolateFunction = VK_NULL_HANDLE;
#define KKFFX_LOAD(name) vk.name = (PFN_##name)(void *)gdpa(device, #name);
   KKFFX_DEVICE_FUNCTIONS(KKFFX_LOAD)
#undef KKFFX_LOAD
   vk.vkGetPhysicalDeviceMemoryProperties =
      (PFN_vkGetPhysicalDeviceMemoryProperties)(void *)GetProcAddress(vulkanDll, "vkGetPhysicalDeviceMemoryProperties");
   vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(void *)GetProcAddress(
      vulkanDll, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
   vk.ready = vk.vkCreateCuModuleNVX && vk.vkCreateCuFunctionNVX && vk.vkCmdCuLaunchKernelNVX &&
              vk.vkGetImageViewHandle64NVX && vk.vkCreateImageView && vk.vkGetPhysicalDeviceMemoryProperties;
   LeaveCriticalSection(&vk.lock);
   if (!vk.ready)
      logLine("   the device lacks VK_NVX_binary_import / VK_NVX_image_view_handle (is this Crispier?)");
   else
      logLine("   device %p ready: MetalFX through the Crispier NVX channel", (void *)device);
   return vk.ready;
}

BOOL ensureFunction(const char *name, VkCuFunctionNVX *function)
{
   EnterCriticalSection(&vk.lock);
   VkResult result = VK_SUCCESS;
   if (vk.ready && !vk.module) {
      const VkCuModuleCreateInfoNVX moduleInfo = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, NULL,
                                                  strlen(KK_MFX_MODULE_MAGIC), KK_MFX_MODULE_MAGIC};
      result = vk.vkCreateCuModuleNVX(vk.device, &moduleInfo, NULL, &vk.module);
      if (result != VK_SUCCESS)
         vk.module = VK_NULL_HANDLE;
   }
   if (vk.ready && vk.module && !*function) {
      const VkCuFunctionCreateInfoNVX functionInfo = {VK_STRUCTURE_TYPE_CU_FUNCTION_CREATE_INFO_NVX, NULL, vk.module,
                                                      name};
      result = vk.vkCreateCuFunctionNVX(vk.device, &functionInfo, NULL, function);
      if (result != VK_SUCCESS)
         *function = VK_NULL_HANDLE;
   }
   if (result != VK_SUCCESS)
      logLine("   creating the MetalFX function %s failed (VkResult %d); is this Crispier?", name, result);
   BOOL ok = *function != VK_NULL_HANDLE;
   LeaveCriticalSection(&vk.lock);
   return ok;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Resources: FfxApiResource holds a VkImage and an FFX description, the NVX channel takes image views */

BOOL isDepthFormat(VkFormat format)
{
   return format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
          format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D16_UNORM_S8_UINT ||
          format == VK_FORMAT_X8_D24_UNORM_PACK32;
}

/* The VkFormat behind an FFX description. Depth images come in as their color equivalent with the DEPTHTARGET
 * usage (ffxApiGetImageResourceDescriptionVK), which picks the depth format back. */
VkFormat vkFormatFor(const struct FfxApiResource *resource)
{
   const uint32_t usage = resource->description.usage;
   const BOOL depth = (usage & FFX_API_RESOURCE_USAGE_DEPTHTARGET) != 0;
   const BOOL stencil = (usage & FFX_API_RESOURCE_USAGE_STENCILTARGET) != 0;
   switch (resource->description.format) {
   case FFX_API_SURFACE_FORMAT_R32G32B32A32_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
   case FFX_API_SURFACE_FORMAT_R32G32B32A32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
   case FFX_API_SURFACE_FORMAT_R16G16B16A16_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
   case FFX_API_SURFACE_FORMAT_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
   case FFX_API_SURFACE_FORMAT_R32G32_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
   case FFX_API_SURFACE_FORMAT_R32G32_UINT: return VK_FORMAT_R32G32_UINT;
   case FFX_API_SURFACE_FORMAT_R8_UINT: return stencil ? VK_FORMAT_S8_UINT : VK_FORMAT_R8_UINT;
   case FFX_API_SURFACE_FORMAT_R32_UINT: return depth ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_R32_UINT;
   case FFX_API_SURFACE_FORMAT_R8G8B8A8_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
   case FFX_API_SURFACE_FORMAT_R8G8B8A8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
   case FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
   case FFX_API_SURFACE_FORMAT_B8G8R8A8_TYPELESS:
   case FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
   case FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
   case FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
   case FFX_API_SURFACE_FORMAT_R10G10B10A2_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   case FFX_API_SURFACE_FORMAT_R16G16_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
   case FFX_API_SURFACE_FORMAT_R16G16_UINT: return VK_FORMAT_R16G16_UINT;
   case FFX_API_SURFACE_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
   case FFX_API_SURFACE_FORMAT_R16_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
   case FFX_API_SURFACE_FORMAT_R16_UINT: return VK_FORMAT_R16_UINT;
   case FFX_API_SURFACE_FORMAT_R16_UNORM: return depth ? (stencil ? VK_FORMAT_D16_UNORM_S8_UINT : VK_FORMAT_D16_UNORM)
                                                       : VK_FORMAT_R16_UNORM;
   case FFX_API_SURFACE_FORMAT_R16_SNORM: return VK_FORMAT_R16_SNORM;
   case FFX_API_SURFACE_FORMAT_R8_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
   case FFX_API_SURFACE_FORMAT_R8_SNORM: return VK_FORMAT_R8_SNORM;
   case FFX_API_SURFACE_FORMAT_R8G8_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
   case FFX_API_SURFACE_FORMAT_R8G8_UINT: return VK_FORMAT_R8G8_UINT;
   case FFX_API_SURFACE_FORMAT_R32_TYPELESS:
   case FFX_API_SURFACE_FORMAT_R32_FLOAT: return depth ? (stencil ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT)
                                                       : VK_FORMAT_R32_SFLOAT;
   case FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
   default: return VK_FORMAT_UNDEFINED;
   }
}

/* Views made for dispatches. Each lives for the next viewRingSize views (tens of frames), then is destroyed: the
 * game's images come and go, so caching views by VkImage could hand out a view of a destroyed image. */
enum { viewRingSize = 512 };
static VkImageView viewRing[viewRingSize];
static unsigned viewRingNext;
static LONG viewFailures;

static void retireView(VkImageView view)
{
   EnterCriticalSection(&vk.lock);
   VkImageView old = viewRing[viewRingNext];
   viewRing[viewRingNext] = view;
   viewRingNext = (viewRingNext + 1) % viewRingSize;
   LeaveCriticalSection(&vk.lock);
   if (old)
      vk.vkDestroyImageView(vk.device, old, NULL);
}

static void destroyViews(void)
{
   for (unsigned i = 0; i < viewRingSize; i++) {
      if (viewRing[i])
         vk.vkDestroyImageView(vk.device, viewRing[i], NULL);
      viewRing[i] = VK_NULL_HANDLE;
   }
   viewRingNext = 0;
}

static VkFormat linearFormat(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
   case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
   default: return format;
   }
}

#ifdef KKFFX_DX12
/* vkd3d's own format, except where the game declares how to read a typeless image (vkd3d makes those mutable) */
static VkFormat dx12ViewFormat(const struct FfxApiResource *resource, const KkVkd3dImage *image)
{
   const VkFormat own = kkv_view_format(image), declared = vkFormatFor(resource);
   const BOOL useDeclared = image->format != VK_FORMAT_UNDEFINED && own != VK_FORMAT_UNDEFINED &&
                         declared != VK_FORMAT_UNDEFINED && !isDepthFormat(own) && !isDepthFormat(declared);
   switch (image->dxgiFormat) {
   case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R32G32_TYPELESS:
   case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R16G16_TYPELESS:
   case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R16_TYPELESS:
   case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      return useDeclared ? declared : own;
   default:
      return own;
   }
}
#endif

uint64_t resourceHandle(const struct FfxApiResource *resource, BOOL storage)
{
#ifdef KKFFX_DX12
   KkVkd3dImage image;
   if (!resource->resource || !vk.ready || !kkv_image(&kkv, resource->resource, &image))
      return 0;
   VkFormat format = dx12ViewFormat(resource, &image);
#else
   if (!resource->resource || !vk.ready)
      return 0;
   VkFormat format = vkFormatFor(resource);
#endif
   if (format == VK_FORMAT_UNDEFINED) {
      if (InterlockedIncrement(&viewFailures) <= 16)
         logLine("   no VkFormat for FFX format %u", resource->description.format);
      return 0;
   }
   /* Storage views can't be sRGB; the driver writes the image itself anyway */
   if (storage)
      format = linearFormat(format);
   /* Inputs only need sampling, so the driver makes one Metal view for them instead of one per usage the image has.
    * Outputs keep the image's usages: the channel writes through the image, and a usage the image lacks isn't
    * allowed (crispier-ffx's own generated image has no storage usage). */
   const VkImageViewUsageCreateInfo usage = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
                                             VK_IMAGE_USAGE_SAMPLED_BIT};
   const VkImageViewCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .pNext = storage ? NULL : &usage,
#ifdef KKFFX_DX12
      .image = image.image,
#else
      .image = (VkImage)resource->resource,
#endif
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {isDepthFormat(format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   VkImageView view = VK_NULL_HANDLE;
   VkResult result = vk.vkCreateImageView(vk.device, &info, NULL, &view);
   if (result != VK_SUCCESS) {
      if (InterlockedIncrement(&viewFailures) <= 16)
         logLine("   vkCreateImageView failed (%d) for image %p format %d", result, resource->resource, format);
      return 0;
   }
   const VkImageViewHandleInfoNVX handleInfo = {
      VK_STRUCTURE_TYPE_IMAGE_VIEW_HANDLE_INFO_NVX, NULL, view,
      storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_NULL_HANDLE};
   uint64_t handle = vk.vkGetImageViewHandle64NVX(vk.device, &handleInfo);
   retireView(view);
   return handle;
}

VkImageLayout layoutForState(uint32_t state, BOOL depth)
{
   if (state & FFX_API_RESOURCE_STATE_UNORDERED_ACCESS)
      return VK_IMAGE_LAYOUT_GENERAL;
   if (state & (FFX_API_RESOURCE_STATE_COMPUTE_READ | FFX_API_RESOURCE_STATE_PIXEL_READ))
      return (state & FFX_API_RESOURCE_STATE_COPY_SRC) ? VK_IMAGE_LAYOUT_GENERAL
                                                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   if (state & FFX_API_RESOURCE_STATE_COPY_SRC)
      return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   if (state & FFX_API_RESOURCE_STATE_COPY_DEST)
      return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   if (state & FFX_API_RESOURCE_STATE_PRESENT)
      return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
   if (state & FFX_API_RESOURCE_STATE_RENDER_TARGET)
      return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   if (state & FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT)
      return depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
   return VK_IMAGE_LAYOUT_GENERAL;
}

static uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags)
{
   VkPhysicalDeviceMemoryProperties properties;
   vk.vkGetPhysicalDeviceMemoryProperties(vk.physicalDevice, &properties);
   for (uint32_t i = 0; i < properties.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags)
         return i;
   for (uint32_t i = 0; i < properties.memoryTypeCount; i++)
      if (bits & (1u << i))
         return i;
   return 0;
}

BOOL makeImage(VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage, VkImage *image,
               VkDeviceMemory *memory)
{
   const VkImageCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = format,
      .extent = {width, height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   *image = VK_NULL_HANDLE;
   *memory = VK_NULL_HANDLE;
   VkResult result = vk.vkCreateImage(vk.device, &info, NULL, image);
   if (result == VK_SUCCESS) {
      VkMemoryRequirements requirements;
      vk.vkGetImageMemoryRequirements(vk.device, *image, &requirements);
      const VkMemoryAllocateInfo allocateInfo = {
         VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, requirements.size,
         memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      result = vk.vkAllocateMemory(vk.device, &allocateInfo, NULL, memory);
      if (result == VK_SUCCESS)
         result = vk.vkBindImageMemory(vk.device, *image, *memory, 0);
   }
   if (result != VK_SUCCESS) {
      logLine("   creating a %ux%u image (format %d, usage 0x%x) failed: %d", width, height, format, usage, result);
      destroyImage(image, memory);
      return FALSE;
   }
   return TRUE;
}

void destroyImage(VkImage *image, VkDeviceMemory *memory)
{
   if (*image)
      vk.vkDestroyImage(vk.device, *image, NULL);
   if (*memory)
      vk.vkFreeMemory(vk.device, *memory, NULL);
   *image = VK_NULL_HANDLE;
   *memory = VK_NULL_HANDLE;
}

/* Barriers recorded together: each vkCmdPipelineBarrier is a point where the GPU drains, so callers pass the ones they
 * have at the same point in one call */
void imageBarriers(VkCommandBuffer cmd, uint32_t count, const ImageTransition *transitions)
{
   VkImageMemoryBarrier barriers[4];
   for (uint32_t i = 0; i < count && i < 4; i++)
      barriers[i] = (VkImageMemoryBarrier){
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
         .oldLayout = transitions[i].from,
         .newLayout = transitions[i].to,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = transitions[i].image,
         .subresourceRange = {transitions[i].aspect, 0, 1, 0, 1},
      };
   vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                           NULL, count < 4 ? count : 4, barriers);
}

void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to)
{
   const VkImageMemoryBarrier barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = {aspect, 0, 1, 0, 1},
   };
   vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                           NULL, 1, &barrier);
}

/* ffxApiGetSurfaceFormatVK is C++ only in the FFX headers */
static uint32_t ffxFormatFor(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_R32G32B32A32_SFLOAT: return FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT;
   case VK_FORMAT_R16G16B16A16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
   case VK_FORMAT_R32G32_SFLOAT: return FFX_API_SURFACE_FORMAT_R32G32_FLOAT;
   case VK_FORMAT_R8G8B8A8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
   case VK_FORMAT_R8G8B8A8_SRGB: return FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB;
   case VK_FORMAT_B8G8R8A8_UNORM: return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
   case VK_FORMAT_B8G8R8A8_SRGB: return FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB;
   case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
   case VK_FORMAT_R16G16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
   case VK_FORMAT_R16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16_FLOAT;
   case VK_FORMAT_R16_UNORM:
   case VK_FORMAT_D16_UNORM: return FFX_API_SURFACE_FORMAT_R16_UNORM;
   case VK_FORMAT_R8_UNORM: return FFX_API_SURFACE_FORMAT_R8_UNORM;
   case VK_FORMAT_R8G8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8_UNORM;
   case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_D32_SFLOAT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
   case VK_FORMAT_R32_UINT:
   case VK_FORMAT_D24_UNORM_S8_UINT: return FFX_API_SURFACE_FORMAT_R32_UINT;
   default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
   }
}

struct FfxApiResource resourceFromImage(VkImage image, VkFormat format, uint32_t width, uint32_t height, uint32_t state)
{
   struct FfxApiResource resource = {0};
   resource.resource = (void *)image;
   resource.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
   resource.description.format = ffxFormatFor(format);
   resource.description.width = width;
   resource.description.height = height;
   resource.description.depth = 1;
   resource.description.mipCount = 1;
   resource.description.usage = FFX_API_RESOURCE_USAGE_UAV |
                                (isDepthFormat(format) ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : 0) |
                                (format == VK_FORMAT_D32_SFLOAT_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT
                                    ? FFX_API_RESOURCE_USAGE_STENCILTARGET
                                    : 0);
   resource.state = state;
   return resource;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Upscaling */

typedef struct Upscale {
   ContextHeader header;
   uint32_t flags; /* FfxApiCreateContextUpscaleFlags */
   struct FfxApiDimensions2D maxRenderSize;
   struct FfxApiDimensions2D maxUpscaleSize;
   ffxApiMessage message;
   LONG dispatches;
   uint32_t lastRenderWidth, lastRenderHeight;
   LONG renderSizeChanges;
} Upscale;

static LONG nextContextId;

/* FSR 3.1's ratios. MetalFX tops out at 3x, so Ultra Performance sits right at its limit and render sizes are
 * rounded up, never down. */
static float upscaleRatio(uint32_t qualityMode)
{
   switch (qualityMode) {
   case FFX_UPSCALE_QUALITY_MODE_NATIVEAA: return 1.0f;
   case FFX_UPSCALE_QUALITY_MODE_QUALITY: return 1.5f;
   case FFX_UPSCALE_QUALITY_MODE_BALANCED: return 1.7f;
   case FFX_UPSCALE_QUALITY_MODE_PERFORMANCE: return 2.0f;
   case FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE: return 3.0f;
   default: return 0.0f;
   }
}

static uint32_t renderDimension(uint32_t display, float ratio)
{
   return (uint32_t)ceilf((float)display / ratio - 0.001f);
}

static int32_t jitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth)
{
   if (!renderWidth)
      return 1;
   const float ratio = (float)displayWidth / (float)renderWidth;
   return (int32_t)(8.0f * ratio * ratio);
}

static float halton(int32_t index, int32_t base)
{
   float f = 1.0f, result = 0.0f;
   for (int32_t i = index; i > 0;) {
      f /= (float)base;
      result += f * (float)(i % base);
      i = (int32_t)floorf((float)i / (float)base);
   }
   return result;
}

#ifdef KKFFX_DX12
/* The interop interface of the game's vkd3d-proton device; FALSE when it isn't one */
BOOL dx12Open(ID3D12Device *device)
{
   EnterCriticalSection(&vk.lock);
   BOOL ok = device && kkv.device == device;
   if (!ok) {
      kkv_close(&kkv);
      ok = kkv_open(device, &kkv);
   }
   LeaveCriticalSection(&vk.lock);
   if (!ok)
      logLine("   D3D12 device %p is not vkd3d-proton's (no ID3D12DXVKInteropDevice1)", (void *)device);
   return ok;
}

/* vkd3d ordered the game's work with its own barriers; MetalFX reads and writes outside them */
void fullBarrier(VkCommandBuffer commandBuffer)
{
   const VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   vk.vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                           &barrier, 0, NULL, 0, NULL);
}

/* An FFX resource state as a D3D12 one, AMD's way: GENERIC_READ (copy source + compute read) is D3D12's generic read,
 * other combinations are the OR of their bits */
D3D12_RESOURCE_STATES d3d12StateFor(uint32_t state)
{
   if (state == FFX_API_RESOURCE_STATE_COMMON)
      return D3D12_RESOURCE_STATE_COMMON;
   if (state == FFX_API_RESOURCE_STATE_GENERIC_READ)
      return D3D12_RESOURCE_STATE_GENERIC_READ;
   D3D12_RESOURCE_STATES result = D3D12_RESOURCE_STATE_COMMON;
   if (state & FFX_API_RESOURCE_STATE_UNORDERED_ACCESS)
      result |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   if (state & FFX_API_RESOURCE_STATE_COMPUTE_READ)
      result |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   if (state & FFX_API_RESOURCE_STATE_PIXEL_READ)
      result |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   if (state & FFX_API_RESOURCE_STATE_COPY_SRC)
      result |= D3D12_RESOURCE_STATE_COPY_SOURCE;
   if (state & FFX_API_RESOURCE_STATE_COPY_DEST)
      result |= D3D12_RESOURCE_STATE_COPY_DEST;
   if (state & FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT)
      result |= D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
   if (state & FFX_API_RESOURCE_STATE_RENDER_TARGET)
      result |= D3D12_RESOURCE_STATE_RENDER_TARGET;
   if (state & FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT)
      result |= D3D12_RESOURCE_STATE_DEPTH_WRITE;
   /* PRESENT is D3D12's COMMON: nothing to add */
   return result;
}

uint32_t ffxFormatForDxgi(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R32G32B32A32_TYPELESS: return FFX_API_SURFACE_FORMAT_R32G32B32A32_TYPELESS;
   case DXGI_FORMAT_R32G32B32A32_FLOAT: return FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT;
   case DXGI_FORMAT_R32G32B32A32_UINT: return FFX_API_SURFACE_FORMAT_R32G32B32A32_UINT;
   case DXGI_FORMAT_R16G16B16A16_TYPELESS: return FFX_API_SURFACE_FORMAT_R16G16B16A16_TYPELESS;
   case DXGI_FORMAT_R16G16B16A16_FLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
   case DXGI_FORMAT_R32G32_TYPELESS: return FFX_API_SURFACE_FORMAT_R32G32_TYPELESS;
   case DXGI_FORMAT_R32G32_FLOAT: return FFX_API_SURFACE_FORMAT_R32G32_FLOAT;
   case DXGI_FORMAT_R32G8X24_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
   case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
   case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_D24_UNORM_S8_UINT:
   case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return FFX_API_SURFACE_FORMAT_R32_UINT;
   case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
   case DXGI_FORMAT_X24_TYPELESS_G8_UINT: return FFX_API_SURFACE_FORMAT_R8_UINT;
   case DXGI_FORMAT_R10G10B10A2_TYPELESS: return FFX_API_SURFACE_FORMAT_R10G10B10A2_TYPELESS;
   case DXGI_FORMAT_R10G10B10A2_UNORM: return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
   case DXGI_FORMAT_R11G11B10_FLOAT: return FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
   case DXGI_FORMAT_R8G8B8A8_TYPELESS: return FFX_API_SURFACE_FORMAT_R8G8B8A8_TYPELESS;
   case DXGI_FORMAT_R8G8B8A8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB;
   case DXGI_FORMAT_R8G8B8A8_SNORM: return FFX_API_SURFACE_FORMAT_R8G8B8A8_SNORM;
   case DXGI_FORMAT_B8G8R8A8_TYPELESS: return FFX_API_SURFACE_FORMAT_B8G8R8A8_TYPELESS;
   case DXGI_FORMAT_B8G8R8A8_UNORM: return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB;
   case DXGI_FORMAT_R16G16_TYPELESS: return FFX_API_SURFACE_FORMAT_R16G16_TYPELESS;
   case DXGI_FORMAT_R16G16_FLOAT: return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
   case DXGI_FORMAT_R16G16_UINT: return FFX_API_SURFACE_FORMAT_R16G16_UINT;
   case DXGI_FORMAT_R32_UINT: return FFX_API_SURFACE_FORMAT_R32_UINT;
   case DXGI_FORMAT_R32_TYPELESS: return FFX_API_SURFACE_FORMAT_R32_TYPELESS;
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_R32_FLOAT: return FFX_API_SURFACE_FORMAT_R32_FLOAT;
   case DXGI_FORMAT_R8G8_UINT: return FFX_API_SURFACE_FORMAT_R8G8_UINT;
   case DXGI_FORMAT_R8G8_TYPELESS: return FFX_API_SURFACE_FORMAT_R8G8_TYPELESS;
   case DXGI_FORMAT_R8G8_UNORM: return FFX_API_SURFACE_FORMAT_R8G8_UNORM;
   case DXGI_FORMAT_R16_TYPELESS: return FFX_API_SURFACE_FORMAT_R16_TYPELESS;
   case DXGI_FORMAT_R16_FLOAT: return FFX_API_SURFACE_FORMAT_R16_FLOAT;
   case DXGI_FORMAT_R16_UINT: return FFX_API_SURFACE_FORMAT_R16_UINT;
   case DXGI_FORMAT_D16_UNORM:
   case DXGI_FORMAT_R16_UNORM: return FFX_API_SURFACE_FORMAT_R16_UNORM;
   case DXGI_FORMAT_R16_SNORM: return FFX_API_SURFACE_FORMAT_R16_SNORM;
   case DXGI_FORMAT_R8_TYPELESS: return FFX_API_SURFACE_FORMAT_R8_TYPELESS;
   case DXGI_FORMAT_R8_UNORM:
   case DXGI_FORMAT_A8_UNORM: return FFX_API_SURFACE_FORMAT_R8_UNORM;
   case DXGI_FORMAT_R8_SNORM: return FFX_API_SURFACE_FORMAT_R8_SNORM;
   case DXGI_FORMAT_R8_UINT: return FFX_API_SURFACE_FORMAT_R8_UINT;
   case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP;
   default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
   }
}

/* ffxApiGetResourceDX12: the texture's own description */
struct FfxApiResource resourceFromD3D12(ID3D12Resource *resource, uint32_t state)
{
   struct FfxApiResource result = {0};
   result.resource = resource;
   result.state = state;
   if (!resource)
      return result;
   D3D12_RESOURCE_DESC desc;
   resource->lpVtbl->GetDesc(resource, &desc);
   result.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
   result.description.format = ffxFormatForDxgi(desc.Format);
   result.description.width = (uint32_t)desc.Width;
   result.description.height = desc.Height;
   result.description.depth = 1;
   result.description.mipCount = 1;
   result.description.usage = FFX_API_RESOURCE_USAGE_UAV | FFX_API_RESOURCE_USAGE_RENDERTARGET |
                              ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? FFX_API_RESOURCE_USAGE_DEPTHTARGET
                                                                                      : 0);
   return result;
}

void d3d12Transitions(ID3D12GraphicsCommandList *list, uint32_t count, const D3D12Transition *transitions)
{
   D3D12_RESOURCE_BARRIER barriers[4];
   uint32_t used = 0;
   for (uint32_t i = 0; i < count && used < 4; i++) {
      if (!transitions[i].resource || transitions[i].from == transitions[i].to)
         continue;
      barriers[used] = (D3D12_RESOURCE_BARRIER){D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                                                D3D12_RESOURCE_BARRIER_FLAG_NONE};
      barriers[used].Transition = (D3D12_RESOURCE_TRANSITION_BARRIER){
         transitions[i].resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, transitions[i].from, transitions[i].to};
      used++;
   }
   if (used)
      list->lpVtbl->ResourceBarrier(list, used, barriers);
}
#endif

static ffxReturnCode_t upscaleCreate(ffxContext *context, const ffxCreateContextDescHeader *desc)
{
   const struct ffxCreateContextDescUpscale *create =
      (const void *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE);
#ifdef KKFFX_DX12
   /* Only the DX12 backend description: its allocation callbacks share the deprecated Vulkan backend's type */
   const struct ffxCreateBackendDX12Desc *backend =
      (const void *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12);
   if (!backend || !dx12Open(backend->device))
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   VkDevice device = kkv.vkDevice;
   VkPhysicalDevice physicalDevice = kkv.physicalDevice;
   PFN_vkGetDeviceProcAddr gdpa = NULL;
#else
   const struct ffxCreateBackendVKDesc *backend = (const void *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK);
   const struct ffxCreateBackendVKDesc_DEPRECATED *oldBackend =
      (const void *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED);
   VkDevice device = backend ? backend->deviceContext.vkDevice : oldBackend ? oldBackend->vkDevice : VK_NULL_HANDLE;
   VkPhysicalDevice physicalDevice =
      backend ? backend->deviceContext.vkPhysicalDevice : oldBackend ? oldBackend->vkPhysicalDevice : VK_NULL_HANDLE;
   PFN_vkGetDeviceProcAddr gdpa = backend ? backend->deviceContext.vkDeviceProcAddr
                                          : oldBackend ? oldBackend->vkDeviceProcAddr : NULL;
#endif
   logLine("   upscale: flags 0x%x, max render %ux%u, max upscale %ux%u, device %p", create->flags,
           create->maxRenderSize.width, create->maxRenderSize.height, create->maxUpscaleSize.width,
           create->maxUpscaleSize.height, (void *)device);
   if (!vkInit(device, physicalDevice, gdpa) || !ensureFunction(KK_MFX_FUNCTION_UPSCALE, &vk.upscaleFunction))
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   Upscale *upscale = calloc(1, sizeof(*upscale));
   if (!upscale)
      return FFX_API_RETURN_ERROR_MEMORY;
   upscale->header = (ContextHeader){KKFFX_CONTEXT_MAGIC, contextUpscale, (uint32_t)InterlockedIncrement(&nextContextId)};
   upscale->flags = create->flags;
   upscale->maxRenderSize = create->maxRenderSize;
   upscale->maxUpscaleSize = create->maxUpscaleSize;
   upscale->message = create->fpMessage;
   *context = upscale;
   logLine("   upscale context %u: MetalFX", upscale->header.id);
   return FFX_API_RETURN_OK;
}

static ffxReturnCode_t upscaleDispatch(Upscale *upscale, const struct ffxDispatchDescUpscale *dispatch)
{
   static LONG logCount;
   const BOOL logThis = logThrottled(&logCount);
   if (!dispatch->commandList)
      return FFX_API_RETURN_ERROR_PARAMETER;
   if (logThis) {
      logLine("   upscale %u dispatch: render %ux%u -> %ux%u, jitter %.4f,%.4f, mv scale %.3f,%.3f, sharpen %d %.2f, "
              "dt %.2f ms, pre-exposure %.3f, reset %d, near %.3f far %.1f fov %.3f, flags 0x%x",
              upscale->header.id, dispatch->renderSize.width, dispatch->renderSize.height, dispatch->upscaleSize.width,
              dispatch->upscaleSize.height, dispatch->jitterOffset.x, dispatch->jitterOffset.y,
              dispatch->motionVectorScale.x, dispatch->motionVectorScale.y, dispatch->enableSharpening,
              dispatch->sharpness, dispatch->frameTimeDelta, dispatch->preExposure, dispatch->reset,
              dispatch->cameraNear, dispatch->cameraFar, dispatch->cameraFovAngleVertical, dispatch->flags);
      logResource("color", &dispatch->color);
      logResource("depth", &dispatch->depth);
      logResource("motion", &dispatch->motionVectors);
      logResource("exposure", &dispatch->exposure);
      logResource("reactive", &dispatch->reactive);
      logResource("transparency", &dispatch->transparencyAndComposition);
      logResource("output", &dispatch->output);
   }
   const uint32_t outputWidth = dispatch->upscaleSize.width ? dispatch->upscaleSize.width : upscale->maxUpscaleSize.width;
   const uint32_t outputHeight =
      dispatch->upscaleSize.height ? dispatch->upscaleSize.height : upscale->maxUpscaleSize.height;
   const uint32_t createFlags = upscale->flags;
   const float sharpness = dispatch->enableSharpening ? fminf(fmaxf(dispatch->sharpness, 0.0f), 1.0f) : 0.0f;
   struct kk_mfx_upscale_params block = {
      .magic = KK_MFX_PARAMS_MAGIC,
      .version = KK_MFX_PARAMS_VERSION,
      .color = resourceHandle(&dispatch->color, FALSE),
      .depth = resourceHandle(&dispatch->depth, FALSE),
      .motion = resourceHandle(&dispatch->motionVectors, FALSE),
      .output = resourceHandle(&dispatch->output, TRUE),
      .exposure = (createFlags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE) ? 0 : resourceHandle(&dispatch->exposure, FALSE),
      .render_width = dispatch->renderSize.width,
      .render_height = dispatch->renderSize.height,
      .output_width = outputWidth,
      .output_height = outputHeight,
      .jitter_x = dispatch->jitterOffset.x * envFloat("KK_FFX_JITTER_X", 1.0f),
      .jitter_y = dispatch->jitterOffset.y * envFloat("KK_FFX_JITTER_Y", 1.0f),
      .mv_scale_x = dispatch->motionVectorScale.x,
      .mv_scale_y = dispatch->motionVectorScale.y,
      .pre_exposure = dispatch->preExposure > 0.0f ? dispatch->preExposure : 1.0f,
      .flags = ((createFlags & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE) ? KK_MFX_FLAG_IS_HDR : 0) |
               ((createFlags & FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS) ? 0 : KK_MFX_FLAG_MV_LOW_RES) |
               ((createFlags & FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) ? KK_MFX_FLAG_MV_JITTERED : 0) |
               ((createFlags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) ? KK_MFX_FLAG_DEPTH_INVERTED : 0) |
               ((createFlags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE) ? KK_MFX_FLAG_AUTO_EXPOSURE : 0) |
               (sharpness > 0.0f ? KK_MFX_FLAG_DO_SHARPENING : 0) | (dispatch->reset ? KK_MFX_FLAG_RESET : 0),
      .max_render_width = upscale->maxRenderSize.width,
      .max_render_height = upscale->maxRenderSize.height,
      .sharpness = sharpness,
   };
   LONG dispatches = InterlockedIncrement(&upscale->dispatches);
   if (dispatches > 1 && (block.render_width != upscale->lastRenderWidth ||
                          block.render_height != upscale->lastRenderHeight)) {
      LONG changes = InterlockedIncrement(&upscale->renderSizeChanges);
      if (changes <= 32 || changes % 1000 == 0)
         logLine("   upscale %u: render size %ux%u -> %ux%u at dispatch %ld (change %ld)", upscale->header.id,
                 upscale->lastRenderWidth, upscale->lastRenderHeight, block.render_width, block.render_height,
                 dispatches, changes);
   }
   upscale->lastRenderWidth = block.render_width;
   upscale->lastRenderHeight = block.render_height;
   if (dispatches % 1800 == 0)
      logLine("   upscale %u: %ld dispatches, render %ux%u -> %ux%u", upscale->header.id, dispatches, block.render_width,
              block.render_height, outputWidth, outputHeight);
   if (!block.color || !block.depth || !block.motion || !block.output) {
      if (dispatches <= 16)
         logLine("   upscale %u dispatch %ld: a required resource is missing (color %d depth %d motion %d output %d)",
                 upscale->header.id, dispatches, block.color != 0, block.depth != 0, block.motion != 0,
                 block.output != 0);
      return FFX_API_RETURN_ERROR_PARAMETER;
   }
   /* Crispier copies the block while recording (kk_mfx_channel.h), so the stack copy is enough */
   const VkCuLaunchInfoNVX launch = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, NULL, vk.upscaleFunction, 1, 1, 1, 1, 1, 1, 0,
                                     sizeof(block), (const void *const *)&block, 0, NULL};
#ifdef KKFFX_DX12
   /* The Vulkan command buffer behind the game's list, asked for on every dispatch: vkd3d may have moved on to
    * another one */
   VkCommandBuffer commandBuffer = kkv_begin(&kkv, (ID3D12GraphicsCommandList *)dispatch->commandList);
   if (!commandBuffer) {
      if (dispatches <= 16)
         logLine("   upscale %u dispatch %ld: no Vulkan command buffer behind list %p", upscale->header.id, dispatches,
                 dispatch->commandList);
      return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   }
   fullBarrier(commandBuffer);
   vk.vkCmdCuLaunchKernelNVX(commandBuffer, &launch);
   fullBarrier(commandBuffer);
   kkv_end(&kkv, (ID3D12GraphicsCommandList *)dispatch->commandList);
#else
   vk.vkCmdCuLaunchKernelNVX((VkCommandBuffer)dispatch->commandList, &launch);
#endif
   return FFX_API_RETURN_OK;
}

static ffxReturnCode_t upscaleQuery(Upscale *upscale, ffxQueryDescHeader *desc)
{
   switch (desc->type) {
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE: {
      struct ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode *query = (void *)desc;
      const float ratio = upscaleRatio(query->qualityMode);
      if (!ratio || !query->pOutUpscaleRatio)
         return FFX_API_RETURN_ERROR_PARAMETER;
      *query->pOutUpscaleRatio = ratio;
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE: {
      struct ffxQueryDescUpscaleGetRenderResolutionFromQualityMode *query = (void *)desc;
      const float ratio = upscaleRatio(query->qualityMode);
      if (!ratio)
         return FFX_API_RETURN_ERROR_PARAMETER;
      if (query->pOutRenderWidth)
         *query->pOutRenderWidth = renderDimension(query->displayWidth, ratio);
      if (query->pOutRenderHeight)
         *query->pOutRenderHeight = renderDimension(query->displayHeight, ratio);
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT: {
      struct ffxQueryDescUpscaleGetJitterPhaseCount *query = (void *)desc;
      if (!query->pOutPhaseCount)
         return FFX_API_RETURN_ERROR_PARAMETER;
      *query->pOutPhaseCount = jitterPhaseCount(query->renderWidth, query->displayWidth);
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET: {
      struct ffxQueryDescUpscaleGetJitterOffset *query = (void *)desc;
      const int32_t phaseCount = query->phaseCount > 0 ? query->phaseCount : 1;
      const int32_t index = ((query->index % phaseCount) + phaseCount) % phaseCount + 1;
      if (query->pOutX)
         *query->pOutX = halton(index, 2) - 0.5f;
      if (query->pOutY)
         *query->pOutY = halton(index, 3) - 0.5f;
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE: {
      struct ffxQueryDescUpscaleGetGPUMemoryUsage *query = (void *)desc;
      if (query->gpuMemoryUsageUpscaler)
         *query->gpuMemoryUsageUpscaler = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE_V2: {
      struct ffxQueryDescUpscaleGetGPUMemoryUsageV2 *query = (void *)desc;
      if (query->gpuMemoryUsageUpscaler)
         *query->gpuMemoryUsageUpscaler = (struct FfxApiEffectMemoryUsage){0, 0};
      return FFX_API_RETURN_OK;
   }
   case FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS: {
      struct ffxQueryDescUpscaleGetResourceRequirements *query = (void *)desc;
      query->required_resources = FFX_API_QUERY_RESOURCE_INPUT_COLOR | FFX_API_QUERY_RESOURCE_INPUT_DEPTH |
                                  FFX_API_QUERY_RESOURCE_INPUT_MV;
      query->optional_resources = FFX_API_QUERY_RESOURCE_INPUT_EXPOSURE;
      if (upscale && (upscale->flags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE))
         query->optional_resources = 0;
      return FFX_API_RETURN_OK;
   }
   default:
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   }
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Versions: one provider per effect */

static const char upscaleVersionName[] = "3.1.4 (MetalFX)";
static const char frameGenerationVersionName[] = "3.1.4 (MetalFX)";
static const char swapchainVersionName[] = "3.1.4 (MetalFX)";
static const uint64_t kkVersionId = 0x4B4B0314u; /* "KK" 3.1.4 */

static const char *versionNameFor(uint64_t createDescType)
{
   switch (createDescType & FFX_API_EFFECT_MASK) {
   case FFX_API_EFFECT_ID_UPSCALE: return upscaleVersionName;
#ifndef KKFFX_DX12
   case FFX_API_EFFECT_ID_FRAMEGENERATION: return frameGenerationVersionName;
   case FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN_VK: return swapchainVersionName;
#else
   /* KK_FFX_D3D12_FG=0: none, so games fall back to upscaling alone */
   case FFX_API_EFFECT_ID_FRAMEGENERATION:
      return envFlag("KK_FFX_D3D12_FG", TRUE) ? frameGenerationVersionName : NULL;
   case FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN:
      return envFlag("KK_FFX_D3D12_FG", TRUE) ? swapchainVersionName : NULL;
#endif
   default: return NULL;
   }
}

static ffxReturnCode_t globalQuery(ffxQueryDescHeader *desc)
{
   if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_VERSIONS) {
      struct ffxQueryDescGetVersions *query = (void *)desc;
      const char *name = versionNameFor(query->createDescType);
      const uint64_t available = name ? 1 : 0;
      if (!query->outputCount)
         return FFX_API_RETURN_ERROR_PARAMETER;
      if (query->versionIds || query->versionNames) {
         const uint64_t count = *query->outputCount < available ? *query->outputCount : available;
         if (count && query->versionIds)
            query->versionIds[0] = kkVersionId;
         if (count && query->versionNames)
            query->versionNames[0] = name;
         *query->outputCount = count;
      } else {
         *query->outputCount = available;
      }
      logLine("   versions for 0x%llx: %s", (unsigned long long)query->createDescType, name ? name : "none");
      return FFX_API_RETURN_OK;
   }
   return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

static ffxReturnCode_t providerVersion(ContextHeader *context, ffxQueryDescHeader *desc)
{
   struct ffxQueryGetProviderVersion *query = (void *)desc;
   query->versionId = kkVersionId;
   query->versionName = context->kind == contextUpscale          ? upscaleVersionName
                        : context->kind == contextFrameGeneration ? frameGenerationVersionName
                                                                  : swapchainVersionName;
   return FFX_API_RETURN_OK;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Exports */

static ContextHeader *ourContext(ffxContext *context)
{
   if (!context || !*context)
      return NULL;
   ContextHeader *header = *context;
   return header->magic == KKFFX_CONTEXT_MAGIC ? header : NULL;
}

static LONG liveContexts;

FFX_API_ENTRY ffxReturnCode_t ffxCreateContext(ffxContext *context, ffxCreateContextDescHeader *desc,
                                               const ffxAllocationCallbacks *memCb)
{
   char chain[512];
   describeChain(chain, sizeof(chain), desc);
   logLine("ffxCreateContext: %s", chain);
   if (!context || !desc)
      return FFX_API_RETURN_ERROR_PARAMETER;
   if (amd.createContext) {
      const struct ffxCreateContextDescFrameGenerationSwapChainVK *swapchain =
         (const void *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK);
      VkSwapchainKHR before = swapchain && swapchain->swapchain ? *swapchain->swapchain : VK_NULL_HANDLE;
      if (swapchain)
         logLine("   swapchain %p in, %ux%u format %d, %u images, present mode %d, queues game %p/%u submit %p, "
                 "async %p/%u, present %p/%u, acquire %p/%u", (void *)before, swapchain->createInfo.imageExtent.width,
                 swapchain->createInfo.imageExtent.height, swapchain->createInfo.imageFormat,
                 swapchain->createInfo.minImageCount, swapchain->createInfo.presentMode,
                 (void *)swapchain->gameQueue.queue, swapchain->gameQueue.familyIndex,
                 (void *)swapchain->gameQueue.submitFunc, (void *)swapchain->asyncComputeQueue.queue,
                 swapchain->asyncComputeQueue.familyIndex, (void *)swapchain->presentQueue.queue,
                 swapchain->presentQueue.familyIndex, (void *)swapchain->imageAcquireQueue.queue,
                 swapchain->imageAcquireQueue.familyIndex);
      /* AMD reports why a context fails through the create description's message callback */
      struct ffxCreateContextDescUpscale *upscale =
         (struct ffxCreateContextDescUpscale *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE);
      ffxApiMessage gameMessage = upscale ? upscale->fpMessage : NULL;
      if (upscale) {
         logLine("   upscale: flags 0x%x, max render %ux%u, max upscale %ux%u, game message callback %p", upscale->flags,
                 upscale->maxRenderSize.width, upscale->maxRenderSize.height, upscale->maxUpscaleSize.width,
                 upscale->maxUpscaleSize.height, (void *)gameMessage);
         upscale->fpMessage = amdMessage;
      }
      struct ffxCreateBackendVKDesc_DEPRECATED *oldBackend =
         (struct ffxCreateBackendVKDesc_DEPRECATED *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED);
      struct ffxCreateBackendVKDesc *backend =
         (struct ffxCreateBackendVKDesc *)findDesc(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK);
      PFN_vkGetDeviceProcAddr *gdpaSlot = oldBackend ? &oldBackend->vkDeviceProcAddr
                                          : backend  ? &backend->deviceContext.vkDeviceProcAddr
                                                     : NULL;
      PFN_vkGetDeviceProcAddr savedGdpa = gdpaSlot ? *gdpaSlot : NULL;
      if (savedGdpa) {
         gameGdpa = savedGdpa;
         *gdpaSlot = loggingGdpa;
      }
      ffxReturnCode_t result = amd.createContext(context, desc, memCb);
      if (savedGdpa)
         *gdpaSlot = savedGdpa;
      if (upscale)
         upscale->fpMessage = gameMessage;
      logLine("   AMD: %u, context %p", result, *context);
      if (swapchain && swapchain->swapchain)
         logLine("   swapchain out %p", (void *)*swapchain->swapchain);
      return result;
   }
   ffxReturnCode_t result;
   switch (desc->type & FFX_API_EFFECT_MASK) {
   case FFX_API_EFFECT_ID_UPSCALE:
      result = desc->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE ? upscaleCreate(context, desc)
                                                                       : FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
      break;
#ifdef KKFFX_DX12
   case FFX_API_EFFECT_ID_FRAMEGENERATION:
   case FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN:
      if (envFlag("KK_FFX_D3D12_FG", TRUE)) {
         result = frameGenerationCreate(context, desc);
      } else {
         logLine("   frame generation in D3D12 is off (KK_FFX_D3D12_FG=0)");
         result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
      }
      break;
#else
   case FFX_API_EFFECT_ID_FRAMEGENERATION:
   case FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN_VK:
      result = frameGenerationCreate(context, desc);
      break;
#endif
   default:
      result = FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
      break;
   }
   if (result == FFX_API_RETURN_OK)
      InterlockedIncrement(&liveContexts);
   logLine("   -> %u, context %p", result, result == FFX_API_RETURN_OK ? *context : NULL);
   return result;
}

FFX_API_ENTRY ffxReturnCode_t ffxDestroyContext(ffxContext *context, const ffxAllocationCallbacks *memCb)
{
   logLine("ffxDestroyContext %p", context ? *context : NULL);
   if (amd.destroyContext)
      return amd.destroyContext(context, memCb);
   ContextHeader *header = ourContext(context);
   if (!header)
      return FFX_API_RETURN_ERROR_PARAMETER;
   ffxReturnCode_t result = FFX_API_RETURN_OK;
   if (header->kind == contextUpscale) {
      header->magic = 0;
      free(header);
   } else {
      result = frameGenerationDestroy(header);
   }
   *context = NULL;
   if (InterlockedDecrement(&liveContexts) == 0 && vk.ready) {
      /* The game may destroy its device next: let go of everything made on it */
      if (vk.vkDeviceWaitIdle)
         vk.vkDeviceWaitIdle(vk.device);
      destroyViews();
      EnterCriticalSection(&vk.lock);
      if (vk.upscaleFunction)
         vk.vkDestroyCuFunctionNVX(vk.device, vk.upscaleFunction, NULL);
      if (vk.interpolateFunction)
         vk.vkDestroyCuFunctionNVX(vk.device, vk.interpolateFunction, NULL);
      if (vk.module)
         vk.vkDestroyCuModuleNVX(vk.device, vk.module, NULL);
      vk.upscaleFunction = VK_NULL_HANDLE;
      vk.interpolateFunction = VK_NULL_HANDLE;
      vk.module = VK_NULL_HANDLE;
      vk.ready = FALSE;
      vk.device = VK_NULL_HANDLE;
#ifdef KKFFX_DX12
      /* (The vkDeviceWaitIdle above predates frame generation here: Vulkan wants every VkQueue externally synchronized
       * for it, and vkd3d's queue threads submit meanwhile. The D3D12 frame generation code waits on its own fences.) */
      kkv_close(&kkv); /* its reference would keep the game's device alive */
#endif
      LeaveCriticalSection(&vk.lock);
      logLine("   last context gone: released the device's MetalFX objects");
   }
   return result;
}

FFX_API_ENTRY ffxReturnCode_t ffxConfigure(ffxContext *context, const ffxConfigureDescHeader *desc)
{
   if (!desc)
      return FFX_API_RETURN_ERROR_PARAMETER;
   const BOOL logThis = logThrottled(callCounter(desc->type));
   if (logThis) {
      char chain[512];
      describeChain(chain, sizeof(chain), desc);
      logLine("ffxConfigure %p: %s", context ? *context : NULL, chain);
   }
   if (amd.configure) {
      if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG || desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1)
         return FFX_API_RETURN_OK; /* keep AMD's messages coming to our log */
      if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION && logThis) {
         const struct ffxConfigureDescFrameGeneration *c = (const void *)desc;
         logLine("   swapchain %p, present callback %p, fg callback %p, enabled %d, async %d, HUD-less %p, flags 0x%x, "
                 "only generated %d, rect %d,%d %dx%d, frame %llu", c->swapChain, (void *)c->presentCallback,
                 (void *)c->frameGenerationCallback, c->frameGenerationEnabled, c->allowAsyncWorkloads,
                 c->HUDLessColor.resource, c->flags, c->onlyPresentGenerated, c->generationRect.left,
                 c->generationRect.top, c->generationRect.width, c->generationRect.height,
                 (unsigned long long)c->frameID);
      }
      if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FGSWAPCHAIN_REGISTERUIRESOURCE_VK && logThis) {
         const struct ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceVK *c = (const void *)desc;
         logResource("UI", &c->uiResource);
         logLine("      UI flags 0x%x", c->flags);
      }
      ffxReturnCode_t result = amd.configure(context, desc);
      if (logThis || result)
         logLine("   AMD configure: %u", result);
      return result;
   }
   if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG || desc->type == FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1)
      return FFX_API_RETURN_OK;
   ContextHeader *header = ourContext(context);
   if (!header)
      return FFX_API_RETURN_ERROR_PARAMETER;
   if (header->kind == contextUpscale)
      return desc->type == FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE ? FFX_API_RETURN_OK
                                                                         : FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   return frameGenerationConfigure(header, desc);
}

FFX_API_ENTRY ffxReturnCode_t ffxQuery(ffxContext *context, ffxQueryDescHeader *desc)
{
   if (!desc)
      return FFX_API_RETURN_ERROR_PARAMETER;
   const BOOL logThis = logThrottled(callCounter(desc->type));
   if (logThis) {
      char chain[512];
      describeChain(chain, sizeof(chain), desc);
      logLine("ffxQuery %p: %s", context ? *context : NULL, chain);
   }
   if (amd.query) {
      ffxReturnCode_t result = amd.query(context, desc);
      if (logThis || result)
         logLine("   AMD query: %u", result);
      if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_VERSIONS && logThis) {
         const struct ffxQueryDescGetVersions *q = (const void *)desc;
         logLine("   versions of 0x%llx: count %llu, first %s", (unsigned long long)q->createDescType,
                 q->outputCount ? (unsigned long long)*q->outputCount : 0ull,
                 q->versionNames && q->outputCount && *q->outputCount ? q->versionNames[0] : "-");
      }
      return result;
   }
   if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_VERSIONS)
      return globalQuery(desc);
   ContextHeader *header = ourContext(context);
   if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION)
      return header ? providerVersion(header, desc) : FFX_API_RETURN_ERROR_PARAMETER;
   /* FSR 3.1 apps ask upscale questions before (or without) a context */
   if ((desc->type & FFX_API_EFFECT_MASK) == FFX_API_EFFECT_ID_UPSCALE)
      return upscaleQuery(header && header->kind == contextUpscale ? (Upscale *)header : NULL, desc);
#ifndef KKFFX_DX12
   if ((desc->type & FFX_API_EFFECT_MASK) == FFX_API_EFFECT_ID_FRAMEGENERATION ||
       (desc->type & FFX_API_EFFECT_MASK) == FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN_VK)
      return frameGenerationQuery(header, desc);
#else
   if ((desc->type & FFX_API_EFFECT_MASK) == FFX_API_EFFECT_ID_FRAMEGENERATION ||
       (desc->type & FFX_API_EFFECT_MASK) == FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN)
      return frameGenerationQuery(header, desc);
#endif
   return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

FFX_API_ENTRY ffxReturnCode_t ffxDispatch(ffxContext *context, const ffxDispatchDescHeader *desc)
{
   if (!desc)
      return FFX_API_RETURN_ERROR_PARAMETER;
   const BOOL logThis = logThrottled(callCounter(desc->type));
   if (logThis) {
      char chain[512];
      describeChain(chain, sizeof(chain), desc);
      logLine("ffxDispatch %p: %s", context ? *context : NULL, chain);
   }
   if (amd.dispatch) {
      if (desc->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE && logThis) {
         const struct ffxDispatchDescUpscale *d = (const void *)desc;
         logLine("   render %ux%u -> %ux%u, jitter %.4f,%.4f, mv scale %.3f,%.3f, sharpen %d %.2f, reset %d, flags 0x%x",
                 d->renderSize.width, d->renderSize.height, d->upscaleSize.width, d->upscaleSize.height,
                 d->jitterOffset.x, d->jitterOffset.y, d->motionVectorScale.x, d->motionVectorScale.y,
                 d->enableSharpening, d->sharpness, d->reset, d->flags);
         logResource("color", &d->color);
         logResource("depth", &d->depth);
         logResource("motion", &d->motionVectors);
         logResource("exposure", &d->exposure);
         logResource("output", &d->output);
      }
      if (desc->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2 && logThis) {
         const struct ffxDispatchDescFrameGenerationPrepareV2 *d = (const void *)desc;
         logLine("   frame %llu, flags 0x%x, render %ux%u, jitter %.4f,%.4f, mv scale %.3f,%.3f, dt %.2f, reset %d, "
                 "near %.3f far %.1f fov %.3f", (unsigned long long)d->frameID, d->flags, d->renderSize.width,
                 d->renderSize.height, d->jitterOffset.x, d->jitterOffset.y, d->motionVectorScale.x,
                 d->motionVectorScale.y, d->frameTimeDelta, d->reset, d->cameraNear, d->cameraFar,
                 d->cameraFovAngleVertical);
         logResource("depth", &d->depth);
         logResource("motion", &d->motionVectors);
      }
      if (desc->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION && logThis) {
         const struct ffxDispatchDescFrameGeneration *d = (const void *)desc;
         logLine("   frame %llu, generated %u, reset %d, transfer %u, rect %d,%d %dx%d", (unsigned long long)d->frameID,
                 d->numGeneratedFrames, d->reset, d->backbufferTransferFunction, d->generationRect.left,
                 d->generationRect.top, d->generationRect.width, d->generationRect.height);
         logResource("present color", &d->presentColor);
         logResource("output", &d->outputs[0]);
      }
      ffxReturnCode_t result = amd.dispatch(context, desc);
      if (logThis || result)
         logLine("   AMD dispatch: %u", result);
      return result;
   }
   ContextHeader *header = ourContext(context);
   if (!header)
      return FFX_API_RETURN_ERROR_PARAMETER;
   if (header->kind == contextUpscale) {
      if (desc->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE)
         return upscaleDispatch((Upscale *)header, (const struct ffxDispatchDescUpscale *)desc);
      /* MetalFX has no reactive-mask input on this channel, so there's nothing to generate */
      if (desc->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE_GENERATEREACTIVEMASK)
         return FFX_API_RETURN_OK;
      return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
   }
   return frameGenerationDispatch(header, desc);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
   if (reason == DLL_PROCESS_ATTACH) {
      DisableThreadLibraryCalls(instance);
      InitializeCriticalSection(&logLock);
      InitializeCriticalSection(&vk.lock);
      startTicks = GetTickCount64();
      openLog();
      char exe[MAX_PATH] = "";
      GetModuleFileNameA(NULL, exe, sizeof(exe));
      logLine("crispier-ffx loaded in %s: FidelityFX (FSR 3.1) through MetalFX", exe);
      loadPassthrough();
   } else if (reason == DLL_PROCESS_DETACH && logFile) {
      logLine("crispier-ffx unloaded");
      fclose(logFile);
      logFile = NULL;
   }
   return TRUE;
}
