// SPDX-License-Identifier: MIT
// rtStatsTest: rtTest, then KK_RT_STATS_SECONDS (default 3) seconds of a loop for KK_RT_STATS=1. Each iteration
// submits a reusable command buffer (re-recorded on resubmission) with one BLAS build, BLAS update, compaction,
// clone, TLAS build, TLAS update and two traces, and presents to an offscreen CAMetalLayer. It prints the totals the
// driver's rt-stats lines must add up to.
//
// rtTest: Crispier ray tracing pipelines, on the asTest scene. Raygen, miss, closest-hit,
// any-hit (triangles), intersection (procedural), callable, and a secondary ray from closest-hit.
// Shaders are in rt/. Run from this directory.
// Based on asTest.c:
// Builds triangle and AABB BLASes (placed and non-placed), TLASes from plain instances and
// from an array of pointers (with an inactive instance), compacts, clones a compacted BLAS
// into a compact-sized destination, refits, writes an AS descriptor, and frees everything.
// Run with the Vulkan validation layer and MTL_DEBUG_LAYER=1; any message counts as a failure.
#define VK_USE_PLATFORM_METAL_EXT
#include <vulkan/vulkan.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s:%d %s -> %d\n", __FILE__, __LINE__, #x, r_); exit(1); } } while (0)

static VkInstance instance;
static VkDevice device;
static VkPhysicalDevice physicalDevice;
static VkQueue queue;
static VkCommandPool commandPool;
static uint32_t memoryType = UINT32_MAX;
static int messageCount;

static PFN_vkCreateAccelerationStructureKHR createAs;
static PFN_vkDestroyAccelerationStructureKHR destroyAs;
static PFN_vkGetAccelerationStructureBuildSizesKHR getBuildSizes;
static PFN_vkCmdBuildAccelerationStructuresKHR cmdBuild;
static PFN_vkCmdCopyAccelerationStructureKHR cmdCopy;
static PFN_vkCmdWriteAccelerationStructuresPropertiesKHR cmdWriteProps;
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

static void destroyBuffer(Buffer *b) {
  vkDestroyBuffer(device, b->buffer, NULL);
  vkFreeMemory(device, b->memory, NULL);
}

static VkCommandBuffer beginCommands(void) {
  VkCommandBufferAllocateInfo info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commandPool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cmd;
  CHECK(vkAllocateCommandBuffers(device, &info, &cmd));
  VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  CHECK(vkBeginCommandBuffer(cmd, &begin));
  return cmd;
}

static void submitAndWait(VkCommandBuffer cmd) {
  CHECK(vkEndCommandBuffer(cmd));
  VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
  CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
  CHECK(vkQueueWaitIdle(queue));
  vkFreeCommandBuffers(device, commandPool, 1, &cmd);
}

static void asBarrier(VkCommandBuffer cmd) {
  VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                              .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                              .dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                                               VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
  vkCmdPipelineBarrier2(cmd, &dep);
}

static VkAccelerationStructureKHR createAsIn(Buffer *storage, VkDeviceSize offset, VkDeviceSize size,
                                             VkAccelerationStructureTypeKHR type) {
  VkAccelerationStructureCreateInfoKHR info = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
                                               .buffer = storage->buffer, .offset = offset, .size = size, .type = type};
  VkAccelerationStructureKHR as;
  CHECK(createAs(device, &info, NULL, &as));
  return as;
}

static VkDeviceAddress asAddress(VkAccelerationStructureKHR as) {
  VkAccelerationStructureDeviceAddressInfoKHR info = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                                                      .accelerationStructure = as};
  return getAsAddress(device, &info);
}

