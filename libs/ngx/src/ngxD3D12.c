/*
 * crispier-ngx D3D12 side: DLSS in D3D12 games running on vkd3d-proton over Crispier. Included into ngxRuntime.c
 * (KK_NGX_D3D12 builds), so it shares the parameter store, the NVX functions and the evaluate bodies.
 *
 * vkd3d-proton hands out the VkDevice behind the game's ID3D12Device and the VkCommandBuffer behind a command list
 * (ID3D12DXVKInteropDevice1, common/kk_vkd3d.h). Resources come as ID3D12Resource; each evaluation views their
 * VkImages and passes the views' NVX handles to MetalFX exactly as the Vulkan path does. Crispier resolves the
 * handles when the launch is recorded and the recorded command buffer still points at the views, so views are
 * destroyed only after VIEW_RING_SIZE more have been made (hundreds of frames later).
 */

#include <d3d12.h>
#include "kk_vkd3d.h"

#define VIEW_RING_SIZE 512

static struct {
   KkVkd3d kkv;
   PFN_vkCreateImageView createImageView;
   PFN_vkDestroyImageView destroyImageView;
   PFN_vkCmdPipelineBarrier cmdPipelineBarrier;
   VkImageView views[VIEW_RING_SIZE];
   unsigned nextView;
   LONG viewFailures;
} dx;

static BOOL d3d12Session(void)
{
   return dx.kkv.vkDevice != NULL;
}

static void destroyViews(void)
{
   for (unsigned i = 0; i < VIEW_RING_SIZE; i++) {
      if (dx.views[i] && dx.destroyImageView && dx.kkv.vkDevice)
         dx.destroyImageView(dx.kkv.vkDevice, dx.views[i], NULL);
      dx.views[i] = VK_NULL_HANDLE;
   }
   dx.nextView = 0;
}

/* A storage view can't have an sRGB format; write the same bits through the UNORM one. */
static VkFormat storageFormat(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
   case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
   case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
   default: return format;
   }
}

static uint64_t d3d12ViewHandle(ID3D12Resource *resource, VkDescriptorType descriptorType)
{
   KkVkd3dImage info;
   if (!dx.createImageView || !kkv_image(&dx.kkv, resource, &info))
      return 0;
   VkFormat format = kkv_view_format(&info);
   if (descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
      format = storageFormat(format);
   const VkImageViewCreateInfo viewInfo = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = info.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {kkv_view_aspect(format), 0, 1, 0, 1},
   };
   EnterCriticalSection(&vk.lock);
   VkImageView view = VK_NULL_HANDLE;
   VkResult result = dx.createImageView(dx.kkv.vkDevice, &viewInfo, NULL, &view);
   uint64_t handle = 0;
   if (result == VK_SUCCESS) {
      VkImageView *slot = &dx.views[dx.nextView];
      dx.nextView = (dx.nextView + 1) % VIEW_RING_SIZE;
      if (*slot)
         dx.destroyImageView(dx.kkv.vkDevice, *slot, NULL);
      *slot = view;
      const VkImageViewHandleInfoNVX handleInfo = {VK_STRUCTURE_TYPE_IMAGE_VIEW_HANDLE_INFO_NVX, NULL, view,
                                                   descriptorType, VK_NULL_HANDLE};
      handle = vk.getImageViewHandle64(vk.device, &handleInfo);
   }
   LeaveCriticalSection(&vk.lock);
   if (result != VK_SUCCESS && InterlockedIncrement(&dx.viewFailures) <= 16)
      logLine("   viewing D3D12 resource %p (VkImage 0x%llx, DXGI format %d as VkFormat %d) failed: VkResult %d",
              (void *)resource, (unsigned long long)info.image, (int)info.dxgiFormat, (int)format, result);
   return handle;
}

static BOOL d3d12ResourceSize(ID3D12Resource *resource, unsigned int *width, unsigned int *height)
{
   KkVkd3dImage info;
   if (!kkv_image(&dx.kkv, resource, &info))
      return FALSE;
   *width = (unsigned int)info.width;
   *height = info.height;
   return TRUE;
}

static BOOL d3d12Image(ID3D12Resource *resource, ImageRef *ref)
{
   KkVkd3dImage info;
   if (!kkv_image(&dx.kkv, resource, &info) || !info.image)
      return FALSE;
   ref->image = info.image;
   ref->layer = ref->mip = 0;
   ref->width = (uint32_t)info.width;
   ref->height = info.height;
   ref->format = kkv_view_format(&info);
   ref->aspect = kkv_view_aspect(ref->format);
   ref->dxgiFormat = (int)info.dxgiFormat;
   return TRUE;
}

