// SPDX-License-Identifier: MIT
// rtStressTest: a game-like ray tracing frame loop for KK_RT_STATS=1, checking that nothing accumulates.
// Each frame (KK_STRESS_FRAMES, default 10000; two frames in flight, per-frame command pools reset after
// their fence) animates a 2048-triangle mesh and 64 instances, then: builds and refits a BLAS, builds a
// short-lived BLAS (destroyed when the frame slot comes round again), builds and refits a TLAS, traces
// 640x360 rays, submits a pre-recorded command buffer that traces again (re-recorded by Crispier on
// every resubmission), and presents to an offscreen CAMetalLayer.
// Acceleration structure storage uses the first DEVICE_LOCAL, not host-visible memory type offered, as
// games' allocators do, and each frame also creates, builds and destroys 48 small BLASes packed one after
// another at their reported sizes (like DOOM Eternal's 30-115 a frame); Crispier should place them all
// in that memory (rt-mem "placed", checkRtMem.py --all-placed).
// It fails if the last 1000 frames are much slower than frames 100-1100, if the image is wrong, or on
// any validation message.
// Shaders are in rt/ (stress.*). Run from this directory.
#define VK_USE_PLATFORM_METAL_EXT
#include <vulkan/vulkan.h>
#include <CoreGraphics/CoreGraphics.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s:%d %s -> %d\n", __FILE__, __LINE__, #x, r_); exit(1); } } while (0)

enum { slotCount = 2, grid = 32, instanceCount = 64, width = 640, height = 360, smallCount = 48, smallTriangles = 40 };
static const VkDeviceSize scratchRegion = 1 << 20; // per build in a frame

static VkInstance instance;
static VkDevice device;
static VkPhysicalDevice physicalDevice;
static VkQueue queue;
static uint32_t memoryType = UINT32_MAX;
static int messageCount;

static PFN_vkCreateAccelerationStructureKHR createAs;
static PFN_vkDestroyAccelerationStructureKHR destroyAs;
static PFN_vkGetAccelerationStructureBuildSizesKHR getBuildSizes;
static PFN_vkCmdBuildAccelerationStructuresKHR cmdBuild;
static PFN_vkGetAccelerationStructureDeviceAddressKHR getAsAddress;
static PFN_vkCreateRayTracingPipelinesKHR createRtPipelines;
static PFN_vkGetRayTracingShaderGroupHandlesKHR getGroupHandles;
static PFN_vkCmdTraceRaysKHR cmdTraceRays;

static VKAPI_ATTR VkBool32 VKAPI_CALL onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                VkDebugUtilsMessageTypeFlagsEXT type,
                                                const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
  if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    messageCount++;
    printf("VALIDATION: %s\n", data->pMessage);
  }
  return VK_FALSE;
}

typedef struct { VkBuffer buffer; VkDeviceMemory memory; VkDeviceAddress address; void *map; } Buffer;

static Buffer createBuffer(VkDeviceSize size, VkBufferUsageFlags usage) {
  Buffer b = {0};
  VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
  CHECK(vkCreateBuffer(device, &info, NULL, &b.buffer));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(device, b.buffer, &req);
  VkMemoryAllocateFlagsInfo flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                     .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
  VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags, req.size, memoryType};
  CHECK(vkAllocateMemory(device, &alloc, NULL, &b.memory));
  CHECK(vkBindBufferMemory(device, b.buffer, b.memory, 0));
  CHECK(vkMapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.map));
  VkBufferDeviceAddressInfo addr = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b.buffer};
  b.address = vkGetBufferDeviceAddress(device, &addr);
  return b;
}

// For acceleration structure storage: the first device-local, not host-visible type, as games' allocators
// pick; host-visible memory if there's none
static Buffer createDeviceBuffer(VkDeviceSize size, VkBufferUsageFlags usage) {
  Buffer b = {0};
  VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
  CHECK(vkCreateBuffer(device, &info, NULL, &b.buffer));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(device, b.buffer, &req);
  VkPhysicalDeviceMemoryProperties memProps;
  vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
  uint32_t type = memoryType;
  for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
    VkMemoryPropertyFlags flags = memProps.memoryTypes[i].propertyFlags;
    if ((req.memoryTypeBits & (1u << i)) && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
        !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
      type = i;
      break;
    }
  }
  VkMemoryAllocateFlagsInfo flags = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                     .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
  VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags, req.size, type};
  CHECK(vkAllocateMemory(device, &alloc, NULL, &b.memory));
  CHECK(vkBindBufferMemory(device, b.buffer, b.memory, 0));
  VkBufferDeviceAddressInfo addr = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b.buffer};
  b.address = vkGetBufferDeviceAddress(device, &addr);
  return b;
}