static void setupDevice(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "asTest", .apiVersion = VK_API_VERSION_1_3};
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
  CHECK(createMessenger(instance, &messenger, NULL, &messengerHandle));
  uint32_t count = 1;
  vkEnumeratePhysicalDevices(instance, &count, &physicalDevice);

  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(physicalDevice, &props);
  printf("device: %s\n", props.deviceName);

  VkPhysicalDeviceMemoryProperties memProps;
  vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
  for (uint32_t i = 0; i < memProps.memoryTypeCount && memoryType == UINT32_MAX; i++)
    if ((memProps.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
      memoryType = i;

  VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeatures = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR, .rayTracingPipeline = VK_TRUE};
  VkPhysicalDeviceRayQueryFeaturesKHR rqFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
                                                    &rtFeatures, .rayQuery = VK_TRUE};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rqFeatures, .accelerationStructure = VK_TRUE};
  VkPhysicalDeviceVulkan13Features features13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &asFeatures,
                                                 .synchronization2 = VK_TRUE};
  VkPhysicalDeviceVulkan12Features features12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13,
                                                 .bufferDeviceAddress = VK_TRUE};
  const char *deviceExts[] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                              VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
                              VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features12,
                                         .features.shaderInt64 = VK_TRUE};
  float priority = 1.0f;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features2, .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &queueInfo, .enabledExtensionCount = 5,
                                   .ppEnabledExtensionNames = deviceExts};
  CHECK(vkCreateDevice(physicalDevice, &deviceInfo, NULL, &device));
  vkGetDeviceQueue(device, 0, 0, &queue);
  VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  CHECK(vkCreateCommandPool(device, &poolInfo, NULL, &commandPool));

#define LOAD(var, name) var = (void *)vkGetDeviceProcAddr(device, name); if (!var) { printf("FAIL: no %s\n", name); exit(1); }
  LOAD(createAs, "vkCreateAccelerationStructureKHR");
  LOAD(destroyAs, "vkDestroyAccelerationStructureKHR");
  LOAD(getBuildSizes, "vkGetAccelerationStructureBuildSizesKHR");
  LOAD(cmdBuild, "vkCmdBuildAccelerationStructuresKHR");
  LOAD(cmdCopy, "vkCmdCopyAccelerationStructureKHR");
  LOAD(cmdWriteProps, "vkCmdWriteAccelerationStructuresPropertiesKHR");
  LOAD(getAsAddress, "vkGetAccelerationStructureDeviceAddressKHR");
  LOAD(createRtPipelines, "vkCreateRayTracingPipelinesKHR");
  LOAD(getGroupHandles, "vkGetRayTracingShaderGroupHandlesKHR");
  LOAD(cmdTraceRays, "vkCmdTraceRaysKHR");
}

