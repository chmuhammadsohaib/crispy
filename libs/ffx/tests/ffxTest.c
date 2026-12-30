/* ffxTest: crispier-ffx end to end. A Windows program that drives amd_fidelityfx_vk.dll the way an FSR 3.1 game does,
 * on its own Vulkan device and window:
 *   - the context-free queries (versions, ratios, render size, jitter)
 *   - an upscale context, dispatched every frame on a moving scene (tests/driver/mfxUpscaleScene.comp),
 *     scored against the exact scene and a bilinear upscale
 *   - frame generation: the swapchain replacement for a real window, a frame generation context with a present
 *     callback (as games that composite their UI do), prepare dispatches and presents through the replacement
 *     functions. The callback copies one generated frame out, which must lie half a step between two frames.
 *
 * Run by libs/run-tests.sh: crispy.sh run ffxTest.exe <amd_fidelityfx_vk.dll> <mfxUpscaleScene.spv>. Exit code 0 = PASS. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "ffx_api.h"
#include "ffx_api_types.h"
#include "vk/ffx_api_vk.h"
typedef struct VkQueueInfoFFXAPI VkQueueInfoFFXAPI;
#include "ffx_upscale.h"
#include "ffx_framegeneration.h"
#include "vk/ffx_api_framegeneration_vk.h"

enum { renderSize = 256, outputSize = 512, frameCount = 48 };

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

/* ---------------------------------------------------------------------------------------------------------- */
/* Vulkan, loaded from vulkan-1.dll */

#define INSTANCE_FUNCTIONS(X) \
   X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
   X(vkDestroyInstance) X(vkCreateWin32SurfaceKHR) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
   X(vkGetPhysicalDeviceSurfaceSupportKHR)
#define DEVICE_FUNCTIONS(X) \
   X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
   X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) X(vkCreateImage) \
   X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkBindImageMemory) X(vkCreateImageView) X(vkCreateBuffer) \
   X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateShaderModule) \
   X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateComputePipelines) X(vkCreateDescriptorPool) \
   X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCmdPipelineBarrier) X(vkCmdClearDepthStencilImage) \
   X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdCopyImageToBuffer) \
   X(vkCmdBlitImage) X(vkCreateSemaphore) X(vkCreateSwapchainKHR) X(vkDestroyDevice)

#define DECLARE(name) static PFN_##name name;
INSTANCE_FUNCTIONS(DECLARE)
DEVICE_FUNCTIONS(DECLARE)
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddrPtr;

typedef struct {
   VkImage image;
   VkImageView view;
   VkFormat format;
   uint32_t size;
} Image;

static VkPhysicalDevice physicalDevice;
static VkDevice device;

static uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags)
{
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(physicalDevice, &mp);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags)
         return i;
   return 0;
}

static Image makeImage(VkFormat format, uint32_t size, VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
   Image img = {.format = format, .size = size};
   VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                            .extent = {size, size, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
   CHECK(vkCreateImage(device, &ici, NULL, &img.image) == VK_SUCCESS);
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(device, img.image, &req);
   VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                               .memoryTypeIndex = memoryType(req.memoryTypeBits, 0)};
   VkDeviceMemory mem;
   vkAllocateMemory(device, &mai, NULL, &mem);
   vkBindImageMemory(device, img.image, mem, 0);
   VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img.image,
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                 .subresourceRange = {aspect, 0, 1, 0, 1}};
   CHECK(vkCreateImageView(device, &ivci, NULL, &img.view) == VK_SUCCESS);
   return img;
}

/* An FfxApiResource the way ffxApiGetImageResourceDescriptionVK describes it */
static struct FfxApiResource resource(const Image *img, uint32_t ffxFormat, BOOL depth, uint32_t state)
{
   struct FfxApiResource r = {0};
   r.resource = (void *)img->image;
   r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
   r.description.format = ffxFormat;
   r.description.width = img->size;
   r.description.height = img->size;
   r.description.depth = 1;
   r.description.mipCount = 1;
   r.description.usage = FFX_API_RESOURCE_USAGE_UAV | (depth ? FFX_API_RESOURCE_USAGE_DEPTHTARGET : 0);
   r.state = state;
   return r;
}