static void destroyBuffer(Buffer *b) {
  vkDestroyBuffer(device, b->buffer, NULL);
  vkFreeMemory(device, b->memory, NULL);
}

static VkAccelerationStructureKHR createAsAt(Buffer *storage, VkDeviceSize offset, VkDeviceSize size,
                                             VkAccelerationStructureTypeKHR type) {
  VkAccelerationStructureCreateInfoKHR info = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
                                               .buffer = storage->buffer, .offset = offset, .size = size, .type = type};
  VkAccelerationStructureKHR as;
  CHECK(createAs(device, &info, NULL, &as));
  return as;
}

static VkAccelerationStructureKHR createAsIn(Buffer *storage, VkDeviceSize size, VkAccelerationStructureTypeKHR type) {
  return createAsAt(storage, 0, size, type);
}

static VkDeviceAddress asAddress(VkAccelerationStructureKHR as) {
  VkAccelerationStructureDeviceAddressInfoKHR info = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                                                      .accelerationStructure = as};
  return getAsAddress(device, &info);
}

static void barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
  VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                        .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                                        VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
                        .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_SHADER_WRITE_BIT,
                        .dstStageMask = dstStage, .dstAccessMask = dstAccess};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
  vkCmdPipelineBarrier2(cmd, &dep);
}

static void asBarrier(VkCommandBuffer cmd) {
  barrier(cmd, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
}

static void traceBarrier(VkCommandBuffer cmd) {
  barrier(cmd, VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
          VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_SHADER_WRITE_BIT);
}

static void setupDevice(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rtStressTest",
                           .apiVersion = VK_API_VERSION_1_3};
  const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
  const char *instanceExts[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME, VK_KHR_SURFACE_EXTENSION_NAME,
                                VK_EXT_METAL_SURFACE_EXTENSION_NAME};
  VkDebugUtilsMessengerCreateInfoEXT messenger = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
    .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
    .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                   VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
    .pfnUserCallback = onMessage};
  VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &messenger, .pApplicationInfo = &app,
                                       .enabledLayerCount = getenv("NO_VALIDATION") ? 0 : 1, .ppEnabledLayerNames = layers,
                                       .enabledExtensionCount = 3, .ppEnabledExtensionNames = instanceExts};
  CHECK(vkCreateInstance(&instanceInfo, NULL, &instance));
  PFN_vkCreateDebugUtilsMessengerEXT createMessenger =
    (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT");
  VkDebugUtilsMessengerEXT messengerHandle;
  if (createMessenger)
    CHECK(createMessenger(instance, &messenger, NULL, &messengerHandle));
  uint32_t count = 1;
  vkEnumeratePhysicalDevices(instance, &count, &physicalDevice);

  VkPhysicalDeviceMemoryProperties memProps;
  vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
  for (uint32_t i = 0; i < memProps.memoryTypeCount && memoryType == UINT32_MAX; i++)
    if ((memProps.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
      memoryType = i;

  VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeatures = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR, .rayTracingPipeline = VK_TRUE};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rtFeatures, .accelerationStructure = VK_TRUE};
  VkPhysicalDeviceVulkan13Features features13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &asFeatures,
                                                 .synchronization2 = VK_TRUE};
  VkPhysicalDeviceVulkan12Features features12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13,
                                                 .bufferDeviceAddress = VK_TRUE};
  const char *deviceExts[] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                              VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features12};
  float priority = 1.0f;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features2, .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &queueInfo, .enabledExtensionCount = 4,
                                   .ppEnabledExtensionNames = deviceExts};
  CHECK(vkCreateDevice(physicalDevice, &deviceInfo, NULL, &device));
  vkGetDeviceQueue(device, 0, 0, &queue);