/* The game's vkd3d-proton device, then the NVX functions on its VkDevice. */
static NVSDK_NGX_Result initD3D12(const char *function, unsigned long long appId, const wchar_t *dataPath,
                                  ID3D12Device *device, int version)
{
   EnterCriticalSection(&vk.lock);
   destroyViews();
   kkv_close(&dx.kkv);
   BOOL opened = kkv_open(device, &dx.kkv);
   LeaveCriticalSection(&vk.lock);
   if (!opened) {
      logLine("%s: D3D12 device %p is not vkd3d-proton's (no ID3D12DXVKInteropDevice1): DLSS unavailable", function,
              (void *)device);
      return NVSDK_NGX_Result_FAIL_PlatformError;
   }
   logInit(function, appId, dataPath, dx.kkv.instance, dx.kkv.physicalDevice, dx.kkv.vkDevice, version);
   NVSDK_NGX_Result result = initVulkan(dx.kkv.instance, dx.kkv.physicalDevice, dx.kkv.vkDevice, NULL);
   if (result != NVSDK_NGX_Result_Success)
      return result;
   HMODULE vulkanDll = GetModuleHandleA("vulkan-1.dll");
   PFN_vkGetDeviceProcAddr gdpa =
      vulkanDll ? (PFN_vkGetDeviceProcAddr)(void *)GetProcAddress(vulkanDll, "vkGetDeviceProcAddr") : NULL;
   EnterCriticalSection(&vk.lock);
   dx.createImageView = gdpa ? (PFN_vkCreateImageView)(void *)gdpa(dx.kkv.vkDevice, "vkCreateImageView") : NULL;
   dx.destroyImageView = gdpa ? (PFN_vkDestroyImageView)(void *)gdpa(dx.kkv.vkDevice, "vkDestroyImageView") : NULL;
   dx.cmdPipelineBarrier =
      gdpa ? (PFN_vkCmdPipelineBarrier)(void *)gdpa(dx.kkv.vkDevice, "vkCmdPipelineBarrier") : NULL;
   BOOL ok = dx.createImageView && dx.destroyImageView && dx.cmdPipelineBarrier;
   LeaveCriticalSection(&vk.lock);
   if (!ok) {
      logLine("   vkCreateImageView/vkDestroyImageView/vkCmdPipelineBarrier missing: DLSS unavailable");
      return NVSDK_NGX_Result_FAIL_PlatformError;
   }
   logLine("   D3D12 through vkd3d-proton interop");
   return NVSDK_NGX_Result_Success;
}

static void shutdownD3D12(void)
{
   EnterCriticalSection(&vk.lock);
   destroyViews();
   LeaveCriticalSection(&vk.lock);
   shutdownVulkan();
   EnterCriticalSection(&vk.lock);
   kkv_close(&dx.kkv);
   dx.createImageView = NULL;
   dx.destroyImageView = NULL;
   dx.cmdPipelineBarrier = NULL;
   LeaveCriticalSection(&vk.lock);
}

/* vkd3d ordered the game's work by its own barriers; MetalFX reads and writes outside them, so wait for everything
 * before and make the results visible to everything after. */