static void barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to)
{
   VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                             .oldLayout = from, .newLayout = to, .image = image,
                             .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                             .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                             .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
                        1, &b);
}

static float pattern(float x, float y)
{
   float waves = 0.5f + 0.3f * sinf(6.2831853f * 0.31f * x) * cosf(6.2831853f * 0.27f * y);
   float disc = hypotf(x - 128.0f, y - 128.0f) < 60.0f ? 0.2f : 0.0f;
   float v = waves + disc;
   return v < 0 ? 0 : (v > 1 ? 1 : v);
}

/* ---------------------------------------------------------------------------------------------------------- */
/* The game's present callback: copies the frame into the swapchain image, and keeps one generated frame */

static VkBuffer readback;
static VkDeviceMemory readbackMem;
static int captureGenerated; /* set for the last frames: their generated images are kept, the latest wins */
static int capturedGenerated, presentCallbacks, generatedCallbacks;
static uint64_t capturedFrameID; /* AMD's swapchain presents on its own thread, so the frame is remembered */

static ffxReturnCode_t presentCallback(ffxCallbackDescFrameGenerationPresent *params, void *context)
{
   VkCommandBuffer cb = params->commandList;
   VkImage src = (VkImage)params->currentBackBuffer.resource, dst = (VkImage)params->outputSwapChainBuffer.resource;
   presentCallbacks++;
   generatedCallbacks += params->isGeneratedFrame;
   CHECK(params->header.type == FFX_API_CALLBACK_DESC_TYPE_FRAMEGENERATION_PRESENT);
   CHECK(src && dst && cb);
   const int32_t w = (int32_t)params->currentBackBuffer.description.width;
   const int32_t h = (int32_t)params->currentBackBuffer.description.height;
   barrier(cb, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   if (params->isGeneratedFrame && captureGenerated) {
      VkBufferImageCopy region = {.bufferOffset = (VkDeviceSize)outputSize * outputSize * 8,
                                  .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                  .imageExtent = {outputSize, outputSize, 1}};
      vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
      capturedGenerated = 1;
      capturedFrameID = params->frameID;
   }
   barrier(cb, dst, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   VkImageBlit blit = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {w, h, 1}},
                       {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {w, h, 1}}};
   vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                  VK_FILTER_NEAREST);
   barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
   barrier(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   return FFX_API_RETURN_OK;
}

/* The game's frame generation callback, as FSR 3.1 games write it: hand the dispatch back to the provider */
static PfnFfxDispatch dispatchFunction;
static int frameGenerationCallbacks;
static ffxReturnCode_t frameGenerationCallback(ffxDispatchDescFrameGeneration *params, void *context)
{
   frameGenerationCallbacks++;
   return dispatchFunction((ffxContext *)context, &params->header);
}

int main(int argc, char **argv)
{
   const char *ffxPath = argc > 1 ? argv[1] : "amd_fidelityfx_vk.dll";
   const char *spvPath = argc > 2 ? argv[2] : "mfxUpscaleScene.spv";
   const float velocity[2] = {0.75f, 0.5f};

   /* Vulkan, with a window for the swapchain */
   HMODULE vulkanDll = LoadLibraryA("vulkan-1.dll");
   CHECK(vulkanDll != NULL);
   if (!vulkanDll) return 1;
   vkGetInstanceProcAddrPtr = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vulkanDll, "vkGetInstanceProcAddr");
   PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)(void *)vkGetInstanceProcAddrPtr(NULL, "vkCreateInstance");
   VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   const char *instanceExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
   VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = 2, .ppEnabledExtensionNames = instanceExts};
   VkInstance instance;
   if (createInstance(&ici, NULL, &instance) != VK_SUCCESS) { printf("FAIL: vkCreateInstance\n"); return 1; }