#define LOAD(var, name) var = (void *)vkGetDeviceProcAddr(device, name); if (!var) { printf("FAIL: no %s\n", name); exit(1); }
  LOAD(createAs, "vkCreateAccelerationStructureKHR");
  LOAD(destroyAs, "vkDestroyAccelerationStructureKHR");
  LOAD(getBuildSizes, "vkGetAccelerationStructureBuildSizesKHR");
  LOAD(cmdBuild, "vkCmdBuildAccelerationStructuresKHR");
  LOAD(getAsAddress, "vkGetAccelerationStructureDeviceAddressKHR");
  LOAD(createRtPipelines, "vkCreateRayTracingPipelinesKHR");
  LOAD(getGroupHandles, "vkGetRayTracingShaderGroupHandlesKHR");
  LOAD(cmdTraceRays, "vkCmdTraceRaysKHR");
}

static VkShaderModule loadModule(const char *path) {
  static uint32_t spv[65536];
  FILE *f = fopen(path, "rb");
  if (!f) { printf("FAIL: %s missing\n", path); exit(1); }
  size_t size = fread(spv, 1, sizeof(spv), f);
  fclose(f);
  VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = spv};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(device, &info, NULL, &module));
  return module;
}

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

typedef struct {
  Buffer vertices, instances, scratch, results, blasStorage, tlasStorage, transientStorage, smallStorage;
  VkAccelerationStructureKHR blas, tlas, transient, small[smallCount];
  VkDescriptorSet set;
  VkCommandPool pool;
  VkCommandPool retracePool;
  VkCommandBuffer retrace; // recorded once, submitted every time the slot is used
  VkFence fence;
  VkSemaphore acquired;
} Slot;

static void animate(Slot *s, unsigned frame) {
  float *v = s->vertices.map;
  for (int y = 0; y <= grid; y++)
    for (int x = 0; x <= grid; x++, v += 3) {
      v[0] = (float)x / grid - 0.5f;
      v[1] = (float)y / grid - 0.5f;
      v[2] = 0.1f * sinf(frame * 0.05f + x * 0.3f + y * 0.2f);
    }
  VkAccelerationStructureInstanceKHR *inst = s->instances.map;
  for (int i = 0; i < instanceCount; i++)
    inst[i] = (VkAccelerationStructureInstanceKHR){
      .transform = {{{0.9f, 0, 0, (i % 8) - 3.5f}, {0, 0.9f, 0, (i / 8) - 3.5f},
                     {0, 0, 1, 0.5f * sinf(frame * 0.03f + i)}}},
      .mask = 0xff, .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
      .accelerationStructureReference = asAddress(s->blas)};
}

