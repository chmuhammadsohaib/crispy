// SPDX-License-Identifier: MIT
// rtLibTest: rtTest with the groups in two pipeline libraries, linked into an otherwise empty pipeline.
// Handles from the libraries must equal the linked pipeline's, and the trace must give rtTest's results.
// Based on rtTest: Raygen, miss, closest-hit,
// any-hit (triangles), intersection (procedural), callable, and a secondary ray from closest-hit.
// Shaders are in rt/. Run from this directory.
// Based on asTest.c:
// Builds triangle and AABB BLASes (placed and non-placed), TLASes from plain instances and
// from an array of pointers (with an inactive instance), compacts, clones a compacted BLAS
// into a compact-sized destination, refits, writes an AS descriptor, and frees everything.
// Run with the Vulkan validation layer and MTL_DEBUG_LAYER=1; any message counts as a failure.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s:%d %s -> %d\n", __FILE__, __LINE__, #x, r_); exit(1); } } while (0)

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
  const char *instanceExts[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
  VkDebugUtilsMessengerCreateInfoEXT messenger = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
    .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
    .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                   VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
    .pfnUserCallback = onMessage};
  VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &messenger, .pApplicationInfo = &app,
                                       .enabledLayerCount = getenv("NO_VALIDATION") ? 0 : 1, .ppEnabledLayerNames = layers,
                                       .enabledExtensionCount = 1, .ppEnabledExtensionNames = instanceExts};
  VkInstance instance;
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

  VkPhysicalDevicePipelineLibraryGroupHandlesFeaturesEXT groupHandles = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_LIBRARY_GROUP_HANDLES_FEATURES_EXT, .pipelineLibraryGroupHandles = VK_TRUE};
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeatures = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR, &groupHandles, .rayTracingPipeline = VK_TRUE};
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
                              VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
                              VK_EXT_PIPELINE_LIBRARY_GROUP_HANDLES_EXTENSION_NAME};
  VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features12,
                                         .features.shaderInt64 = VK_TRUE};
  float priority = 1.0f;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features2, .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &queueInfo, .enabledExtensionCount = 6,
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
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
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
  // Library 1: raygen, miss, callable (groups 0, 1, 5 above). Library 2: the hit groups (2, 3, 4).
  VkRayTracingPipelineInterfaceCreateInfoKHR iface = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_INTERFACE_CREATE_INFO_KHR,
    .maxPipelineRayPayloadSize = 48, .maxPipelineRayHitAttributeSize = 8};
  VkRayTracingShaderGroupCreateInfoKHR lib1Groups[3] = {groups[0], groups[1], groups[5]};
  VkRayTracingShaderGroupCreateInfoKHR lib2Groups[3] = {groups[2], groups[3], groups[4]};
  VkRayTracingPipelineCreateInfoKHR libInfo = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
    .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR, .stageCount = 7, .pStages = stages, .groupCount = 3,
    .pGroups = lib1Groups, .maxPipelineRayRecursionDepth = 2, .pLibraryInterface = &iface, .layout = pipelineLayout};
  VkPipeline libs[2];
  CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &libInfo, NULL, &libs[0]));
  libInfo.pGroups = lib2Groups;
  CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &libInfo, NULL, &libs[1]));
  VkPipelineLibraryCreateInfoKHR libraries = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
                                              .libraryCount = 2, .pLibraries = libs};
  VkRayTracingPipelineCreateInfoKHR rtInfo = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
    .maxPipelineRayRecursionDepth = 2, .pLibraryInfo = &libraries, .pLibraryInterface = &iface,
    .layout = pipelineLayout};
  VkPipeline pipeline;
  CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &rtInfo, NULL, &pipeline));

  // Linked pipeline groups: library 1's (0..2), then library 2's (3..5).
  uint8_t libHandles[6 * 32], handles[6 * 32];
  CHECK(getGroupHandles(device, libs[0], 0, 3, 3 * 32, libHandles));
  CHECK(getGroupHandles(device, libs[1], 0, 3, 3 * 32, libHandles + 3 * 32));
  CHECK(getGroupHandles(device, pipeline, 0, 6, sizeof(handles), handles));
  if (memcmp(libHandles, handles, sizeof(handles)) != 0) {
    printf("FAIL: library handles differ from the linked pipeline's\n");
    failures++;
  } else {
    printf("handles: library and linked pipeline match\n");
  }

  // Repeated any-hit shaders: ten triangle hit groups whose any-hit stages are A A A B A C A D B A (four shaders that
  // differ in one constant), in two libraries, linked with library 1. Groups of the same shader must have one handle,
  // groups of different shaders different handles, and the linked pipeline the libraries' handles. (A driver that
  // hands the same compiled function to its backend once per stage got other functions' handles back.)
  {
    const char *dupFiles[3] = {"rt/ahitB.spv", "rt/ahitC.spv", "rt/ahitD.spv"};
    VkShaderModule dupModules[4] = {modules[3]};
    for (int i = 0; i < 3; i++) {
      FILE *f = fopen(dupFiles[i], "rb");
      if (!f) { printf("FAIL: %s missing\n", dupFiles[i]); return 1; }
      static uint32_t spv[65536];
      size_t size = fread(spv, 1, sizeof(spv), f);
      fclose(f);
      VkShaderModuleCreateInfo moduleInfo = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = spv};
      CHECK(vkCreateShaderModule(device, &moduleInfo, NULL, &dupModules[i + 1]));
    }
    static const int which[10] = {0, 0, 0, 1, 0, 2, 0, 3, 1, 0};
    VkPipelineShaderStageCreateInfo dupStages[11];
    VkRayTracingShaderGroupCreateInfoKHR dupGroups[10];
    dupStages[0] = stages[2];
    for (int i = 0; i < 10; i++) {
      dupStages[1 + i] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_ANY_HIT_BIT_KHR, .module = dupModules[which[i]], .pName = "main"};
      dupGroups[i] = (VkRayTracingShaderGroupCreateInfoKHR){VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
        .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR, .generalShader = unused,
        .closestHitShader = 0, .anyHitShader = 1 + i, .intersectionShader = unused};
    }
    VkRayTracingPipelineCreateInfoKHR dupLibInfo = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
      .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR, .stageCount = 11, .pStages = dupStages, .groupCount = 4,
      .pGroups = dupGroups, .maxPipelineRayRecursionDepth = 2, .pLibraryInterface = &iface, .layout = pipelineLayout};
    VkPipeline dupLibs[3] = {libs[0]};
    CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &dupLibInfo, NULL, &dupLibs[1]));
    dupLibInfo.groupCount = 6;
    dupLibInfo.pGroups = dupGroups + 4;
    CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &dupLibInfo, NULL, &dupLibs[2]));
    VkPipelineLibraryCreateInfoKHR dupLibraries = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
                                                   .libraryCount = 3, .pLibraries = dupLibs};
    VkRayTracingPipelineCreateInfoKHR dupInfo = {VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
      .maxPipelineRayRecursionDepth = 2, .pLibraryInfo = &dupLibraries, .pLibraryInterface = &iface,
      .layout = pipelineLayout};
    VkPipeline dupPipeline;
    CHECK(createRtPipelines(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &dupInfo, NULL, &dupPipeline));
    uint8_t dupLibHandles[10 * 32], dupHandles[13 * 32];
    CHECK(getGroupHandles(device, dupLibs[1], 0, 4, 4 * 32, dupLibHandles));
    CHECK(getGroupHandles(device, dupLibs[2], 0, 6, 6 * 32, dupLibHandles + 4 * 32));
    CHECK(getGroupHandles(device, dupPipeline, 0, 13, sizeof(dupHandles), dupHandles));
    int dupBad = 0;
    if (memcmp(dupLibHandles, dupHandles + 3 * 32, sizeof(dupLibHandles)) != 0) {
      printf("FAIL: repeated any-hit: library handles differ from the linked pipeline's\n");
      dupBad++;
    }
    for (int i = 0; i < 10; i++) {
      for (int j = i + 1; j < 10; j++) {
        const int same = memcmp(dupHandles + (3 + i) * 32, dupHandles + (3 + j) * 32, 32) == 0;
        if (same != (which[i] == which[j])) {
          printf("FAIL: repeated any-hit: groups %d (shader %c) and %d (shader %c) have %s handle\n", i,
                 'A' + which[i], j, 'A' + which[j], same ? "the same" : "a different");
          dupBad++;
        }
      }
    }
    if (!dupBad)
      printf("handles: repeated any-hit shaders: 10 groups, 4 distinct handles, libraries and pipeline match\n");
    failures += dupBad;
    vkDestroyPipeline(device, dupPipeline, NULL);
    vkDestroyPipeline(device, dupLibs[1], NULL);
    vkDestroyPipeline(device, dupLibs[2], NULL);
    for (int i = 1; i < 4; i++)
      vkDestroyShaderModule(device, dupModules[i], NULL);
  }

  // SBT from the library handles: raygen 0, miss 1, hit records: chit+any-hit (4), procedural (5), callable 2.
  Buffer sbt = createBuffer(4096, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR);
  memset(sbt.map, 0, 4096);
  memcpy((uint8_t *)sbt.map + 0, libHandles + 0 * 32, 32);
  memcpy((uint8_t *)sbt.map + 64, libHandles + 1 * 32, 32);
  memcpy((uint8_t *)sbt.map + 128, libHandles + 4 * 32, 32);
  memcpy((uint8_t *)sbt.map + 192, libHandles + 5 * 32, 32);
  memcpy((uint8_t *)sbt.map + 256, libHandles + 2 * 32, 32);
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

  destroyBuffer(&sbt);
  for (int i = 0; i < 7; i++)
    vkDestroyShaderModule(device, modules[i], NULL);
  vkDestroyPipeline(device, pipeline, NULL);
  vkDestroyPipeline(device, libs[0], NULL);
  vkDestroyPipeline(device, libs[1], NULL);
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