#define LOAD_INSTANCE(name) name = (PFN_##name)(void *)vkGetInstanceProcAddrPtr(instance, #name);
   INSTANCE_FUNCTIONS(LOAD_INSTANCE)
   uint32_t count = 1;
   vkEnumeratePhysicalDevices(instance, &count, &physicalDevice);
   /* Separate queues for frame generation's async compute, present and image acquire work when the driver has them:
    * AMD's swapchain refuses to share them. Like DOOM: The Dark Ages, take them from a compute family when there is
    * one (Crispier with KK_COMPUTE_QUEUES), else from more queues in the main family (KK_QUEUE_COUNT=4). */
   const float prios[4] = {1, 1, 1, 1};
   PFN_vkGetPhysicalDeviceQueueFamilyProperties familyProperties = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)(void *)
      vkGetInstanceProcAddrPtr(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
   VkQueueFamilyProperties families[4];
   uint32_t familyCount = 4;
   familyProperties(physicalDevice, &familyCount, families);
   const uint32_t queueCount = families[0].queueCount < 4 ? families[0].queueCount : 4;
   const uint32_t computeFamily = familyCount > 1 ? 1 : 0;
   const uint32_t computeCount = familyCount > 1 ? (families[1].queueCount < 3 ? families[1].queueCount : 3) : 0;
   VkDeviceQueueCreateInfo q[2] = {
      {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = queueCount, .pQueuePriorities = prios},
      {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = computeFamily, .queueCount = computeCount,
       .pQueuePriorities = prios}};
   /* The NVX extensions are left out on purpose: Crispier enables them for apps that don't ask.
    * FFX_TEST_ALL_EXTENSIONS=1 enables every other device extension instead, the way big games do (AMD's runtime
    * looks up KHR aliases that only exist with their extension enabled). */
   const char *exts[256] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   uint32_t extCount = 1;
   static VkExtensionProperties available[256];
   if (getenv("FFX_TEST_ALL_EXTENSIONS")) {
      PFN_vkEnumerateDeviceExtensionProperties enumerate =
         (PFN_vkEnumerateDeviceExtensionProperties)(void *)vkGetInstanceProcAddrPtr(instance, "vkEnumerateDeviceExtensionProperties");
      uint32_t availableCount = 256;
      enumerate(physicalDevice, NULL, &availableCount, available);
      extCount = 0;
      for (uint32_t i = 0; i < availableCount; i++)
         if (!strstr(available[i].extensionName, "NVX") && !strstr(available[i].extensionName, "_NV_"))
            exts[extCount++] = available[i].extensionName;
      printf("enabling %u device extensions\n", extCount);
   }
   VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = computeCount ? 2 : 1,
                             .pQueueCreateInfos = q, .enabledExtensionCount = extCount, .ppEnabledExtensionNames = exts};
   if (vkCreateDevice(physicalDevice, &dci, NULL, &device) != VK_SUCCESS) {
      printf("FAIL: vkCreateDevice\n");
      return 1;
   }
#define LOAD_DEVICE(name) name = (PFN_##name)(void *)vkGetDeviceProcAddr(device, #name); CHECK(name != NULL);
   DEVICE_FUNCTIONS(LOAD_DEVICE)
   /* queues[0] is the game's; 1 async compute, 2 present, 3 image acquire, each its own when there are enough */
   VkQueue queue, queues[4];
   uint32_t queueFamilies[4];
   for (uint32_t i = 0; i < 4; i++) {
      if (computeCount && i > 0) {
         queueFamilies[i] = computeFamily;
         vkGetDeviceQueue(device, computeFamily, (i - 1) < computeCount ? i - 1 : computeCount - 1, &queues[i]);
      } else {
         queueFamilies[i] = 0;
         vkGetDeviceQueue(device, 0, i < queueCount ? i : queueCount - 1, &queues[i]);
      }
   }
   queue = queues[0];
   VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool pool;
   vkCreateCommandPool(device, &cpi, NULL, &pool);
   VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cb;
   vkAllocateCommandBuffers(device, &cbai, &cb);

   /* The provider */
   HMODULE ffx = LoadLibraryA(ffxPath);
   CHECK(ffx != NULL);
   if (!ffx) return 1;