int main(void) {
  const char *framesText = getenv("KK_STRESS_FRAMES");
  const unsigned frames = framesText ? (unsigned)atoi(framesText) : 10000;
  setupDevice();

  // Swapchain on an offscreen CAMetalLayer, with the fastest present mode available
  id layer = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("CAMetalLayer"), sel_registerName("layer"));
  ((void (*)(id, SEL, CGSize))objc_msgSend)(layer, sel_registerName("setDrawableSize:"), CGSizeMake(64, 64));
  ((void (*)(id, SEL, CGRect))objc_msgSend)(layer, sel_registerName("setFrame:"), CGRectMake(0, 0, 64, 64));
  VkMetalSurfaceCreateInfoEXT surfaceInfo = {VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, .pLayer = (void *)layer};
  PFN_vkCreateMetalSurfaceEXT createMetalSurface =
    (PFN_vkCreateMetalSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT");
  VkSurfaceKHR surface;
  CHECK(createMetalSurface(instance, &surfaceInfo, NULL, &surface));
  VkSurfaceCapabilitiesKHR caps;
  CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &caps));
  uint32_t formatCount = 1;
  VkSurfaceFormatKHR format;
  vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &formatCount, &format);
  VkPresentModeKHR modes[8];
  uint32_t modeCount = 8;
  vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &modeCount, modes);
  VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
  for (uint32_t i = 0; i < modeCount; i++)
    if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR ||
        (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR && presentMode == VK_PRESENT_MODE_FIFO_KHR))
      presentMode = modes[i];
  VkSwapchainCreateInfoKHR swapchainInfo = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface,
    .minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount, .imageFormat = format.format,
    .imageColorSpace = format.colorSpace, .imageExtent = {64, 64}, .imageArrayLayers = 1,
    .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
    .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = presentMode, .clipped = VK_TRUE};
  VkSwapchainKHR swapchain;
  CHECK(vkCreateSwapchainKHR(device, &swapchainInfo, NULL, &swapchain));
  uint32_t imageCount = 8;
  VkImage images[8];
  CHECK(vkGetSwapchainImagesKHR(device, swapchain, &imageCount, images));
  VkSemaphore rendered[8];
  VkSemaphoreCreateInfo semInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  for (uint32_t i = 0; i < imageCount; i++)
    CHECK(vkCreateSemaphore(device, &semInfo, NULL, &rendered[i]));

  // Pipeline: raygen, miss, closest hit
  VkDescriptorSetLayoutBinding bindings[] = {
    {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_RAYGEN_BIT_KHR},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_RAYGEN_BIT_KHR}};
  VkDescriptorSetLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                .bindingCount = 2, .pBindings = bindings};
  VkDescriptorSetLayout setLayout;
  CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, NULL, &setLayout));
  VkPipelineLayoutCreateInfo pipelineLayoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                                   .pSetLayouts = &setLayout};
  VkPipelineLayout pipelineLayout;
  CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, NULL, &pipelineLayout));
  VkShaderModule modules[3] = {loadModule("rt/stressRgen.spv"), loadModule("rt/stressMiss.spv"),
                               loadModule("rt/stressChit.spv")};
  const VkShaderStageFlagBits stageBits[3] = {VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR,
                                              VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
  VkPipelineShaderStageCreateInfo stages[3];
  for (int i = 0; i < 3; i++)
    stages[i] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                  .stage = stageBits[i], .module = modules[i], .pName = "main"};
  const uint32_t unused = VK_SHADER_UNUSED_KHR;
  VkRayTracingShaderGroupCreateInfoKHR groups[3] = {
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR, .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
     .generalShader = 0, .closestHitShader = unused, .anyHitShader = unused, .intersectionShader = unused},
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR, .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
     .generalShader = 1, .closestHitShader = unused, .anyHitShader = unused, .intersectionShader = unused},
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
     .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
     .generalShader = unused, .closestHitShader = 2, .anyHitShader = unused, .intersectionShader = unused}};
  VkRayTracingPipelineCreateInfoKHR rtInfo = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
    .stageCount = 3, .pStages = stages, .groupCount = 3, .pGroups = groups, .maxPipelineRayRecursionDepth = 1,
    .layout = pipelineLayout};
  VkPipeline pipeline;
  CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &rtInfo, NULL, &pipeline));
  uint8_t handles[3 * 32];
  CHECK(getGroupHandles(device, pipeline, 0, 3, sizeof(handles), handles));
  Buffer sbt = createBuffer(4096, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR);
  for (int i = 0; i < 3; i++)
    memcpy((uint8_t *)sbt.map + i * 64, handles + i * 32, 32);
  VkStridedDeviceAddressRegionKHR raygenRegion = {sbt.address, 64, 64};
  VkStridedDeviceAddressRegionKHR missRegion = {sbt.address + 64, 64, 64};
  VkStridedDeviceAddressRegionKHR hitRegion = {sbt.address + 128, 64, 64};
  VkStridedDeviceAddressRegionKHR callableRegion = {0};

  // Geometry and build descriptions
  const VkBufferUsageFlags inputUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  const VkBufferUsageFlags storageUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
  Buffer indices = createBuffer(grid * grid * 6 * sizeof(uint32_t), inputUsage);
  uint32_t *index = indices.map;
  for (int y = 0; y < grid; y++)
    for (int x = 0; x < grid; x++) {
      uint32_t a = y * (grid + 1) + x, b = a + 1, c = a + grid + 1, d = c + 1;
      uint32_t quad[6] = {a, b, c, b, d, c};
      memcpy(index, quad, sizeof(quad));
      index += 6;
    }
  VkAccelerationStructureGeometryKHR triGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
    .geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                           .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = 12,
                           .maxVertex = (grid + 1) * (grid + 1) - 1, .indexType = VK_INDEX_TYPE_UINT32,
                           .indexData.deviceAddress = indices.address}};
  VkAccelerationStructureBuildGeometryInfoKHR blasBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &triGeometry};
  VkAccelerationStructureGeometryKHR instGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
    .geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR}};
  VkAccelerationStructureBuildGeometryInfoKHR tlasBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &instGeometry};
  uint32_t triCount = grid * grid * 2, instCount = instanceCount;
  VkAccelerationStructureBuildSizesInfoKHR blasSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  VkAccelerationStructureBuildSizesInfoKHR tlasSizes = blasSizes;
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blasBuild, &triCount, &blasSizes);
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlasBuild, &instCount, &tlasSizes);
  if (blasSizes.buildScratchSize > scratchRegion || blasSizes.updateScratchSize > scratchRegion ||
      tlasSizes.buildScratchSize > scratchRegion || tlasSizes.updateScratchSize > scratchRegion) {
    printf("FAIL: scratch regions too small\n");
    return 1;
  }
  // Small BLASes: the first smallTriangles triangles of the mesh
  uint32_t smallCountPrims = smallTriangles;
  VkAccelerationStructureBuildSizesInfoKHR smallSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blasBuild, &smallCountPrims, &smallSizes);
  const VkDeviceSize smallScratch = (smallSizes.buildScratchSize + 255) & ~(VkDeviceSize)255;
  if (smallScratch * smallCount > scratchRegion) {
    printf("FAIL: small BLAS scratch doesn't fit\n");
    return 1;
  }
  printf("small BLAS: %llu bytes, scratch %llu\n", (unsigned long long)smallSizes.accelerationStructureSize,
         (unsigned long long)smallSizes.buildScratchSize);
  const VkAccelerationStructureBuildRangeInfoKHR smallRange = {.primitiveCount = smallTriangles};
  const VkAccelerationStructureBuildRangeInfoKHR triRange = {.primitiveCount = triCount};
  const VkAccelerationStructureBuildRangeInfoKHR instRange = {.primitiveCount = instCount};
  const VkAccelerationStructureBuildRangeInfoKHR *triRanges[] = {&triRange};
  const VkAccelerationStructureBuildRangeInfoKHR *instRanges[] = {&instRange};

  VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, slotCount},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, slotCount}};
  VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = slotCount,
                                         .poolSizeCount = 2, .pPoolSizes = poolSizes};
  VkDescriptorPool descriptorPool;
  CHECK(vkCreateDescriptorPool(device, &poolInfo, NULL, &descriptorPool));

  // Per frame slot resources
  Slot slots[slotCount];
  for (int i = 0; i < slotCount; i++) {
    Slot *s = &slots[i];
    memset(s, 0, sizeof(*s));
    s->vertices = createBuffer((grid + 1) * (grid + 1) * 12, inputUsage);
    s->instances = createBuffer(instanceCount * sizeof(VkAccelerationStructureInstanceKHR), inputUsage);
    s->scratch = createBuffer(6 * scratchRegion, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    s->results = createBuffer(width * height * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    s->blasStorage = createDeviceBuffer(blasSizes.accelerationStructureSize, storageUsage);
    s->transientStorage = createDeviceBuffer(blasSizes.accelerationStructureSize, storageUsage);
    s->tlasStorage = createDeviceBuffer(tlasSizes.accelerationStructureSize, storageUsage);
    s->smallStorage = createDeviceBuffer(smallSizes.accelerationStructureSize * smallCount, storageUsage);
    s->blas = createAsIn(&s->blasStorage, blasSizes.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
    s->tlas = createAsIn(&s->tlasStorage, tlasSizes.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);

    VkDescriptorSetAllocateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                           .descriptorPool = descriptorPool, .descriptorSetCount = 1,
                                           .pSetLayouts = &setLayout};
    CHECK(vkAllocateDescriptorSets(device, &setInfo, &s->set));
    VkWriteDescriptorSetAccelerationStructureKHR writeAs = {
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, .accelerationStructureCount = 1,
      .pAccelerationStructures = &s->tlas};
    VkDescriptorBufferInfo resultsInfo = {s->results.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &writeAs, .dstSet = s->set, .dstBinding = 0, .descriptorCount = 1,
       .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->set, .dstBinding = 1, .descriptorCount = 1,
       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &resultsInfo}};
    vkUpdateDescriptorSets(device, 2, writes, 0, NULL);

    VkCommandPoolCreateInfo cmdPoolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    CHECK(vkCreateCommandPool(device, &cmdPoolInfo, NULL, &s->pool));
    CHECK(vkCreateCommandPool(device, &cmdPoolInfo, NULL, &s->retracePool));
    VkCommandBufferAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->retracePool,
                                             .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    CHECK(vkAllocateCommandBuffers(device, &allocInfo, &s->retrace));
    VkCommandBufferBeginInfo reusable = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(s->retrace, &reusable));
    traceBarrier(s->retrace);
    vkCmdBindPipeline(s->retrace, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
    vkCmdBindDescriptorSets(s->retrace, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipelineLayout, 0, 1, &s->set, 0, NULL);
    cmdTraceRays(s->retrace, &raygenRegion, &missRegion, &hitRegion, &callableRegion, width, height, 1);
    CHECK(vkEndCommandBuffer(s->retrace));

    VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    CHECK(vkCreateFence(device, &fenceInfo, NULL, &s->fence));
    CHECK(vkCreateSemaphore(device, &semInfo, NULL, &s->acquired));
  }

  double warmStart = 0, warmEnd = 0, lateStart = 0;
  const unsigned warmFirst = frames > 2200 ? 100 : 0, warmLast = frames > 2200 ? 1100 : frames / 2;
  const unsigned lateFirst = frames > 2200 ? frames - 1000 : frames / 2;
  for (unsigned frame = 0; frame < frames; frame++) {
    Slot *s = &slots[frame % slotCount];
    CHECK(vkWaitForFences(device, 1, &s->fence, VK_TRUE, UINT64_MAX));
    CHECK(vkResetFences(device, 1, &s->fence));
    if (s->transient)
      destroyAs(device, s->transient, NULL);
    for (int i = 0; i < smallCount; i++)
      if (s->small[i])
        destroyAs(device, s->small[i], NULL);
    CHECK(vkResetCommandPool(device, s->pool, 0));
    if (frame == warmFirst) warmStart = now();
    if (frame == warmLast) warmEnd = now();
    if (frame == lateFirst) lateStart = now();

    animate(s, frame);
    s->transient = createAsIn(&s->transientStorage, blasSizes.accelerationStructureSize,
                              VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
    for (int i = 0; i < smallCount; i++)
      s->small[i] = createAsAt(&s->smallStorage, i * smallSizes.accelerationStructureSize,
                               smallSizes.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);

    uint32_t imageIndex;
    CHECK(vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, s->acquired, VK_NULL_HANDLE, &imageIndex));

    VkCommandBufferAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool,
                                             .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(device, &allocInfo, &cmd));
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cmd, &begin));

    triGeometry.geometry.triangles.vertexData.deviceAddress = s->vertices.address;
    VkAccelerationStructureBuildGeometryInfoKHR build = blasBuild;
    build.dstAccelerationStructure = s->blas;
    build.scratchData.deviceAddress = s->scratch.address;
    VkAccelerationStructureBuildGeometryInfoKHR transient = blasBuild;
    transient.dstAccelerationStructure = s->transient;
    transient.scratchData.deviceAddress = s->scratch.address + scratchRegion;
    VkAccelerationStructureBuildGeometryInfoKHR builds[] = {build, transient};
    cmdBuild(cmd, 2, builds, (const VkAccelerationStructureBuildRangeInfoKHR *[]){&triRange, &triRange});
    VkAccelerationStructureBuildGeometryInfoKHR smallBuilds[smallCount];
    const VkAccelerationStructureBuildRangeInfoKHR *smallRanges[smallCount];
    for (int i = 0; i < smallCount; i++) {
      smallBuilds[i] = blasBuild;
      smallBuilds[i].flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
      smallBuilds[i].dstAccelerationStructure = s->small[i];
      smallBuilds[i].scratchData.deviceAddress = s->scratch.address + 5 * scratchRegion + i * smallScratch;
      smallRanges[i] = &smallRange;
    }
    cmdBuild(cmd, smallCount, smallBuilds, smallRanges);
    asBarrier(cmd);
    VkAccelerationStructureBuildGeometryInfoKHR refit = build;
    refit.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    refit.srcAccelerationStructure = s->blas;
    refit.scratchData.deviceAddress = s->scratch.address + 2 * scratchRegion;
    cmdBuild(cmd, 1, &refit, triRanges);
    asBarrier(cmd);

    instGeometry.geometry.instances.data.deviceAddress = s->instances.address;
    VkAccelerationStructureBuildGeometryInfoKHR top = tlasBuild;
    top.dstAccelerationStructure = s->tlas;
    top.scratchData.deviceAddress = s->scratch.address + 3 * scratchRegion;
    cmdBuild(cmd, 1, &top, instRanges);
    asBarrier(cmd);
    VkAccelerationStructureBuildGeometryInfoKHR topRefit = top;
    topRefit.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    topRefit.srcAccelerationStructure = s->tlas;
    topRefit.scratchData.deviceAddress = s->scratch.address + 4 * scratchRegion;
    cmdBuild(cmd, 1, &topRefit, instRanges);
    traceBarrier(cmd);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipelineLayout, 0, 1, &s->set, 0, NULL);
    cmdTraceRays(cmd, &raygenRegion, &missRegion, &hitRegion, &callableRegion, width, height, 1);
    VkImageMemoryBarrier2 toPresent = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = images[imageIndex], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo presentDep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                                   .pImageMemoryBarriers = &toPresent};
    vkCmdPipelineBarrier2(cmd, &presentDep);
    CHECK(vkEndCommandBuffer(cmd));
    VkCommandBuffer submitted[] = {cmd, s->retrace};
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &s->acquired,
                           .pWaitDstStageMask = &waitStage, .commandBufferCount = 2, .pCommandBuffers = submitted,
                           .signalSemaphoreCount = 1, .pSignalSemaphores = &rendered[imageIndex]};
    CHECK(vkQueueSubmit(queue, 1, &submit, s->fence));
    VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                                .pWaitSemaphores = &rendered[imageIndex], .swapchainCount = 1,
                                .pSwapchains = &swapchain, .pImageIndices = &imageIndex};
    VkResult presented = vkQueuePresentKHR(queue, &present);
    if (presented != VK_SUCCESS && presented != VK_SUBOPTIMAL_KHR) {
      printf("FAIL: present -> %d\n", presented);
      return 1;
    }
  }
  const double end = now();
  CHECK(vkDeviceWaitIdle(device));

  int failures = 0;
  const double early = (warmEnd - warmStart) * 1000.0 / (warmLast - warmFirst);
  const double late = (end - lateStart) * 1000.0 / (frames - lateFirst);
  printf("%u frames, present mode %d: %.3f ms/frame for frames %u-%u, %.3f ms/frame for the last %u\n", frames,
         presentMode, early, warmFirst, warmLast, late, frames - lateFirst);
  if (late > early * 1.5 + 0.5) {
    printf("FAIL: frames got slower\n");
    failures++;
  }

  // The last frame's image: rays through the 8x8 instance grid hit at about t 5, the gaps miss
  const float *results = slots[(frames - 1) % slotCount].results.map;
  unsigned hits = 0, misses = 0, wrong = 0;
  for (unsigned i = 0; i < width * height; i++) {
    if (results[i] < 0)
      misses++;
    else if (results[i] > 4.0f && results[i] < 6.0f)
      hits++;
    else
      wrong++;
  }
  printf("last image: %u hits, %u misses, %u wrong\n", hits, misses, wrong);
  if (!hits || !misses || wrong) {
    printf("FAIL: wrong image\n");
    failures++;
  }

  for (int i = 0; i < slotCount; i++) {
    Slot *s = &slots[i];
    destroyAs(device, s->transient, NULL);
    destroyAs(device, s->blas, NULL);
    destroyAs(device, s->tlas, NULL);
    for (int b = 0; b < smallCount; b++)
      destroyAs(device, s->small[b], NULL);
    Buffer *buffers[] = {&s->vertices, &s->instances, &s->scratch, &s->results, &s->blasStorage,
                         &s->tlasStorage, &s->transientStorage, &s->smallStorage};
    for (unsigned b = 0; b < sizeof(buffers) / sizeof(buffers[0]); b++)
      destroyBuffer(buffers[b]);
    vkDestroyCommandPool(device, s->pool, NULL);
    vkDestroyCommandPool(device, s->retracePool, NULL);
    vkDestroyFence(device, s->fence, NULL);
    vkDestroySemaphore(device, s->acquired, NULL);
  }
  for (uint32_t i = 0; i < imageCount; i++)
    vkDestroySemaphore(device, rendered[i], NULL);
  vkDestroySwapchainKHR(device, swapchain, NULL);
  vkDestroySurfaceKHR(instance, surface, NULL);
  destroyBuffer(&sbt);
  destroyBuffer(&indices);
  vkDestroyDescriptorPool(device, descriptorPool, NULL);
  vkDestroyPipeline(device, pipeline, NULL);
  vkDestroyPipelineLayout(device, pipelineLayout, NULL);
  vkDestroyDescriptorSetLayout(device, setLayout, NULL);
  for (int i = 0; i < 3; i++)
    vkDestroyShaderModule(device, modules[i], NULL);
  vkDestroyDevice(device, NULL);

  failures += messageCount;
  printf("%s: %d validation messages, %d failures\n", failures ? "FAIL" : "PASS", messageCount, failures);
  return failures ? 1 : 0;
}
