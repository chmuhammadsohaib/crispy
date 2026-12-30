/* ngxUpscaleTest: DLSS in a Vulkan game, end to end. A Windows program that drives nvngx.dll the way a
 * DLSS game's NGX library does (Init_Ext, capabilities, optimal settings, CreateFeature, EvaluateFeature each frame,
 * parameters through the MSVC-layout vtable) on its own Vulkan device, and checks the upscaled result against the
 * exact scene. The scene is tests/driver/mfxUpscaleScene.comp (DLSS conventions).
 *
 * Run by libs/run-tests.sh: crispy.sh run ngxUpscaleTest.exe <nvngx.dll> <mfxUpscaleScene.spv>. Exit code 0 = PASS. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
typedef struct ID3D11Resource ID3D11Resource;
typedef struct ID3D12Resource ID3D12Resource;
#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_defs_vk.h"

enum { renderSize = 256, outputSize = 512, frameCount = 48 };

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

/* ---------------------------------------------------------------------------------------------------------- */
/* Vulkan, loaded from vulkan-1.dll */

#define INSTANCE_FUNCTIONS(X) \
   X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
   X(vkDestroyInstance)
#define DEVICE_FUNCTIONS(X) \
   X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
   X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCreateImage) X(vkGetImageMemoryRequirements) \
   X(vkAllocateMemory) X(vkBindImageMemory) X(vkCreateImageView) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) \
   X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateShaderModule) X(vkCreateDescriptorSetLayout) \
   X(vkCreatePipelineLayout) X(vkCreateComputePipelines) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) \
   X(vkUpdateDescriptorSets) X(vkCmdPipelineBarrier) X(vkCmdClearDepthStencilImage) X(vkCmdBindPipeline) \
   X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdCopyImageToBuffer) X(vkDestroyDevice)

#define DECLARE(name) static PFN_##name name;
INSTANCE_FUNCTIONS(DECLARE)
DEVICE_FUNCTIONS(DECLARE)
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddrPtr;

typedef struct {
   VkImage image;
   VkImageView view;
   NVSDK_NGX_Resource_VK resource;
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

static Image makeImage(VkFormat format, uint32_t size, VkImageUsageFlags usage, VkImageAspectFlags aspect, BOOL rw)
{
   Image img = {0};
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
   VkImageSubresourceRange range = {aspect, 0, 1, 0, 1};
   VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img.image,
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = range};
   CHECK(vkCreateImageView(device, &ivci, NULL, &img.view) == VK_SUCCESS);
   img.resource.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
   img.resource.ReadWrite = rw;
   img.resource.Resource.ImageViewInfo =
      (NVSDK_NGX_ImageViewInfo_VK){img.view, img.image, range, format, size, size};
   return img;
}

/* ---------------------------------------------------------------------------------------------------------- */
/* The NGX runtime, used the way MSVC-compiled game code does */

typedef struct { void **vtable; } Params;
enum { slotSetPtr = 0, slotSetInt = 3, slotSetUInt = 4, slotSetFloat = 6, slotGetPtr = 8, slotGetInt = 11,
       slotGetUInt = 12 };
static void setPtr(Params *p, const char *k, void *v) { ((void (*)(Params *, const char *, void *))p->vtable[slotSetPtr])(p, k, v); }
static void setInt(Params *p, const char *k, int v) { ((void (*)(Params *, const char *, int))p->vtable[slotSetInt])(p, k, v); }
static void setUInt(Params *p, const char *k, unsigned v) { ((void (*)(Params *, const char *, unsigned))p->vtable[slotSetUInt])(p, k, v); }
static void setFloat(Params *p, const char *k, float v) { ((void (*)(Params *, const char *, float))p->vtable[slotSetFloat])(p, k, v); }
static int getInt(Params *p, const char *k, int *v) { return ((NVSDK_NGX_Result (*)(Params *, const char *, int *))p->vtable[slotGetInt])(p, k, v); }
static int getUInt(Params *p, const char *k, unsigned *v) { return ((NVSDK_NGX_Result (*)(Params *, const char *, unsigned *))p->vtable[slotGetUInt])(p, k, v); }
static int getPtr(Params *p, const char *k, void **v) { return ((NVSDK_NGX_Result (*)(Params *, const char *, void **))p->vtable[slotGetPtr])(p, k, v); }

