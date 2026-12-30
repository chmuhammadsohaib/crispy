// SPDX-License-Identifier: MIT
// rtRefitTest: what refitting does to trace time. A BLAS of 20164 small triangles on a grid, refit every frame
// while each triangle drifts to another triangle's place (a fixed shuffle) over the first 300 of
// KK_REFIT_FRAMES (default 1200) frames, then stays scrambled; 1024x1024 rays each frame. Metal's refit keeps
// the tree built for the original layout, so with KK_RT_REFIT_LIMIT=0 (refit as asked) traces slow down as
// triangles move; with the default limit Crispier rebuilds every 9th update. It prints trace GPU ms per
// frame (and BLAS+TLAS ms) for each 100 frames, from KK_RT_STATS timestamps read back through a pipe.
// Shaders are in rt/ (stress.*). Run from this directory with KK_RT_STATS=1.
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

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s:%d %s -> %d\n", __FILE__, __LINE__, #x, r_); exit(1); } } while (0)

enum { side = 142, triangleCount = side * side, width = 1024, height = 1024 };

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


static int statsPipe[2];

// GPU trace and acceleration structure ms, and traces, from the rt-stats lines written to stderr so far (a pipe we read)
static void drainStats(double *traceMs, double *buildMs, unsigned *traces) {
  static char buffer[1 << 16];
  static size_t used;
  ssize_t n;
  while ((n = read(statsPipe[0], buffer + used, sizeof(buffer) - 1 - used)) > 0) {
    used += n;
    buffer[used] = 0;
    char *line;
    while ((line = strchr(buffer, '\n'))) {
      *line = 0;
      const char *trace = strstr(buffer, "| trace ");
      const char *gpu = strstr(buffer, "GPU AS ");
      if (strstr(buffer, "[kk] rt-stats") && trace && gpu) {
        unsigned count;
        double asMs, ms;
        if (sscanf(trace, "| trace %u", &count) == 1 && sscanf(gpu, "GPU AS %lf ms trace %lf ms", &asMs, &ms) == 2) {
          *traces += count;
          *traceMs += ms;
          *buildMs += asMs;
        }
      }
      size_t rest = used - (line + 1 - buffer);
      memmove(buffer, line + 1, rest);
      used = rest;
      buffer[used] = 0;
    }
    if (used == sizeof(buffer) - 1)
      used = 0;
  }
}

int main(void) {
  const char *framesText = getenv("KK_REFIT_FRAMES");
  const unsigned frames = framesText ? (unsigned)atoi(framesText) : 1200;
  // Capture our stderr (the driver's stats lines), non-blocking
  if (pipe(statsPipe) || dup2(statsPipe[1], 2) < 0) {
    printf("FAIL: pipe\n");
    return 1;
  }
  fcntl(statsPipe[0], F_SETFL, O_NONBLOCK);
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
  Buffer blasStorage = createDeviceBuffer(blasSizes.accelerationStructureSize, storageUsage);
  VkAccelerationStructureKHR blas = createAsIn(&blasStorage, blasSizes.accelerationStructureSize,
                                               VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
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

  VkCommandBufferAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commandPool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cmd;
  CHECK(vkAllocateCommandBuffers(device, &allocInfo, &cmd));
  const VkAccelerationStructureBuildRangeInfoKHR blasRange = {.primitiveCount = triangleCount};
  const VkAccelerationStructureBuildRangeInfoKHR tlasRange = {.primitiveCount = 1};
  const VkAccelerationStructureBuildRangeInfoKHR *blasRanges[] = {&blasRange};
  const VkAccelerationStructureBuildRangeInfoKHR *tlasRanges[] = {&tlasRange};

  printf("frames   GPU ms/frame (KK_RT_STATS): trace   BLAS+TLAS\n");
  double windowMs = 0, windowBuildMs = 0;
  unsigned windowTraces = 0;
  const double moveFrames = 300;
  for (unsigned frame = 0; frame < frames; frame++) {
    float s = frame / moveFrames;
    if (s > 1)
      s = 1;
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
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    VkAccelerationStructureBuildGeometryInfoKHR build = blasBuild;
    build.dstAccelerationStructure = blas;
    build.scratchData.deviceAddress = scratch.address;
    if (frame) {
      build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
      build.srcAccelerationStructure = blas;
    }
    cmdBuild(cmd, 1, &build, blasRanges);
    asBarrier(cmd);
    VkAccelerationStructureBuildGeometryInfoKHR top = tlasBuild;
    top.dstAccelerationStructure = tlas;
    top.scratchData.deviceAddress = tlasScratch.address;
    cmdBuild(cmd, 1, &top, tlasRanges);
    traceBarrier(cmd);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipelineLayout, 0, 1, &set, 0, NULL);
    cmdTraceRays(cmd, &raygenRegion, &missRegion, &hitRegion, &callableRegion, width, height, 1);
    CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    CHECK(vkQueueWaitIdle(queue));
    // KK_RT_STATS prints once a second; wait for a line every 100 frames so each window is complete
    if ((frame + 1) % 100 == 0) {
      usleep(1200000);
      drainStats(&windowMs, &windowBuildMs, &windowTraces);
      printf("%4u-%4u %25.3f %11.3f\n", frame - 98, frame + 1, windowTraces ? windowMs / windowTraces : 0.0,
             windowTraces ? windowBuildMs / windowTraces : 0.0);
      fflush(stdout);
      windowMs = 0;
      windowBuildMs = 0;
      windowTraces = 0;
    }
  }

  // Every ray should hit: the triangles still cover the grid, shuffled
  unsigned hits = 0;
  const float *out = results.map;
  for (unsigned i = 0; i < width * height; i++)
    hits += out[i] > 4.9f && out[i] < 5.1f;
  printf("last frame: %.1f%% of rays hit\n", 100.0 * hits / (width * height));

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