static void fullBarrier(VkCommandBuffer commandBuffer)
{
   const VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   dx.cmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                         &barrier, 0, NULL, 0, NULL);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init(unsigned long long appId, const wchar_t *dataPath,
                                                            ID3D12Device *device,
                                                            const NVSDK_NGX_FeatureCommonInfo *featureInfo,
                                                            NVSDK_NGX_Version version)
{
   return initD3D12("NVSDK_NGX_D3D12_Init", appId, dataPath, device, (int)version);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_Ext(unsigned long long appId, const wchar_t *dataPath,
                                                                ID3D12Device *device, NVSDK_NGX_Version version,
                                                                const NVSDK_NGX_Parameter *params)
{
   return initD3D12("NVSDK_NGX_D3D12_Init_Ext", appId, dataPath, device, (int)version);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_ProjectID(
   const char *projectId, NVSDK_NGX_EngineType engineType, const char *engineVersion, const wchar_t *dataPath,
   ID3D12Device *device, const NVSDK_NGX_FeatureCommonInfo *featureInfo, NVSDK_NGX_Version version)
{
   logLine("NVSDK_NGX_D3D12_Init_ProjectID: project \"%s\" engine %d \"%s\"", projectId ? projectId : "",
           (int)engineType, engineVersion ? engineVersion : "");
   return initD3D12("   ", 0, dataPath, device, (int)version);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_with_ProjectID(
   const char *projectId, NVSDK_NGX_EngineType engineType, const char *engineVersion, const wchar_t *dataPath,
   ID3D12Device *device, const NVSDK_NGX_FeatureCommonInfo *featureInfo, NVSDK_NGX_Version version)
{
   return NVSDK_NGX_D3D12_Init_ProjectID(projectId, engineType, engineVersion, dataPath, device, featureInfo, version);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Shutdown(void)
{
   logLine("NVSDK_NGX_D3D12_Shutdown");
   shutdownD3D12();
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Shutdown1(ID3D12Device *device)
{
   logLine("NVSDK_NGX_D3D12_Shutdown1: device %p", (void *)device);
   if (!device || device == dx.kkv.device)
      shutdownD3D12();
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetParameters(NVSDK_NGX_Parameter **outParams)
{
   return NVSDK_NGX_VULKAN_GetParameters(outParams);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_AllocateParameters(NVSDK_NGX_Parameter **outParams)
{
   return NVSDK_NGX_VULKAN_AllocateParameters(outParams);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetCapabilityParameters(NVSDK_NGX_Parameter **outParams)
{
   return NVSDK_NGX_VULKAN_GetCapabilityParameters(outParams);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter *params)
{
   return NVSDK_NGX_VULKAN_PopulateParameters_Impl(params);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_DestroyParameters(NVSDK_NGX_Parameter *params)
{
   return NVSDK_NGX_VULKAN_DestroyParameters(params);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetScratchBufferSize(NVSDK_NGX_Feature featureId,
                                                                            const NVSDK_NGX_Parameter *params,
                                                                            size_t *outSize)
{
   return NVSDK_NGX_VULKAN_GetScratchBufferSize(featureId, params, outSize);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList *commandList,
                                                                     NVSDK_NGX_Feature featureId,
                                                                     NVSDK_NGX_Parameter *params,
                                                                     NVSDK_NGX_Handle **outHandle)
{
   return NVSDK_NGX_VULKAN_CreateFeature1(VK_NULL_HANDLE, VK_NULL_HANDLE, featureId, params, outHandle);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle *handle)
{
   return NVSDK_NGX_VULKAN_ReleaseFeature(handle);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList *commandList,
                                                                       const NVSDK_NGX_Handle *handle,
                                                                       const NVSDK_NGX_Parameter *params,
                                                                       void *progressCallback)
{
   static LONG failures;
   VkCommandBuffer commandBuffer = dx.cmdPipelineBarrier ? kkv_begin(&dx.kkv, commandList) : VK_NULL_HANDLE;
   if (!commandBuffer) {
      if (InterlockedIncrement(&failures) <= 16)
         logLine("NVSDK_NGX_D3D12_EvaluateFeature: no Vulkan command buffer behind list %p (initialized: %s)",
                 (void *)commandList, dx.kkv.interop ? "yes" : "no");
      return NVSDK_NGX_Result_FAIL_PlatformError;
   }
   fullBarrier(commandBuffer);
   NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_EvaluateFeature(commandBuffer, handle, params, progressCallback);
   fullBarrier(commandBuffer);
   kkv_end(&dx.kkv, commandList);
   return result;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_EvaluateFeature_C(ID3D12GraphicsCommandList *commandList,
                                                                         const NVSDK_NGX_Handle *handle,
                                                                         const NVSDK_NGX_Parameter *params,
                                                                         void *progressCallback)
{
   return NVSDK_NGX_D3D12_EvaluateFeature(commandList, handle, params, progressCallback);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetFeatureRequirements(
   void *adapter, const NVSDK_NGX_FeatureDiscoveryInfo *discoveryInfo, NVSDK_NGX_FeatureRequirement *outRequirement)
{
   logLine("NVSDK_NGX_D3D12_GetFeatureRequirements: feature %d", discoveryInfo ? (int)discoveryInfo->FeatureID : -1);
   fillRequirement(outRequirement, discoveryInfo ? discoveryInfo->FeatureID : NVSDK_NGX_Feature_SuperSampling);
   return NVSDK_NGX_Result_Success;
}
