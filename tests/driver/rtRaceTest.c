// SPDX-License-Identifier: MIT
// rtRaceTest: a bottom-level structure updated in place on one queue while rays from another queue go through it.
// An app shouldn't do that, but with a refit it gets away with it: the tree stays, only boxes move. When the
// driver does the update as a build (KK_RT_REFIT_LIMIT, KK_RT_REFIT_MIN_PRIMS) the rays follow a tree that's
// being written, unless the build goes into other memory (KK_RT_REBUILD_FRESH, the default). It runs for
// KK_RACE_SECONDS (default 60) and fails on a lost device. KK_RT_REBUILD_FRESH=0 loses it on purpose.
// KK_RACE_DECLARED_MB=<n> declares the structure far too large, as D3D12 games' do; with KK_RT_STATS=1 the driver's
// pool ("heaps of ... MiB") must stay near what the structure needs.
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
#include <fcntl.h>
#include <unistd.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ == VK_ERROR_DEVICE_LOST) { printf("FAIL: device lost after %.1f s (%u updates, %u traces)\n", now() - startTime, updates, traces); exit(1); } if (r_ != VK_SUCCESS) { printf("FAIL %s:%d %s -> %d\n", __FILE__, __LINE__, #x, r_); exit(1); } } while (0)

enum { side = 142, triangleCount = side * side, width = 1024, height = 1024 };

static VkInstance instance;
static VkDevice device;
static VkPhysicalDevice physicalDevice;
static VkQueue queue, updateQueue;
static uint32_t updateFamily;
static double startTime;
static unsigned updates, traces;

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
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
static PFN_vkCmdCopyAccelerationStructureKHR cmdCopy;

static VKAPI_ATTR VkBool32 VKAPI_CALL onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                VkDebugUtilsMessageTypeFlagsEXT type,
                                                const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
  // KK_RACE_DECLARED_MB: declared sizes overlap on purpose, as vkd3d-proton's do
  if (getenv("KK_RACE_DECLARED_MB") && (strstr(data->pMessage, "overlap") || strstr(data->pMessage, "duplicate_message_limit")))
    return VK_FALSE;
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
  VkQueueFamilyProperties families[8];
  uint32_t familyCount = 8;
  vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, families);
  for (uint32_t i = 1; i < familyCount && !updateFamily; i++)
    if (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT)
      updateFamily = i;
  if (!updateFamily && families[0].queueCount < 2) { printf("SKIP: one queue\n"); exit(0); }
  float priorities[2] = {1, 1};
  VkDeviceQueueCreateInfo queueInfos[2] = {
    {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = updateFamily ? 1 : 2, .pQueuePriorities = priorities},
    {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = updateFamily, .queueCount = 1, .pQueuePriorities = priorities}};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features2, .queueCreateInfoCount = updateFamily ? 2 : 1,
                                   .pQueueCreateInfos = queueInfos, .enabledExtensionCount = 4,
                                   .ppEnabledExtensionNames = deviceExts};
  CHECK(vkCreateDevice(physicalDevice, &deviceInfo, NULL, &device));
  vkGetDeviceQueue(device, 0, 0, &queue);
  vkGetDeviceQueue(device, updateFamily, updateFamily ? 0 : 1, &updateQueue);

#define LOAD(var, name) var = (void *)vkGetDeviceProcAddr(device, name); if (!var) { printf("FAIL: no %s\n", name); exit(1); }
  LOAD(createAs, "vkCreateAccelerationStructureKHR");
  LOAD(destroyAs, "vkDestroyAccelerationStructureKHR");
  LOAD(getBuildSizes, "vkGetAccelerationStructureBuildSizesKHR");
  LOAD(cmdBuild, "vkCmdBuildAccelerationStructuresKHR");
  LOAD(getAsAddress, "vkGetAccelerationStructureDeviceAddressKHR");
  LOAD(createRtPipelines, "vkCreateRayTracingPipelinesKHR");
  LOAD(getGroupHandles, "vkGetRayTracingShaderGroupHandlesKHR");
  LOAD(cmdTraceRays, "vkCmdTraceRaysKHR");
  LOAD(cmdCopy, "vkCmdCopyAccelerationStructureKHR");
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