int main(void) {
  setupDevice();
  const VkBufferUsageFlags inputUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  const VkBufferUsageFlags storageUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
  const VkBufferUsageFlags scratchUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

  // Geometry: two triangles (indexed), a transform, two AABBs.
  Buffer vertices = createBuffer(4096, inputUsage);
  float vertexData[] = {-1, -1, 0, 1, -1, 0, 0, 1, 0, -1, -1, 1, 1, -1, 1, 0, 1, 1};
  memcpy(vertices.map, vertexData, sizeof(vertexData));
  Buffer indices = createBuffer(4096, inputUsage);
  uint32_t indexData[] = {0, 1, 2, 3, 4, 5};
  memcpy(indices.map, indexData, sizeof(indexData));
  Buffer transform = createBuffer(4096, inputUsage);
  VkTransformMatrixKHR identity = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
  memcpy(transform.map, &identity, sizeof(identity));
  Buffer aabbs = createBuffer(4096, inputUsage);
  VkAabbPositionsKHR aabbData[] = {{-1, -1, -1, 1, 1, 1}, {2, 2, 2, 3, 3, 3}};
  memcpy(aabbs.map, aabbData, sizeof(aabbData));

  VkAccelerationStructureGeometryKHR triGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
    .geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                           .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = vertices.address,
                           .vertexStride = 12, .maxVertex = 5, .indexType = VK_INDEX_TYPE_UINT32,
                           .indexData.deviceAddress = indices.address, .transformData.deviceAddress = transform.address}};
  VkAccelerationStructureGeometryKHR aabbGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_AABBS_KHR,
    .geometry.aabbs = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR,
                       .data.deviceAddress = aabbs.address, .stride = sizeof(VkAabbPositionsKHR)}};

  VkAccelerationStructureBuildGeometryInfoKHR triBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &triGeometry};
  VkAccelerationStructureBuildGeometryInfoKHR aabbBuild = triBuild;
  aabbBuild.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
  aabbBuild.pGeometries = &aabbGeometry;

  VkAccelerationStructureBuildSizesInfoKHR triSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  VkAccelerationStructureBuildSizesInfoKHR aabbSizes = triSizes;
  uint32_t triCount = 2, aabbCount = 2;
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &triBuild, &triCount, &triSizes);
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &aabbBuild, &aabbCount, &aabbSizes);
  printf("tri BLAS: size %llu scratch %llu | aabb BLAS: size %llu scratch %llu update %llu\n",
         (unsigned long long)triSizes.accelerationStructureSize, (unsigned long long)triSizes.buildScratchSize,
         (unsigned long long)aabbSizes.accelerationStructureSize, (unsigned long long)aabbSizes.buildScratchSize,
         (unsigned long long)aabbSizes.updateScratchSize);

  // Triangle BLAS at offset 0 (placed in the heap); AABB BLAS at offset 256 (separate allocation).
  Buffer blasStorage = createBuffer(1 << 20, storageUsage);
  VkAccelerationStructureKHR triBlas = createAsIn(&blasStorage, 0, triSizes.accelerationStructureSize,
                                                  VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
  VkAccelerationStructureKHR aabbBlas = createAsIn(&blasStorage, 65536 + 256, aabbSizes.accelerationStructureSize,
                                                   VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
  Buffer scratch = createBuffer(1 << 20, scratchUsage);

  VkQueryPoolCreateInfo queryInfo = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                     .queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, .queryCount = 2};
  VkQueryPool queryPool;
  CHECK(vkCreateQueryPool(device, &queryInfo, NULL, &queryPool));

  VkCommandBuffer cmd = beginCommands();
  vkCmdResetQueryPool(cmd, queryPool, 0, 2);
  triBuild.dstAccelerationStructure = triBlas;
  triBuild.scratchData.deviceAddress = scratch.address;
  aabbBuild.dstAccelerationStructure = aabbBlas;
  aabbBuild.scratchData.deviceAddress = scratch.address + 65536;
  VkAccelerationStructureBuildRangeInfoKHR triRange = {.primitiveCount = 2};
  VkAccelerationStructureBuildRangeInfoKHR aabbRange = {.primitiveCount = 2};
  VkAccelerationStructureBuildGeometryInfoKHR blasBuilds[] = {triBuild, aabbBuild};
  const VkAccelerationStructureBuildRangeInfoKHR *blasRanges[] = {&triRange, &aabbRange};
  cmdBuild(cmd, 2, blasBuilds, blasRanges);
  asBarrier(cmd);
  cmdWriteProps(cmd, 1, &triBlas, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, queryPool, 0);
  submitAndWait(cmd);

  uint64_t compactedSize = 0;
  CHECK(vkGetQueryPoolResults(device, queryPool, 0, 1, sizeof(compactedSize), &compactedSize, sizeof(compactedSize),
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
  printf("compacted size of tri BLAS: %llu (built %llu)\n", (unsigned long long)compactedSize,
         (unsigned long long)triSizes.accelerationStructureSize);
  int failures = 0;
  if (compactedSize == 0 || compactedSize > triSizes.accelerationStructureSize) {
    printf("FAIL: implausible compacted size\n");
    failures++;
  }

  // Compact, then clone the compacted BLAS into a buffer of exactly the compacted size (idTech's pattern).
  Buffer compactStorage = createBuffer(1 << 20, storageUsage);
  VkAccelerationStructureKHR compactBlas = createAsIn(&compactStorage, 0, compactedSize,
                                                      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
  VkAccelerationStructureKHR cloneBlas = createAsIn(&compactStorage, 32768 + 256, compactedSize,
                                                    VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
  cmd = beginCommands();
  VkCopyAccelerationStructureInfoKHR compact = {VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR,
                                                .src = triBlas, .dst = compactBlas,
                                                .mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR};
  cmdCopy(cmd, &compact);
  asBarrier(cmd);
  VkCopyAccelerationStructureInfoKHR clone = {VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR,
                                              .src = compactBlas, .dst = cloneBlas,
                                              .mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR};
  cmdCopy(cmd, &clone);
  asBarrier(cmd);

  // Refit the AABB BLAS in place after moving a box.
  aabbData[1].minX = 4; aabbData[1].maxX = 5;
  memcpy(aabbs.map, aabbData, sizeof(aabbData));
  VkAccelerationStructureBuildGeometryInfoKHR refit = aabbBuild;
  refit.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
  refit.srcAccelerationStructure = aabbBlas;
  const VkAccelerationStructureBuildRangeInfoKHR *refitRanges[] = {&aabbRange};
  cmdBuild(cmd, 1, &refit, refitRanges);
  asBarrier(cmd);
  submitAndWait(cmd);

  // TLASes: plain instance array (compacted clone, AABB BLAS, inactive) and the array-of-pointers form.
  VkAccelerationStructureInstanceKHR instanceData[3] = {
    {.transform = identity, .instanceCustomIndex = 7, .mask = 0xff, .accelerationStructureReference = asAddress(cloneBlas)},
    {.transform = identity, .instanceCustomIndex = 8, .mask = 0x0f, .instanceShaderBindingTableRecordOffset = 1,
     .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR, .accelerationStructureReference = asAddress(aabbBlas)},
    {.transform = identity, .mask = 0xff, .accelerationStructureReference = 0},
  };
  Buffer instances = createBuffer(4096, inputUsage);
  memcpy(instances.map, instanceData, sizeof(instanceData));
  Buffer pointers = createBuffer(4096, inputUsage);
  for (int i = 0; i < 3; i++)
    ((VkDeviceAddress *)pointers.map)[i] = instances.address + i * sizeof(VkAccelerationStructureInstanceKHR);
  printf("BLAS addresses: tri %llx clone %llx aabb %llx\n", (unsigned long long)asAddress(triBlas),
         (unsigned long long)asAddress(cloneBlas), (unsigned long long)asAddress(aabbBlas));
  if (!asAddress(triBlas) || asAddress(triBlas) == asAddress(cloneBlas)) {
    printf("FAIL: bad acceleration structure addresses\n");
    failures++;
  }

  VkAccelerationStructureGeometryKHR instGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
    .geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                           .data.deviceAddress = instances.address}};
  VkAccelerationStructureGeometryKHR ptrGeometry = instGeometry;
  ptrGeometry.geometry.instances.arrayOfPointers = VK_TRUE;
  ptrGeometry.geometry.instances.data.deviceAddress = pointers.address;
  VkAccelerationStructureBuildGeometryInfoKHR tlasBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &instGeometry};
  VkAccelerationStructureBuildSizesInfoKHR tlasSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  uint32_t instanceCount = 3;
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlasBuild, &instanceCount, &tlasSizes);
  printf("TLAS: size %llu scratch %llu\n", (unsigned long long)tlasSizes.accelerationStructureSize,
         (unsigned long long)tlasSizes.buildScratchSize);

  Buffer tlasStorage = createBuffer(1 << 20, storageUsage);
  VkAccelerationStructureKHR tlas = createAsIn(&tlasStorage, 0, tlasSizes.accelerationStructureSize,
                                               VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
  VkAccelerationStructureKHR ptrTlas = createAsIn(&tlasStorage, 256 * 1024 + 512, tlasSizes.accelerationStructureSize,
                                                  VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
  cmd = beginCommands();
  VkAccelerationStructureBuildGeometryInfoKHR tlasBuilds[2] = {tlasBuild, tlasBuild};
  tlasBuilds[0].dstAccelerationStructure = tlas;
  tlasBuilds[0].scratchData.deviceAddress = scratch.address;
  tlasBuilds[1].dstAccelerationStructure = ptrTlas;
  tlasBuilds[1].pGeometries = &ptrGeometry;
  tlasBuilds[1].scratchData.deviceAddress = scratch.address + 262144;
  VkAccelerationStructureBuildRangeInfoKHR tlasRange = {.primitiveCount = 3};
  const VkAccelerationStructureBuildRangeInfoKHR *tlasRanges[] = {&tlasRange, &tlasRange};
  cmdBuild(cmd, 2, tlasBuilds, tlasRanges);
  asBarrier(cmd);
  submitAndWait(cmd);

  // Trace with a ray tracing pipeline.
  Buffer results = createBuffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  memset(results.map, 0, 4096);
  VkDescriptorSetLayoutBinding bindings[] = {
    {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1,
     VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_RAYGEN_BIT_KHR}};
  VkDescriptorSetLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                .bindingCount = 2, .pBindings = bindings};
  VkDescriptorSetLayout setLayout;
  CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, NULL, &setLayout));
  VkDescriptorPoolSize poolSizes[] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
  VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                         .poolSizeCount = 2, .pPoolSizes = poolSizes};
  VkDescriptorPool descriptorPool;
  CHECK(vkCreateDescriptorPool(device, &poolInfo, NULL, &descriptorPool));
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

  const char *stageFiles[] = {"rt/raygen.spv", "rt/miss.spv", "rt/chit.spv", "rt/ahit.spv",
                              "rt/isec.spv", "rt/chitProc.spv", "rt/callable.spv"};
  const VkShaderStageFlagBits stageBits[] = {
    VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
    VK_SHADER_STAGE_ANY_HIT_BIT_KHR, VK_SHADER_STAGE_INTERSECTION_BIT_KHR, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
    VK_SHADER_STAGE_CALLABLE_BIT_KHR};
  VkShaderModule modules[7];
  VkPipelineShaderStageCreateInfo stages[7];
  for (int i = 0; i < 7; i++) {
    FILE *f = fopen(stageFiles[i], "rb");
    if (!f) { printf("FAIL: %s missing\n", stageFiles[i]); return 1; }
    static uint32_t spv[65536];
    size_t size = fread(spv, 1, sizeof(spv), f);
    fclose(f);
    VkShaderModuleCreateInfo moduleInfo = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = spv};
    CHECK(vkCreateShaderModule(device, &moduleInfo, NULL, &modules[i]));
    stages[i] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                  .stage = stageBits[i], .module = modules[i], .pName = "main"};
  }
  // Groups: 0 raygen, 1 miss, 2 triangles (chit), 3 triangles (chit + any-hit), 4 procedural, 5 callable.
  const uint32_t unused = VK_SHADER_UNUSED_KHR;
  VkRayTracingShaderGroupCreateInfoKHR groups[6] = {
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR, .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
     .generalShader = 0, .closestHitShader = unused, .anyHitShader = unused, .intersectionShader = unused},
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR, .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
     .generalShader = 1, .closestHitShader = unused, .anyHitShader = unused, .intersectionShader = unused},
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
     .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
     .generalShader = unused, .closestHitShader = 2, .anyHitShader = unused, .intersectionShader = unused},
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
     .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
     .generalShader = unused, .closestHitShader = 2, .anyHitShader = 3, .intersectionShader = unused},
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
     .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR,
     .generalShader = unused, .closestHitShader = 5, .anyHitShader = unused, .intersectionShader = 4},
    {VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR, .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
     .generalShader = 6, .closestHitShader = unused, .anyHitShader = unused, .intersectionShader = unused},
  };
  VkPipelineLayoutCreateInfo pipelineLayoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                                   .pSetLayouts = &setLayout};
  VkPipelineLayout pipelineLayout;
  CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, NULL, &pipelineLayout));
  VkRayTracingPipelineCreateInfoKHR rtInfo = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
    .stageCount = 7, .pStages = stages, .groupCount = 6, .pGroups = groups, .maxPipelineRayRecursionDepth = 2,
    .layout = pipelineLayout};
  VkPipeline pipeline;
  CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &rtInfo, NULL, &pipeline));

  // SBT: raygen at 0, miss at 64, hit records at 128 (record 0: group 3, record 1: group 4), callable at 256.
  uint8_t handles[6 * 32];
  CHECK(getGroupHandles(device, pipeline, 0, 6, sizeof(handles), handles));
  Buffer sbt = createBuffer(4096, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR);
  memset(sbt.map, 0, 4096);
  memcpy((uint8_t *)sbt.map + 0, handles + 0 * 32, 32);
  memcpy((uint8_t *)sbt.map + 64, handles + 1 * 32, 32);
  memcpy((uint8_t *)sbt.map + 128, handles + 3 * 32, 32);
  memcpy((uint8_t *)sbt.map + 192, handles + 4 * 32, 32);
  memcpy((uint8_t *)sbt.map + 256, handles + 5 * 32, 32);
  VkStridedDeviceAddressRegionKHR raygenRegion = {sbt.address + 0, 64, 64};
  VkStridedDeviceAddressRegionKHR missRegion = {sbt.address + 64, 64, 64};
  VkStridedDeviceAddressRegionKHR hitRegion = {sbt.address + 128, 64, 128};
  VkStridedDeviceAddressRegionKHR callableRegion = {sbt.address + 256, 64, 64};

  cmd = beginCommands();
  VkMemoryBarrier2 toTrace = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                              .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                              .dstStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
                              .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &toTrace};
  vkCmdPipelineBarrier2(cmd, &dep);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipelineLayout, 0, 1, &set, 0, NULL);
  cmdTraceRays(cmd, &raygenRegion, &missRegion, &hitRegion, &callableRegion, 5, 1, 1);
  submitAndWait(cmd);

  const float expected[5][12] = {
    {1, 5, 7, 0, 0.25f, 0.5f, 0, 0, 0, 0, 0, 0},       // triangle A
    {0, -1, -1, -1, -9, -9, -9, -9, 0, 0, 0, 0},       // miss
    {2, 4.5f, 8, 1, 0.5f, 7, 0, 1, 0, 0, 0, 0},        // procedural box 1, reported t 4.5 kind 7
    {1, 5, 7, 0, 0.25f, 0.5f, 1, 0, 0, 0, 0, 0},       // any-hit rejects triangle B, A from above
    {1, 5, 7, 0, 0.25f, 0.5f, 0, 0, 42, 99, 1, 0},     // callable doubled 21, secondary ray missed
  };
  const float *out = results.map;
  for (int i = 0; i < 5; i++) {
    const float *got = out + i * 12;
    int ok = 1;
    for (int j = 0; j < 12; j++)
      if (got[j] < expected[i][j] - 1e-3f || got[j] > expected[i][j] + 1e-3f)
        ok = 0;
    printf("ray %d: a (%.0f %.3f %.0f %.0f) b (%.3f %.3f %.0f %.0f) c (%.0f %.0f %.0f %.0f) %s\n", i, got[0], got[1],
           got[2], got[3], got[4], got[5], got[6], got[7], got[8], got[9], got[10], got[11], ok ? "ok" : "WRONG");
    failures += !ok;
  }

  // Stats loop
  // An offscreen CAMetalLayer, made through the Objective-C runtime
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
  VkSwapchainCreateInfoKHR swapchainInfo = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface,
    .minImageCount = caps.minImageCount, .imageFormat = format.format, .imageColorSpace = format.colorSpace,
    .imageExtent = {64, 64}, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
    .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
    .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
  VkSwapchainKHR swapchain;
  CHECK(vkCreateSwapchainKHR(device, &swapchainInfo, NULL, &swapchain));
  uint32_t imageCount = 0;
  vkGetSwapchainImagesKHR(device, swapchain, &imageCount, NULL);
  VkImage images[8];
  VkCommandBuffer toPresent[8];
  VkSemaphore rendered[8];
  if (imageCount > 8) imageCount = 8;
  vkGetSwapchainImagesKHR(device, swapchain, &imageCount, images);
  VkCommandBufferAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commandPool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBufferBeginInfo reusable = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  VkSemaphoreCreateInfo semInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  for (uint32_t i = 0; i < imageCount; i++) {
    CHECK(vkAllocateCommandBuffers(device, &allocInfo, &toPresent[i]));
    CHECK(vkBeginCommandBuffer(toPresent[i], &reusable));
    VkImageMemoryBarrier2 layout = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = images[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo layoutDep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                                  .pImageMemoryBarriers = &layout};
    vkCmdPipelineBarrier2(toPresent[i], &layoutDep);
    CHECK(vkEndCommandBuffer(toPresent[i]));
    CHECK(vkCreateSemaphore(device, &semInfo, NULL, &rendered[i]));
  }
  VkSemaphore acquired;
  CHECK(vkCreateSemaphore(device, &semInfo, NULL, &acquired));

  VkCommandBuffer work;
  CHECK(vkAllocateCommandBuffers(device, &allocInfo, &work));
  CHECK(vkBeginCommandBuffer(work, &reusable));
  VkAccelerationStructureBuildGeometryInfoKHR rebuild = triBuild;
  cmdBuild(work, 1, &rebuild, (const VkAccelerationStructureBuildRangeInfoKHR *[]){&triRange});
  cmdBuild(work, 1, &refit, refitRanges);
  asBarrier(work);
  cmdCopy(work, &compact);
  asBarrier(work);
  cmdCopy(work, &clone);
  asBarrier(work);
  cmdBuild(work, 1, &tlasBuilds[0], tlasRanges);
  asBarrier(work);
  VkAccelerationStructureBuildGeometryInfoKHR tlasRefit = tlasBuilds[0];
  tlasRefit.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
  tlasRefit.srcAccelerationStructure = tlas;
  cmdBuild(work, 1, &tlasRefit, tlasRanges);
  vkCmdPipelineBarrier2(work, &dep);
  vkCmdBindPipeline(work, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
  vkCmdBindDescriptorSets(work, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipelineLayout, 0, 1, &set, 0, NULL);
  cmdTraceRays(work, &raygenRegion, &missRegion, &hitRegion, &callableRegion, 5, 64, 4);
  VkMemoryBarrier2 traceToTrace = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                   .srcStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
                                   .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                                   .dstStageMask = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                   .dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR};
  VkDependencyInfo traceDep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &traceToTrace};
  vkCmdPipelineBarrier2(work, &traceDep);
  cmdTraceRays(work, &raygenRegion, &missRegion, &hitRegion, &callableRegion, 5, 64, 4);
  CHECK(vkEndCommandBuffer(work));

  const char *secondsText = getenv("KK_RT_STATS_SECONDS");
  const double seconds = secondsText ? atof(secondsText) : 3.0;
  struct timespec start, now;
  clock_gettime(CLOCK_MONOTONIC, &start);
  unsigned iterations = 0;
  do {
    uint32_t index;
    CHECK(vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index));
    VkCommandBuffer submitted[] = {work, toPresent[index]};
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired,
                           .pWaitDstStageMask = &waitStage, .commandBufferCount = 2, .pCommandBuffers = submitted,
                           .signalSemaphoreCount = 1, .pSignalSemaphores = &rendered[index]};
    CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                                .pWaitSemaphores = &rendered[index], .swapchainCount = 1, .pSwapchains = &swapchain,
                                .pImageIndices = &index};
    CHECK(vkQueuePresentKHR(queue, &present));
    CHECK(vkQueueWaitIdle(queue));
    iterations++;
    clock_gettime(CLOCK_MONOTONIC, &now);
  } while ((now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9 < seconds);
  printf("stats loop: %u iterations; expected totals: frames %u | BLAS build %u (%u prims) update %u (%u prims) | "
         "TLAS build %u (%u inst) update %u (%u inst) | AS copy %u compact %u | trace %u rays %u | pipelines 1\n",
         iterations, iterations, iterations + 2, 2 * iterations + 4, iterations + 1, 2 * iterations + 2,
         iterations + 2, 3 * iterations + 6, iterations, 3 * iterations, iterations + 1, iterations + 1,
         2 * iterations + 1, 2 * iterations * 1280 + 5);

  vkFreeCommandBuffers(device, commandPool, 1, &work);
  vkFreeCommandBuffers(device, commandPool, imageCount, toPresent);
  for (uint32_t i = 0; i < imageCount; i++)
    vkDestroySemaphore(device, rendered[i], NULL);
  vkDestroySemaphore(device, acquired, NULL);
  vkDestroySwapchainKHR(device, swapchain, NULL);
  vkDestroySurfaceKHR(instance, surface, NULL);

  destroyBuffer(&sbt);
  for (int i = 0; i < 7; i++)
    vkDestroyShaderModule(device, modules[i], NULL);
  vkDestroyPipeline(device, pipeline, NULL);
  vkDestroyPipelineLayout(device, pipelineLayout, NULL);
  destroyBuffer(&results);
  vkDestroyDescriptorPool(device, descriptorPool, NULL);
  vkDestroyDescriptorSetLayout(device, setLayout, NULL);

  // Free everything.
  VkAccelerationStructureKHR all[] = {triBlas, aabbBlas, compactBlas, cloneBlas, tlas, ptrTlas};
  for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
    destroyAs(device, all[i], NULL);
  vkDestroyQueryPool(device, queryPool, NULL);
  Buffer *buffers[] = {&vertices, &indices, &transform, &aabbs, &blasStorage, &scratch, &compactStorage,
                       &instances, &pointers, &tlasStorage};
  for (unsigned i = 0; i < sizeof(buffers) / sizeof(buffers[0]); i++)
    destroyBuffer(buffers[i]);
  vkDestroyCommandPool(device, commandPool, NULL);
  vkDestroyDevice(device, NULL);

  failures += messageCount;
  printf("%s: %d validation messages, %d failures\n", failures ? "FAIL" : "PASS", messageCount, failures);
  return failures ? 1 : 0;
}