typedef NVSDK_NGX_Result (*InitExtFn)(unsigned long long, const wchar_t *, VkInstance, VkPhysicalDevice, VkDevice, int, const void *);
typedef NVSDK_NGX_Result (*GetParamsFn)(Params **);
typedef NVSDK_NGX_Result (*CreateFeatureFn)(VkCommandBuffer, NVSDK_NGX_Feature, Params *, NVSDK_NGX_Handle **);
typedef NVSDK_NGX_Result (*EvaluateFeatureFn)(VkCommandBuffer, NVSDK_NGX_Handle *, Params *, void *);
typedef NVSDK_NGX_Result (*ReleaseFeatureFn)(NVSDK_NGX_Handle *);
typedef NVSDK_NGX_Result (*Shutdown1Fn)(VkDevice);
typedef NVSDK_NGX_Result (*DestroyParamsFn)(Params *);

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

int main(int argc, char **argv)
{
   const char *ngxPath = argc > 1 ? argv[1] : "nvngx.dll";
   const char *spvPath = argc > 2 ? argv[2] : "mfxUpscaleScene.spv";
   const float velocity[2] = {0.75f, 0.5f};

   /* Vulkan */
   HMODULE vulkanDll = LoadLibraryA("vulkan-1.dll");
   CHECK(vulkanDll != NULL);
   if (!vulkanDll) return 1;
   vkGetInstanceProcAddrPtr = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vulkanDll, "vkGetInstanceProcAddr");
   PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)(void *)vkGetInstanceProcAddrPtr(NULL, "vkCreateInstance");
   VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   if (createInstance(&ici, NULL, &instance) != VK_SUCCESS) { printf("FAIL: vkCreateInstance\n"); return 1; }
#define LOAD_INSTANCE(name) name = (PFN_##name)(void *)vkGetInstanceProcAddrPtr(instance, #name);
   INSTANCE_FUNCTIONS(LOAD_INSTANCE)
   uint32_t count = 1;
   vkEnumeratePhysicalDevices(instance, &count, &physicalDevice);
   float prio = 1;
   VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
   const char *exts[] = {VK_NVX_BINARY_IMPORT_EXTENSION_NAME, VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME};
   VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                             .enabledExtensionCount = 2, .ppEnabledExtensionNames = exts};
   if (vkCreateDevice(physicalDevice, &dci, NULL, &device) != VK_SUCCESS) {
      printf("FAIL: vkCreateDevice with the NVX extensions (is this Crispier?)\n");
      return 1;
   }
#define LOAD_DEVICE(name) name = (PFN_##name)(void *)vkGetDeviceProcAddr(device, #name); CHECK(name != NULL);
   DEVICE_FUNCTIONS(LOAD_DEVICE)
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool pool;
   vkCreateCommandPool(device, &cpi, NULL, &pool);
   VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cb;
   vkAllocateCommandBuffers(device, &cbai, &cb);

   /* NGX */
   HMODULE ngx = LoadLibraryA(ngxPath);
   CHECK(ngx != NULL);
   if (!ngx) return 1;