#define FFX(type, name) type name = (type)(void *)GetProcAddress(ffx, #name); CHECK(name != NULL);
   FFX(PfnFfxCreateContext, ffxCreateContext)
   FFX(PfnFfxDestroyContext, ffxDestroyContext)
   FFX(PfnFfxConfigure, ffxConfigure)
   FFX(PfnFfxQuery, ffxQuery)
   FFX(PfnFfxDispatch, ffxDispatch)
   if (failures) return 1;
   dispatchFunction = ffxDispatch;

   /* Context-free queries */
   uint64_t versionCount = 0;
   struct ffxQueryDescGetVersions versions = {{FFX_API_QUERY_DESC_TYPE_GET_VERSIONS, NULL},
                                              FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, device, &versionCount, NULL,
                                              NULL};
   CHECK(ffxQuery(NULL, &versions.header) == FFX_API_RETURN_OK && versionCount >= 1);
   versionCount = 1;
   uint64_t versionId = 0;
   const char *versionName = NULL;
   versions.versionIds = &versionId;
   versions.versionNames = &versionName;
   CHECK(ffxQuery(NULL, &versions.header) == FFX_API_RETURN_OK && versionName);
   printf("upscaler version: %s\n", versionName ? versionName : "-");
   uint32_t renderWidth = 0, renderHeight = 0;
   struct ffxQueryDescUpscaleGetRenderResolutionFromQualityMode renderQuery = {
      {FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE, NULL}, outputSize, outputSize,
      FFX_UPSCALE_QUALITY_MODE_PERFORMANCE, &renderWidth, &renderHeight};
   CHECK(ffxQuery(NULL, &renderQuery.header) == FFX_API_RETURN_OK);
   printf("render resolution: %ux%u Performance -> %ux%u\n", outputSize, outputSize, renderWidth, renderHeight);
   CHECK(renderWidth == renderSize && renderHeight == renderSize);
   uint32_t ultraWidth = 0, ultraHeight = 0;
   renderQuery.displayWidth = 2560;
   renderQuery.displayHeight = 1440;
   renderQuery.qualityMode = FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
   renderQuery.pOutRenderWidth = &ultraWidth;
   renderQuery.pOutRenderHeight = &ultraHeight;
   CHECK(ffxQuery(NULL, &renderQuery.header) == FFX_API_RETURN_OK);
   printf("render resolution: 2560x1440 Ultra Performance -> %ux%u\n", ultraWidth, ultraHeight);
   /* Within MetalFX's 3x for the MetalFX provider; AMD's rounds down (853x480) */
   const BOOL metalfx = versionName && strstr(versionName, "MetalFX");
   if (metalfx)
      CHECK(ultraWidth * 3 >= 2560 && ultraHeight * 3 >= 1440);
   int32_t phaseCount = 0;
   struct ffxQueryDescUpscaleGetJitterPhaseCount phaseQuery = {
      {FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT, NULL}, renderSize, outputSize, &phaseCount};
   CHECK(ffxQuery(NULL, &phaseQuery.header) == FFX_API_RETURN_OK && phaseCount == 32);
   /* Index 1 is Halton(2, 2), Halton(2, 3): 0.25 and 2/3, centered */
   float jx = 0, jy = 0;
   struct ffxQueryDescUpscaleGetJitterOffset jitterQuery = {{FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET, NULL}, 1,
                                                            phaseCount, &jx, &jy};
   CHECK(ffxQuery(NULL, &jitterQuery.header) == FFX_API_RETURN_OK);
   CHECK(fabsf(jx + 0.25f) < 1e-5f && fabsf(jy - (2.0f / 3.0f - 0.5f)) < 1e-5f);
   printf("jitter: %d phases, index 1 = %.4f, %.4f\n", phaseCount, jx, jy);

   /* Resources and the scene pipeline */
   Image color = makeImage(VK_FORMAT_R16G16B16A16_SFLOAT, renderSize, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
   Image motion = makeImage(VK_FORMAT_R16G16_SFLOAT, renderSize, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
   Image depth = makeImage(VK_FORMAT_D32_SFLOAT, renderSize, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
   Image output = makeImage(VK_FORMAT_R16G16B16A16_SFLOAT, outputSize, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
   VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = outputSize * outputSize * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   vkCreateBuffer(device, &bci, NULL, &readback);
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(device, readback, &req);
   VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                               .memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
   vkAllocateMemory(device, &mai, NULL, &readbackMem);
   vkBindBufferMemory(device, readback, readbackMem, 0);

   static uint32_t spv[16384];
   FILE *f = fopen(spvPath, "rb");
   if (!f) { printf("FAIL: %s missing\n", spvPath); return 1; }
   size_t spvSize = fread(spv, 1, sizeof(spv), f);
   fclose(f);
   VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
   VkShaderModule module;
   vkCreateShaderModule(device, &smci, NULL, &module);
   VkDescriptorSetLayoutBinding bindings[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                               {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
   VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings};
   VkDescriptorSetLayout dsl;
   vkCreateDescriptorSetLayout(device, &dslci, NULL, &dsl);
   VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
   VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
   VkPipelineLayout layout;
   vkCreatePipelineLayout(device, &plci, NULL, &layout);
   VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
      .layout = layout};
   VkPipeline pipeline;
   CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline) == VK_SUCCESS);
   VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2};
   VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
   VkDescriptorPool dpool;
   vkCreateDescriptorPool(device, &dpci, NULL, &dpool);
   VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
   VkDescriptorSet set;
   vkAllocateDescriptorSets(device, &dsai, &set);
   VkDescriptorImageInfo imageInfos[2] = {{VK_NULL_HANDLE, color.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, motion.view, VK_IMAGE_LAYOUT_GENERAL}};
   VkWriteDescriptorSet writes[2] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imageInfos[0]},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imageInfos[1]}};
   vkUpdateDescriptorSets(device, 2, writes, 0, NULL);

   /* Upscale context, with the backend description the way FSR 3.1 apps chain it */
   /* DOOM: The Dark Ages chains the older backend description */
   struct ffxCreateBackendVKDesc_DEPRECATED oldBackend = {{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED, NULL},
                                                          device, physicalDevice, vkGetDeviceProcAddr};
   struct ffxCreateContextDescUpscale upscaleDesc = {
      {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &oldBackend.header},
      FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE, {renderSize, renderSize}, {outputSize, outputSize}, NULL};
   ffxContext upscale = NULL;
   CHECK(ffxCreateContext(&upscale, &upscaleDesc.header, NULL) == FFX_API_RETURN_OK && upscale);
   if (!upscale) {
      printf("FAIL: no upscale context\n");
      return 1;
   }

   /* The window, its swapchain, and the frame generation swapchain that replaces it */
   WNDCLASSA wc = {.lpfnWndProc = DefWindowProcA, .hInstance = GetModuleHandleA(NULL), .lpszClassName = "ffxTest"};
   RegisterClassA(&wc);
   HWND window = CreateWindowA("ffxTest", "ffxTest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, outputSize + 16,
                               outputSize + 39, NULL, NULL, wc.hInstance, NULL);
   CHECK(window != NULL);
   VkWin32SurfaceCreateInfoKHR sci = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = wc.hInstance, .hwnd = window};
   VkSurfaceKHR surface;
   CHECK(vkCreateWin32SurfaceKHR(instance, &sci, NULL, &surface) == VK_SUCCESS);
   VkBool32 supported = VK_FALSE;
   vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, 0, surface, &supported);
   CHECK(supported);
   /* B8G8R8A8_UNORM like most games when the surface has it (FFX_TEST_SRGB=1 keeps the first, sRGB format) */
   VkSurfaceFormatKHR surfaceFormats[32], surfaceFormat;
   uint32_t formatCount = 32;
   vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, surfaceFormats);
   surfaceFormat = surfaceFormats[0];
   /* FFX_TEST_RGBA=1 picks R8G8B8A8_UNORM, which DOOM: The Dark Ages requires with frame generation */
   const VkFormat wanted = getenv("FFX_TEST_RGBA") ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
   for (uint32_t i = 0; i < formatCount && !getenv("FFX_TEST_SRGB"); i++)
      if (surfaceFormats[i].format == wanted)
         surfaceFormat = surfaceFormats[i];
   if (getenv("FFX_TEST_RGBA"))
      CHECK(surfaceFormat.format == VK_FORMAT_R8G8B8A8_UNORM);
   VkSwapchainCreateInfoKHR swapchainInfo = {
      VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = 3,
      .imageFormat = surfaceFormat.format, .imageColorSpace = surfaceFormat.colorSpace,
      .imageExtent = {outputSize, outputSize}, .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
   VkSwapchainKHR swapchain;
   CHECK(vkCreateSwapchainKHR(device, &swapchainInfo, NULL, &swapchain) == VK_SUCCESS);
   struct ffxCreateContextDescFrameGenerationSwapChainVK swapchainDesc = {
      .header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK, NULL},
      .physicalDevice = physicalDevice,
      .device = device,
      .swapchain = &swapchain,
      .createInfo = swapchainInfo,
      .gameQueue = {queue, 0, NULL},
      .asyncComputeQueue = {queues[1], queueFamilies[1], NULL},
      .presentQueue = {queues[2], queueFamilies[2], NULL},
      .imageAcquireQueue = {queues[3], queueFamilies[3], NULL},
   };
   ffxContext swapchainContext = NULL;
   CHECK(ffxCreateContext(&swapchainContext, &swapchainDesc.header, NULL) == FFX_API_RETURN_OK && swapchainContext);
   if (!swapchainContext) {
      printf("FAIL: no frame generation swapchain context\n");
      return 1;
   }
   struct ffxQueryDescSwapchainReplacementFunctionsVK functions = {{FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK, NULL}};
   CHECK(ffxQuery(&swapchainContext, &functions.header) == FFX_API_RETURN_OK);
   CHECK(functions.pOutAcquireNextImageKHR && functions.pOutQueuePresentKHR && functions.pOutGetSwapchainImagesKHR);
   if (failures) return 1;
   uint32_t imageCount = 0;
   functions.pOutGetSwapchainImagesKHR(device, swapchain, &imageCount, NULL);
   VkImage swapImages[8];
   CHECK(imageCount >= 2 && imageCount <= 8);
   functions.pOutGetSwapchainImagesKHR(device, swapchain, &imageCount, swapImages);

   struct ffxCreateContextDescFrameGeneration fgDesc = {
      {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &oldBackend.header}, 0, {outputSize, outputSize},
      {renderSize, renderSize},
      surfaceFormat.format == VK_FORMAT_B8G8R8A8_SRGB   ? FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB
      : surfaceFormat.format == VK_FORMAT_R8G8B8A8_SRGB ? FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB
      : surfaceFormat.format == VK_FORMAT_R8G8B8A8_UNORM ? FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM
                                                        : FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM};
   ffxContext fg = NULL;
   CHECK(ffxCreateContext(&fg, &fgDesc.header, NULL) == FFX_API_RETURN_OK && fg);
   VkSemaphoreCreateInfo semInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   VkSemaphore acquired, rendered;
   vkCreateSemaphore(device, &semInfo, NULL, &acquired);
   vkCreateSemaphore(device, &semInfo, NULL, &rendered);
   if (failures) return 1;

   /* Frames */
   const VkMemoryBarrier memoryBarrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                          .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   float shift[2] = {0, 0};
   for (int frame = 0; frame < frameCount; frame++) {
      jitterQuery.index = frame;
      ffxQuery(NULL, &jitterQuery.header);
      struct { float jitter[2], shift[2], velocity[2]; uint32_t size[2]; } push = {
         {jx, jy}, {shift[0], shift[1]}, {velocity[0], velocity[1]}, {renderSize, renderSize}};
      const BOOL last = frame == frameCount - 1;

      struct ffxConfigureDescFrameGeneration config = {
         .header = {FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION, NULL},
         .swapChain = (void *)swapchain,
         .presentCallback = presentCallback,
         .frameGenerationCallback = frameGenerationCallback,
         .frameGenerationCallbackUserContext = &fg,
         .frameGenerationEnabled = frame > 0,
         .frameID = (uint64_t)frame,
      };
      CHECK(ffxConfigure(&fg, &config.header) == FFX_API_RETURN_OK);

      /* The window's client area isn't exactly 512x512 on every desktop: suboptimal is fine */
      uint32_t index = 0;
      VkResult acquiredResult = functions.pOutAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired,
                                                                  VK_NULL_HANDLE, &index);
      CHECK(acquiredResult == VK_SUCCESS || acquiredResult == VK_SUBOPTIMAL_KHR);
      vkBeginCommandBuffer(cb, &bi);
      if (frame == 0) {
         VkImageMemoryBarrier toGeneral[4];
         VkImage images[4] = {color.image, motion.image, depth.image, output.image};
         for (int i = 0; i < 4; i++)
            toGeneral[i] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = images[i],
               .subresourceRange = {i == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 4, toGeneral);
         VkClearDepthStencilValue clearDepth = {0.5f, 0};
         VkImageSubresourceRange depthRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
         vkCmdClearDepthStencilImage(cb, depth.image, VK_IMAGE_LAYOUT_GENERAL, &clearDepth, 1, &depthRange);
      }
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
      vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
      vkCmdDispatch(cb, renderSize / 8, renderSize / 8, 1);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memoryBarrier, 0, NULL, 0, NULL);

      struct ffxDispatchDescUpscale dispatch = {
         .header = {FFX_API_DISPATCH_DESC_TYPE_UPSCALE, NULL},
         .commandList = cb,
         .color = resource(&color, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FALSE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
         .depth = resource(&depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, TRUE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
         .motionVectors = resource(&motion, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, FALSE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
         .output = resource(&output, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FALSE, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS),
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
      CHECK(ffxDispatch(&upscale, &dispatch.header) == FFX_API_RETURN_OK);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memoryBarrier, 0, NULL, 0, NULL);
      if (last) {
         VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {outputSize, outputSize, 1}};
         vkCmdCopyImageToBuffer(cb, output.image, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &region);
      }

      /* The upscaled frame into the swapchain image, then frame generation's prepare */
      barrier(cb, swapImages[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkImageBlit blit = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {outputSize, outputSize, 1}},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {outputSize, outputSize, 1}}};
      vkCmdBlitImage(cb, output.image, VK_IMAGE_LAYOUT_GENERAL, swapImages[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     1, &blit, VK_FILTER_NEAREST);
      barrier(cb, swapImages[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
      /* The original prepare description: FSR 3.1.4 runtimes (DOOM: The Dark Ages ships one) predate V2 */
      struct ffxDispatchDescFrameGenerationPrepare prepare = {
         .header = {FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE, NULL},
         .frameID = (uint64_t)frame,
         .commandList = cb,
         /* FFX_TEST_DISPLAY_SIZE=1: DOOM: The Dark Ages' way, the display size as render size and motion scaled to
          * display pixels, with depth and motion still at render size */
         .renderSize = getenv("FFX_TEST_DISPLAY_SIZE") ? (struct FfxApiDimensions2D){outputSize, outputSize}
                                                       : (struct FfxApiDimensions2D){renderSize, renderSize},
         .jitterOffset = {jx, jy},
         .motionVectorScale = getenv("FFX_TEST_DISPLAY_SIZE")
                                 ? (struct FfxApiFloatCoords2D){(float)outputSize / renderSize, (float)outputSize / renderSize}
                                 : (struct FfxApiFloatCoords2D){1.0f, 1.0f},
         .frameTimeDelta = 16.7f,
         .cameraNear = 0.1f,
         .cameraFar = 1000.0f,
         .cameraFovAngleVertical = 1.0472f,
         .viewSpaceToMetersFactor = 1.0f,
         .depth = resource(&depth, FFX_API_SURFACE_FORMAT_R32_FLOAT, TRUE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
         .motionVectors = resource(&motion, FFX_API_SURFACE_FORMAT_R16G16_FLOAT, FALSE, FFX_API_RESOURCE_STATE_COMPUTE_READ),
      };
      CHECK(ffxDispatch(&fg, &prepare.header) == FFX_API_RETURN_OK);
      CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS);
      VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired,
                         .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &cb,
                         .signalSemaphoreCount = 1, .pSignalSemaphores = &rendered};
      CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
      captureGenerated = frame >= frameCount - 4;
      VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered,
                                  .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index};
      VkResult presented = functions.pOutQueuePresentKHR(queue, &present);
      CHECK(presented == VK_SUCCESS || presented == VK_SUBOPTIMAL_KHR);
      CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
      MSG msg;
      while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
         DispatchMessageA(&msg);
      if (!last) {
         shift[0] += velocity[0];
         shift[1] += velocity[1];
      }
   }
   struct ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait = {{FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK, NULL}};
   CHECK(ffxDispatch(&swapchainContext, &wait.header) == FFX_API_RETURN_OK);
   vkDeviceWaitIdle(device);
   const uint64_t shown = functions.pOutGetLastPresentCountFFXAPI(swapchain);
   printf("frame generation: %llu frames shown for %d presents, %d present callbacks (%d generated), %d frame generation "
          "callbacks\n", (unsigned long long)shown, frameCount, presentCallbacks, generatedCallbacks,
          frameGenerationCallbacks);
   CHECK(frameGenerationCallbacks == frameCount - 1);
   if (metalfx)
      CHECK(shown == 2 * frameCount - 1 && generatedCallbacks == frameCount - 1);
   else
      CHECK(shown > (uint64_t)frameCount && generatedCallbacks > 0); /* AMD's pacing drops frames when the game idles */
   CHECK(capturedGenerated);

   /* Score the moving scene against the exact image and a bilinear upscale */
   _Float16 *pixels;
   vkMapMemory(device, readbackMem, 0, VK_WHOLE_SIZE, 0, (void **)&pixels);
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
         float got = (float)pixels[(y * outputSize + x) * 4];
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
   printf("moving scene through FSR 3.1 (%s): upscale error %.4f, bilinear %.4f\n", versionName, upscaleError, bilinearError);
   CHECK(upscaleError > 0 && upscaleError < bilinearError);

   /* The generated frame (8-bit swapchain format, red or blue first, maybe sRGB) lies half a step before its frame:
    * closer to the scene there than repeating that frame is */
   const BOOL srgb = surfaceFormat.format == VK_FORMAT_B8G8R8A8_SRGB || surfaceFormat.format == VK_FORMAT_R8G8B8A8_SRGB;
   const uint8_t *genPixels = (const uint8_t *)(pixels + outputSize * outputSize * 4);
   const BOOL bgra = surfaceFormat.format == VK_FORMAT_B8G8R8A8_UNORM || surfaceFormat.format == VK_FORMAT_B8G8R8A8_SRGB;
   const float frameShift[2] = {velocity[0] * capturedFrameID, velocity[1] * capturedFrameID};
   double generatedSum = 0, repeatSum = 0;
   compared = 0;
   for (int y = 16; y < outputSize - 16; y++)
      for (int x = 16; x < outputSize - 16; x++) {
         float rx = (x + 0.5f) * scale, ry = (y + 0.5f) * scale;
         float want = pattern(rx - (frameShift[0] - velocity[0] * 0.5f), ry - (frameShift[1] - velocity[1] * 0.5f));
         float got = genPixels[(y * outputSize + x) * 4 + (bgra ? 2 : 0)] / 255.0f;
         if (srgb)
            got = got <= 0.04045f ? got / 12.92f : powf((got + 0.055f) / 1.055f, 2.4f);
         generatedSum += fabs(got - want);
         repeatSum += fabs(pattern(rx - frameShift[0], ry - frameShift[1]) - want);
         compared++;
      }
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
         for (int i = 0; i < outputSize * outputSize; i++) {
            float v[3];
            for (int c = 0; c < 3; c++) {
               if (image) {
                  v[c] = genPixels[i * 4 + (bgra ? 2 - c : c)] / 255.0f;
               } else {
                  v[c] = (float)pixels[i * 4 + c];
                  v[c] = v[c] <= 0.0031308f ? v[c] * 12.92f : 1.055f * powf(v[c], 1.0f / 2.4f) - 0.055f;
               }
               v[c] = v[c] < 0 ? 0 : (v[c] > 1 ? 1 : v[c]);
            }
            fputc((int)(v[0] * 255 + 0.5f), out);
            fputc((int)(v[1] * 255 + 0.5f), out);
            fputc((int)(v[2] * 255 + 0.5f), out);
         }
         fclose(out);
      }
   }
   double generatedError = generatedSum / compared, repeatError = repeatSum / compared;
   printf("frame generation through FSR 3.1 (%s): generated frame %llu error %.4f, repeating that frame %.4f "
          "(swapchain format %d)\n", versionName, (unsigned long long)capturedFrameID, generatedError, repeatError,
          surfaceFormat.format);
   CHECK(generatedError > 0 && generatedError < repeatError);

   CHECK(ffxDestroyContext(&fg, NULL) == FFX_API_RETURN_OK);
   CHECK(ffxDestroyContext(&swapchainContext, NULL) == FFX_API_RETURN_OK);
   CHECK(ffxDestroyContext(&upscale, NULL) == FFX_API_RETURN_OK);
   vkDeviceWaitIdle(device);
   vkDestroyDevice(device, NULL);
   vkDestroySurfaceKHR(instance, surface, NULL);
   vkDestroyInstance(instance, NULL);
   DestroyWindow(window);
   printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