// Structures that each declare the rest of a shared buffer, updated in place until the driver moves them, then copied
// and updated into each other (GTA V): none of it may take the declared size
static void churnDeclared(VkCommandPool pool, VkAccelerationStructureBuildGeometryInfoKHR build, uint32_t primitives,
                          VkDeviceSize declared, VkDeviceSize needed, VkDeviceAddress scratch, VkBufferUsageFlags usage) {
  enum { count = 8, rounds = 6, updatesInPlace = 10 };
  const VkDeviceSize step = (needed + 0xffff) & ~(VkDeviceSize)0xffff;
  Buffer storage = createDeviceBuffer(declared + step * count, usage);
  VkAccelerationStructureKHR as[count];
  for (int i = 0; i < count; i++)
    as[i] = createAsAt(&storage, step * i, declared + step * (count - i), VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR);
  const VkAccelerationStructureBuildRangeInfoKHR range = {.primitiveCount = primitives}, *ranges = &range;
  VkCommandBufferAllocateInfo alloc = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cmd;
  CHECK(vkAllocateCommandBuffers(device, &alloc, &cmd));
  build.scratchData.deviceAddress = scratch;
  for (int r = 0; r < rounds; r++) {
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    for (int i = 0; i < count; i++) {
      build.dstAccelerationStructure = as[i];
      if (!r) {
        build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        cmdBuild(cmd, 1, &build, &ranges);
        asBarrier(cmd);
      }
      build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
      build.srcAccelerationStructure = as[i];
      // Odd ones stay where they are: sources with the declared size, for structures that moved
      for (int u = 0; r && i % 2 == 0 && u < updatesInPlace; u++) {
        cmdBuild(cmd, 1, &build, &ranges);
        asBarrier(cmd);
      }
    }
    for (int i = 0; r && i < count; i++) {
      VkCopyAccelerationStructureInfoKHR copy = {VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR, .src = as[i],
        .dst = as[(i + 1) % count], .mode = r % 2 ? VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR
                                                  : VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR};
      cmdCopy(cmd, &copy);
      asBarrier(cmd);
      build.srcAccelerationStructure = as[i];
      build.dstAccelerationStructure = as[(i + 3) % count];
      cmdBuild(cmd, 1, &build, &ranges);
      asBarrier(cmd);
    }
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
  }
  sleep(2);  // KK_RT_STATS reports with everything still there
  for (int i = 0; i < count; i++)
    destroyAs(device, as[i], NULL);
  destroyBuffer(&storage);
}