#define NGX(type, name) type name = (type)(void *)GetProcAddress(ngx, #name); CHECK(name != NULL);
   NGX(InitExtFn, NVSDK_NGX_VULKAN_Init_Ext)
   NGX(GetParamsFn, NVSDK_NGX_VULKAN_GetCapabilityParameters)
   NGX(GetParamsFn, NVSDK_NGX_VULKAN_AllocateParameters)
   NGX(CreateFeatureFn, NVSDK_NGX_VULKAN_CreateFeature)
   NGX(EvaluateFeatureFn, NVSDK_NGX_VULKAN_EvaluateFeature)
   NGX(ReleaseFeatureFn, NVSDK_NGX_VULKAN_ReleaseFeature)
   NGX(Shutdown1Fn, NVSDK_NGX_VULKAN_Shutdown1)
   NGX(DestroyParamsFn, NVSDK_NGX_VULKAN_DestroyParameters)
   if (failures) return 1;

   CHECK(NVSDK_NGX_VULKAN_Init_Ext(0x6039927, L"C:\\temp", instance, physicalDevice, device, 0x14, NULL) ==
         NVSDK_NGX_Result_Success);
   Params *caps = NULL;
   CHECK(NVSDK_NGX_VULKAN_GetCapabilityParameters(&caps) == NVSDK_NGX_Result_Success && caps);
   int available = 0;
   CHECK(getInt(caps, NVSDK_NGX_Parameter_SuperSampling_Available, &available) == NVSDK_NGX_Result_Success && available == 1);

   /* Optimal settings for Performance at 512x512: render 256x256 */
   void *callback = NULL;
   CHECK(getPtr(caps, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback) == NVSDK_NGX_Result_Success && callback);
   setUInt(caps, NVSDK_NGX_Parameter_Width, outputSize);
   setUInt(caps, NVSDK_NGX_Parameter_Height, outputSize);
   setInt(caps, NVSDK_NGX_Parameter_PerfQualityValue, NVSDK_NGX_PerfQuality_Value_MaxPerf);
   ((NVSDK_NGX_Result (*)(Params *))callback)(caps);
   unsigned renderWidth = 0, renderHeight = 0;
   getUInt(caps, NVSDK_NGX_Parameter_OutWidth, &renderWidth);
   getUInt(caps, NVSDK_NGX_Parameter_OutHeight, &renderHeight);
   printf("optimal settings: %ux%u Performance -> render %ux%u\n", outputSize, outputSize, renderWidth, renderHeight);
   CHECK(renderWidth == renderSize && renderHeight == renderSize);

   /* Resources and the scene pipeline */
   Image color = makeImage(VK_FORMAT_R16G16B16A16_SFLOAT, renderSize, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, FALSE);
   Image motion = makeImage(VK_FORMAT_R16G16_SFLOAT, renderSize, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, FALSE);
   Image depth = makeImage(VK_FORMAT_D32_SFLOAT, renderSize, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, FALSE);
   Image output = makeImage(VK_FORMAT_R16G16B16A16_SFLOAT, outputSize, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, TRUE);
   VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = outputSize * outputSize * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   VkBuffer readback;
   vkCreateBuffer(device, &bci, NULL, &readback);
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(device, readback, &req);
   VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                               .memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
   VkDeviceMemory readbackMem;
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

   /* CreateFeature, inside a command buffer as games do */
   Params *params = NULL;
   CHECK(NVSDK_NGX_VULKAN_AllocateParameters(&params) == NVSDK_NGX_Result_Success && params);
   setUInt(params, NVSDK_NGX_Parameter_Width, renderSize);
   setUInt(params, NVSDK_NGX_Parameter_Height, renderSize);
   setUInt(params, NVSDK_NGX_Parameter_OutWidth, outputSize);
   setUInt(params, NVSDK_NGX_Parameter_OutHeight, outputSize);
   setInt(params, NVSDK_NGX_Parameter_PerfQualityValue, NVSDK_NGX_PerfQuality_Value_MaxPerf);
   setInt(params, "DLSS.Feature.Create.Flags", NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes);
   VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .pNext = NULL};
   vkBeginCommandBuffer(cb, &bi);
   NVSDK_NGX_Handle *feature = NULL;
   CHECK(NVSDK_NGX_VULKAN_CreateFeature(cb, NVSDK_NGX_Feature_SuperSampling, params, &feature) == NVSDK_NGX_Result_Success && feature);
   /* Frame generation after the upscale, as DLSS-G runs (KK_NGX_FG=1 turns it on in the runtime) */
   Image generated = makeImage(VK_FORMAT_R16G16B16A16_SFLOAT, outputSize, VK_IMAGE_USAGE_STORAGE_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, TRUE);
   Params *fgParams = NULL;
   CHECK(NVSDK_NGX_VULKAN_AllocateParameters(&fgParams) == NVSDK_NGX_Result_Success && fgParams);
   setUInt(fgParams, "DLSSG.Width", outputSize);
   setUInt(fgParams, "DLSSG.Height", outputSize);
   NVSDK_NGX_Handle *fgFeature = NULL;
   CHECK(NVSDK_NGX_VULKAN_CreateFeature(cb, NVSDK_NGX_Feature_FrameGeneration, fgParams, &fgFeature) ==
         NVSDK_NGX_Result_Success && fgFeature);
   vkEndCommandBuffer(cb);
   if (failures) return 1;

   /* Frames */
   const VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   float shift[2] = {0, 0};
   for (int frame = 0; frame < frameCount; frame++) {
      struct { float jitter[2], shift[2], velocity[2]; uint32_t size[2]; } push = {
         {halton(frame + 1, 2) - 0.5f, halton(frame + 1, 3) - 0.5f}, {shift[0], shift[1]}, {velocity[0], velocity[1]},
         {renderSize, renderSize}};
      vkBeginCommandBuffer(cb, &bi);
      if (frame == 0) {
         VkImageMemoryBarrier toGeneral[5];
         VkImage images[5] = {color.image, motion.image, depth.image, output.image, generated.image};
         for (int i = 0; i < 5; i++)
            toGeneral[i] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = images[i],
               .subresourceRange = {i == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 5, toGeneral);
         VkClearDepthStencilValue clearDepth = {0.5f, 0};
         VkImageSubresourceRange depthRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
         vkCmdClearDepthStencilImage(cb, depth.image, VK_IMAGE_LAYOUT_GENERAL, &clearDepth, 1, &depthRange);
      }
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
      vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
      vkCmdDispatch(cb, renderSize / 8, renderSize / 8, 1);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);

      setPtr(params, "Color", &color.resource);
      setPtr(params, "Output", &output.resource);
      setPtr(params, "Depth", &depth.resource);
      setPtr(params, "MotionVectors", &motion.resource);
      setFloat(params, "Jitter.Offset.X", push.jitter[0]);
      setFloat(params, "Jitter.Offset.Y", push.jitter[1]);
      setFloat(params, "MV.Scale.X", 1.0f);
      setFloat(params, "MV.Scale.Y", 1.0f);
      setInt(params, "Reset", frame == 0);
      setUInt(params, "DLSS.Render.Subrect.Dimensions.Width", renderSize);
      setUInt(params, "DLSS.Render.Subrect.Dimensions.Height", renderSize);
      CHECK(NVSDK_NGX_VULKAN_EvaluateFeature(cb, feature, params, NULL) == NVSDK_NGX_Result_Success);

      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);

      /* The upscaled frame is DLSS-G's backbuffer; depth and motion stay at render size */
      setPtr(fgParams, "DLSSG.Backbuffer", &output.resource);
      setPtr(fgParams, "DLSSG.Depth", &depth.resource);
      setPtr(fgParams, "DLSSG.MVecs", &motion.resource);
      setPtr(fgParams, "DLSSG.OutputInterpolated", &generated.resource);
      setFloat(fgParams, "DLSSG.MvecScaleX", 1.0f); /* the scene stores pixels */
      setFloat(fgParams, "DLSSG.MvecScaleY", 1.0f); /* the scene stores pixels */
      setFloat(fgParams, "DLSSG.JitterOffsetX", push.jitter[0]);
      setFloat(fgParams, "DLSSG.JitterOffsetY", push.jitter[1]);
      setFloat(fgParams, "DLSSG.CameraNear", 0.1f);
      setFloat(fgParams, "DLSSG.CameraFar", 1000.0f);
      setFloat(fgParams, "DLSSG.CameraFOV", 1.0472f);
      setFloat(fgParams, "DLSSG.CameraAspectRatio", 1.0f);
      setInt(fgParams, "DLSSG.Reset", frame == 0);
      CHECK(NVSDK_NGX_VULKAN_EvaluateFeature(cb, fgFeature, fgParams, NULL) == NVSDK_NGX_Result_Success);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);

      if (frame == frameCount - 1) {
         VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {outputSize, outputSize, 1}};
         vkCmdCopyImageToBuffer(cb, output.image, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &region);
         region.bufferOffset = (VkDeviceSize)outputSize * outputSize * 8;
         vkCmdCopyImageToBuffer(cb, generated.image, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &region);
      }
      CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS);
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
      CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
      CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
      if (frame < frameCount - 1) {
         shift[0] += velocity[0];
         shift[1] += velocity[1];
      }
   }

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
   printf("moving scene through nvngx.dll: upscale error %.4f, bilinear %.4f\n", upscaleError, bilinearError);
   CHECK(upscaleError > 0 && upscaleError < bilinearError);

   /* The generated frame lies half a step back: closer to the scene there than the current frame is */
   const _Float16 *genPixels = pixels + outputSize * outputSize * 4;
   double generatedSum = 0, repeatSum = 0;
   compared = 0;
   for (int y = 16; y < outputSize - 16; y++)
      for (int x = 16; x < outputSize - 16; x++) {
         float rx = (x + 0.5f) * scale, ry = (y + 0.5f) * scale;
         float want = pattern(rx - (shift[0] - velocity[0] * 0.5f), ry - (shift[1] - velocity[1] * 0.5f));
         generatedSum += fabs((float)genPixels[(y * outputSize + x) * 4] - want);
         repeatSum += fabs((float)pixels[(y * outputSize + x) * 4] - want);
         compared++;
      }
   double generatedError = generatedSum / compared, repeatError = repeatSum / compared;
   printf("frame generation through nvngx.dll: generated frame error %.4f, repeating the current frame %.4f\n",
          generatedError, repeatError);
   CHECK(generatedError > 0 && generatedError < repeatError);
   CHECK(NVSDK_NGX_VULKAN_ReleaseFeature(fgFeature) == NVSDK_NGX_Result_Success);
   NVSDK_NGX_VULKAN_DestroyParameters(fgParams);

   CHECK(NVSDK_NGX_VULKAN_ReleaseFeature(feature) == NVSDK_NGX_Result_Success);
   NVSDK_NGX_VULKAN_DestroyParameters(params);
   NVSDK_NGX_VULKAN_DestroyParameters(caps);
   CHECK(NVSDK_NGX_VULKAN_Shutdown1(device) == NVSDK_NGX_Result_Success);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