int main(void) {
  const char *secondsText = getenv("KK_RACE_SECONDS");
  const double seconds = secondsText ? atof(secondsText) : 60;
  setupDevice();
  VkCommandPool commandPool;
  VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  CHECK(vkCreateCommandPool(device, &poolInfo, NULL, &commandPool));

  // Pipeline (as rtStressTest)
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

  // Triangles: start on a grid covering [-4, 4]^2, each heading for a shuffled grid cell
  const VkBufferUsageFlags inputUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  const VkBufferUsageFlags storageUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
  Buffer vertices = createBuffer((VkDeviceSize)triangleCount * 36, inputUsage);
  static float start[triangleCount][2], target[triangleCount][2];
  static uint32_t order[triangleCount];
  for (uint32_t i = 0; i < triangleCount; i++)
    order[i] = i;
  srand(7);
  for (uint32_t i = triangleCount - 1; i > 0; i--) {
    uint32_t j = rand() % (i + 1), t = order[i];
    order[i] = order[j];
    order[j] = t;
  }
  const float cell = 8.0f / side;
  for (uint32_t i = 0; i < triangleCount; i++) {
    start[i][0] = -4 + (i % side + 0.5f) * cell;
    start[i][1] = -4 + (i / side + 0.5f) * cell;
  }
  for (uint32_t i = 0; i < triangleCount; i++) {
    target[i][0] = start[order[i]][0];
    target[i][1] = start[order[i]][1];
  }

  VkAccelerationStructureGeometryKHR geometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
    .geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                           .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = 12,
                           .vertexData.deviceAddress = vertices.address, .maxVertex = triangleCount * 3 - 1,
                           .indexType = VK_INDEX_TYPE_NONE_KHR}};
  VkAccelerationStructureBuildGeometryInfoKHR blasBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &geometry};
  uint32_t count = triangleCount;
  VkAccelerationStructureBuildSizesInfoKHR blasSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blasBuild, &count, &blasSizes);
  // KK_RACE_DECLARED_MB: as vkd3d-proton does for D3D12, the structure is GENERIC and declared as the rest of its
  // buffer, whatever it needs. The driver must not take that much for each update it moves (30 GB in GTA V).
  const char *declaredText = getenv("KK_RACE_DECLARED_MB");
  const VkDeviceSize declared = declaredText ? (VkDeviceSize)atoi(declaredText) << 20 : blasSizes.accelerationStructureSize;
  Buffer blasStorage = createDeviceBuffer(declared, storageUsage);
  VkAccelerationStructureKHR blas = createAsIn(&blasStorage, declared,
                                               declaredText ? VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR
                                                            : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
  VkDeviceSize scratchSize = blasSizes.buildScratchSize > blasSizes.updateScratchSize ? blasSizes.buildScratchSize
                                                                                     : blasSizes.updateScratchSize;
  Buffer scratch = createBuffer(scratchSize + 65536, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

  Buffer instances = createBuffer(sizeof(VkAccelerationStructureInstanceKHR), inputUsage);
  *(VkAccelerationStructureInstanceKHR *)instances.map = (VkAccelerationStructureInstanceKHR){
    .transform = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, .mask = 0xff,
    .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR, .accelerationStructureReference = asAddress(blas)};
  VkAccelerationStructureGeometryKHR instGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
    .geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                           .data.deviceAddress = instances.address}};
  VkAccelerationStructureBuildGeometryInfoKHR tlasBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
    .geometryCount = 1, .pGeometries = &instGeometry};
  uint32_t one = 1;
  VkAccelerationStructureBuildSizesInfoKHR tlasSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlasBuild, &one, &tlasSizes);
  Buffer tlasStorage = createDeviceBuffer(tlasSizes.accelerationStructureSize, storageUsage);
  VkAccelerationStructureKHR tlas = createAsIn(&tlasStorage, tlasSizes.accelerationStructureSize,
                                               VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
  Buffer tlasScratch = createBuffer(tlasSizes.buildScratchSize + 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

  Buffer results = createBuffer(width * height * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
  VkDescriptorPoolCreateInfo descriptorPoolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                                   .poolSizeCount = 2, .pPoolSizes = poolSizes};
  VkDescriptorPool descriptorPool;
  CHECK(vkCreateDescriptorPool(device, &descriptorPoolInfo, NULL, &descriptorPool));
  VkDescriptorSetAllocateInfo setInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = descriptorPool,
                                         .descriptorSetCount = 1, .pSetLayouts = &setLayout};
  VkDescriptorSet set;
  CHECK(vkAllocateDescriptorSets(device, &setInfo, &set));
  VkWriteDescriptorSetAccelerationStructureKHR writeAs = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                          .accelerationStructureCount = 1, .pAccelerationStructures = &tlas};
  VkDescriptorBufferInfo resultsInfo = {results.buffer, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet writes[] = {
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &writeAs, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &resultsInfo}};
  vkUpdateDescriptorSets(device, 2, writes, 0, NULL);

  enum { inFlight = 3 };
  VkCommandPoolCreateInfo updatePoolInfo = poolInfo;
  updatePoolInfo.queueFamilyIndex = updateFamily;
  VkCommandPool updatePool;
  CHECK(vkCreateCommandPool(device, &updatePoolInfo, NULL, &updatePool));
  VkCommandBufferAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commandPool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = inFlight};
  VkCommandBuffer traceCmds[inFlight], updateCmds[inFlight];
  CHECK(vkAllocateCommandBuffers(device, &allocInfo, traceCmds));
  allocInfo.commandPool = updatePool;
  CHECK(vkAllocateCommandBuffers(device, &allocInfo, updateCmds));
  VkFence traceFences[inFlight], updateFences[inFlight];
  VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
  for (int i = 0; i < inFlight; i++) {
    CHECK(vkCreateFence(device, &fenceInfo, NULL, &traceFences[i]));
    CHECK(vkCreateFence(device, &fenceInfo, NULL, &updateFences[i]));
  }
  const VkAccelerationStructureBuildRangeInfoKHR blasRange = {.primitiveCount = triangleCount};
  const VkAccelerationStructureBuildRangeInfoKHR tlasRange = {.primitiveCount = 1};
  const VkAccelerationStructureBuildRangeInfoKHR *blasRanges[] = {&blasRange};
  const VkAccelerationStructureBuildRangeInfoKHR *tlasRanges[] = {&tlasRange};

  startTime = now();
  if (declaredText)
    churnDeclared(commandPool, blasBuild, triangleCount, declared, blasSizes.accelerationStructureSize, scratch.address,
                  storageUsage);
  startTime = now();
  double lastPrint = startTime;
  for (unsigned frame = 0; now() - startTime < seconds; frame++) {
    // Updates: the triangles shuffled more or less, a different amount each time
    const unsigned u = frame % inFlight;
    if (!frame || vkGetFenceStatus(device, updateFences[u]) == VK_SUCCESS || frame % 4 == 0) {
      CHECK(vkWaitForFences(device, 1, &updateFences[u], VK_TRUE, UINT64_MAX));
      CHECK(vkResetFences(device, 1, &updateFences[u]));
      const float s = frame ? (rand() % 1000) / 1000.0f : 0;
      float *v = vertices.map;
      const float r = cell * 0.45f;
      for (uint32_t i = 0; i < triangleCount; i++, v += 9) {
        const float x = start[i][0] + (target[i][0] - start[i][0]) * s;
        const float y = start[i][1] + (target[i][1] - start[i][1]) * s;
        const float tri[9] = {x - r, y - r, 0, x + r, y - r, 0, x, y + r, 0};
        memcpy(v, tri, sizeof(tri));
      }
      VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      VkCommandBuffer cmd = updateCmds[u];
      CHECK(vkBeginCommandBuffer(cmd, &begin));
      asBarrier(cmd);
      VkAccelerationStructureBuildGeometryInfoKHR build = blasBuild;
      build.dstAccelerationStructure = blas;
      build.scratchData.deviceAddress = scratch.address;
      if (frame) {
        build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        build.srcAccelerationStructure = blas;
      }
      cmdBuild(cmd, 1, &build, blasRanges);
      asBarrier(cmd);
      CHECK(vkEndCommandBuffer(cmd));
      VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
      CHECK(vkQueueSubmit(updateQueue, 1, &submit, updateFences[u]));
      if (!frame)
        CHECK(vkQueueWaitIdle(updateQueue));
      updates++;
    }

    // Traces, with a new top-level structure, not waiting for the updates
    const unsigned t = frame % inFlight;
    CHECK(vkWaitForFences(device, 1, &traceFences[t], VK_TRUE, UINT64_MAX));
    CHECK(vkResetFences(device, 1, &traceFences[t]));
    VkCommandBuffer cmd = traceCmds[t];
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    asBarrier(cmd);
    VkAccelerationStructureBuildGeometryInfoKHR top = tlasBuild;
    top.dstAccelerationStructure = tlas;
    top.scratchData.deviceAddress = tlasScratch.address;
    cmdBuild(cmd, 1, &top, tlasRanges);
    traceBarrier(cmd);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipelineLayout, 0, 1, &set, 0, NULL);
    for (int i = 0; i < 4; i++) {
      cmdTraceRays(cmd, &raygenRegion, &missRegion, &hitRegion, &callableRegion, width, height, 1);
      traceBarrier(cmd);
    }
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &submit, traceFences[t]));
    traces += 4;
    if (now() - lastPrint >= 10) {
      lastPrint = now();
      printf("%3.0f s: %u updates, %u traces\n", lastPrint - startTime, updates, traces);
      fflush(stdout);
    }
  }
  CHECK(vkDeviceWaitIdle(device));
  printf("%u updates, %u traces in %.0f s\n", updates, traces, now() - startTime);

  for (int i = 0; i < inFlight; i++) {
    vkDestroyFence(device, traceFences[i], NULL);
    vkDestroyFence(device, updateFences[i], NULL);
  }
  vkDestroyCommandPool(device, updatePool, NULL);
  destroyAs(device, tlas, NULL);
  destroyAs(device, blas, NULL);
  Buffer *buffers[] = {&sbt, &vertices, &blasStorage, &scratch, &instances, &tlasStorage, &tlasScratch, &results};
  for (unsigned i = 0; i < sizeof(buffers) / sizeof(buffers[0]); i++)
    destroyBuffer(buffers[i]);
  vkDestroyDescriptorPool(device, descriptorPool, NULL);
  vkDestroyPipeline(device, pipeline, NULL);
  vkDestroyPipelineLayout(device, pipelineLayout, NULL);
  vkDestroyDescriptorSetLayout(device, setLayout, NULL);
  for (int i = 0; i < 3; i++)
    vkDestroyShaderModule(device, modules[i], NULL);
  vkDestroyCommandPool(device, commandPool, NULL);
  vkDestroyDevice(device, NULL);
  printf("%s: %d validation messages\n", messageCount ? "FAIL" : "PASS", messageCount);
  return messageCount ? 1 : 0;
}
