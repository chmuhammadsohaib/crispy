// SPDX-License-Identifier: MIT
// rqTest: checks Crispier ray queries, on the asTest scene.
// Traces five rays with rayQueryEXT in a compute shader (rqTest.comp) and checks the hits.
// Based on asTest.c:
// Builds triangle and AABB BLASes (placed and non-placed), TLASes from plain instances and
// from an array of pointers (with an inactive instance), compacts, clones a compacted BLAS
// into a compact-sized destination, refits, writes an AS descriptor, and frees everything.
// Run with the Vulkan validation layer and MTL_DEBUG_LAYER=1; any message counts as a failure.
// RQ_GENERIC=1: every structure is created the way vkd3d-proton creates them: type GENERIC, at an offset Metal can't
// place a structure at (256 past a 16 KiB multiple), declaring the rest of its buffer as its size. The driver then sizes
// each structure's pool memory by what is built or copied into it. This mode also builds a larger BLAS into a structure
// that already holds a small one (D3D12 apps reuse addresses), rebuilds the TLAS and traces again.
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

static int generic, overlapCount;
static VKAPI_ATTR VkBool32 VKAPI_CALL onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                VkDebugUtilsMessageTypeFlagsEXT type,
                                                const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
  if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    // RQ_GENERIC declares overlapping rest-of-buffer ranges on purpose (what vkd3d-proton does); only those are excused
    if (generic && strstr(data->pMessage, "overlap")) {
      overlapCount++;
      return VK_FALSE;
    }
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

// A structure in a 1 MiB storage buffer; RQ_GENERIC: unplaceable offset, the rest of the buffer, type GENERIC
static VkAccelerationStructureKHR makeAs(Buffer *storage, VkDeviceSize offset, VkDeviceSize size,
                                         VkAccelerationStructureTypeKHR type) {
  if (!generic)
    return createAsIn(storage, offset, size, type);
  if (offset % 16384 == 0)
    offset += 256;
  return createAsIn(storage, offset, (1 << 20) - offset, VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR);
}

// Expected per ray: committed type, t, custom index, primitive, barycentrics, instance id.
// Front face is printed, not checked: rays 0 and 3 see the two triangles from opposite sides.
static int checkRays(const void *map) {
  const float expected[5][7] = {
    {1, 5.0f, 7, 0, 0.25f, 0.5f, 0},     // triangle A from below, AABB instance masked out
    {0, -1, -1, -1, -1, -1, -1},         // miss
    {2, 4.5f, 8, 1, -1, -1, 1},          // refit box 1, generated hit
    {1, 4.0f, 7, 1, 0.25f, 0.5f, 0},     // triangle B from above
    {1, 5.0f, 7, 0, 0.25f, 0.5f, 0},     // ray 0 through the TLAS device address
  };
  const float (*out)[4] = map;
  int wrong = 0;
  for (int i = 0; i < 5; i++) {
    const float got[7] = {out[i * 2][0], out[i * 2][1], out[i * 2][2], out[i * 2][3],
                          out[i * 2 + 1][0], out[i * 2 + 1][1], out[i * 2 + 1][3]};
    int ok = 1;
    for (int j = 0; j < 7; j++)
      if (got[j] < expected[i][j] - 1e-3f || got[j] > expected[i][j] + 1e-3f)
        ok = 0;
    printf("ray %d: type %.0f t %.3f custom %.0f prim %.0f bary (%.3f, %.3f) frontFace %.0f instance %.0f %s\n", i,
           got[0], got[1], got[2], got[3], got[4], got[5], out[i * 2 + 1][2], got[6], ok ? "ok" : "WRONG");
    wrong += !ok;
  }
  return wrong;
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

  VkPhysicalDeviceRayQueryFeaturesKHR rqFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
                                                    .rayQuery = VK_TRUE};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rqFeatures, .accelerationStructure = VK_TRUE};
  VkPhysicalDeviceVulkan13Features features13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &asFeatures,
                                                 .synchronization2 = VK_TRUE};
  VkPhysicalDeviceVulkan12Features features12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13,
                                                 .bufferDeviceAddress = VK_TRUE};
  const char *deviceExts[] = {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                              VK_KHR_RAY_QUERY_EXTENSION_NAME};
  VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features12,
                                         .features.shaderInt64 = VK_TRUE};
  float priority = 1.0f;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features2, .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &queueInfo, .enabledExtensionCount = 3,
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
}

int main(void) {
  generic = getenv("RQ_GENERIC") != NULL;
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
  VkAccelerationStructureKHR triBlas = makeAs(&blasStorage, 0, triSizes.accelerationStructureSize,
                                                  VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
  VkAccelerationStructureKHR aabbBlas = makeAs(&blasStorage, 65536 + 256, aabbSizes.accelerationStructureSize,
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
  VkAccelerationStructureKHR compactBlas = makeAs(&compactStorage, 0, compactedSize,
                                                      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
  VkAccelerationStructureKHR cloneBlas = makeAs(&compactStorage, 32768 + 256, compactedSize,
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
  VkAccelerationStructureKHR tlas = makeAs(&tlasStorage, 0, tlasSizes.accelerationStructureSize,
                                               VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
  VkAccelerationStructureKHR ptrTlas = makeAs(&tlasStorage, 256 * 1024 + 512, tlasSizes.accelerationStructureSize,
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

  // Trace: TLAS from a descriptor (rays 0-3) and from its device address (ray 4).
  Buffer results = createBuffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  memset(results.map, 0, 4096);
  VkDescriptorSetLayoutBinding bindings[] = {
    {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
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

  FILE *spvFile = fopen("rqTest.spv", "rb");
  if (!spvFile) { printf("FAIL: rqTest.spv missing\n"); return 1; }
  static uint32_t spv[16384];
  size_t spvSize = fread(spv, 1, sizeof(spv), spvFile);
  fclose(spvFile);
  VkShaderModuleCreateInfo moduleInfo = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(device, &moduleInfo, NULL, &module));
  VkPushConstantRange pushRange = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VkDeviceAddress)};
  VkPipelineLayoutCreateInfo pipelineLayoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                                   .pSetLayouts = &setLayout, .pushConstantRangeCount = 1,
                                                   .pPushConstantRanges = &pushRange};
  VkPipelineLayout pipelineLayout;
  CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, NULL, &pipelineLayout));
  VkComputePipelineCreateInfo pipelineInfo = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
              .module = module, .pName = "main"},
    .layout = pipelineLayout};
  VkPipeline pipeline;
  CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &pipeline));

  cmd = beginCommands();
  VkMemoryBarrier2 toTrace = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                              .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                              .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &toTrace};
  vkCmdPipelineBarrier2(cmd, &dep);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, NULL);
  VkDeviceAddress tlasAddress = asAddress(tlas);
  vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tlasAddress), &tlasAddress);
  vkCmdDispatch(cmd, 1, 1, 1);
  submitAndWait(cmd);

  failures += checkRays(results.map);

  // RQ_GENERIC: a larger BLAS built into the structure that holds the small clone (4096 triangles; the first two are
  // the original ones, the rest far away), a new TLAS build, and the same rays again.
  Buffer bigVertices = {0}, bigScratch = {0};
  if (generic) {
    enum { bigCount = 4096 };
    bigVertices = createBuffer(bigCount * 36, inputUsage);
    float *v = bigVertices.map;
    memcpy(v, vertexData, sizeof(vertexData));
    for (int t = 2; t < bigCount; t++) {
      const float x = 1000.0f + 3.0f * t;
      const float tri[9] = {x, 0, 0, x + 1, 0, 0, x, 1, 0};
      memcpy(v + t * 9, tri, sizeof(tri));
    }
    VkAccelerationStructureGeometryKHR bigGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
      .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
      .geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                             .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = bigVertices.address,
                             .vertexStride = 12, .maxVertex = bigCount * 3 - 1, .indexType = VK_INDEX_TYPE_NONE_KHR}};
    VkAccelerationStructureBuildGeometryInfoKHR bigBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
      .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &bigGeometry};
    VkAccelerationStructureBuildSizesInfoKHR bigSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    uint32_t bigPrims = bigCount;
    getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bigBuild, &bigPrims, &bigSizes);
    printf("big BLAS: size %llu scratch %llu (the structure held %llu)\n", (unsigned long long)bigSizes.accelerationStructureSize,
           (unsigned long long)bigSizes.buildScratchSize, (unsigned long long)compactedSize);
    if (bigSizes.accelerationStructureSize <= triSizes.accelerationStructureSize) {
      printf("FAIL: the big BLAS is no larger than the small one, nothing grows\n");
      failures++;
    }
    bigScratch = createBuffer(bigSizes.buildScratchSize + 65536, scratchUsage);
    cmd = beginCommands();
    bigBuild.dstAccelerationStructure = cloneBlas;
    bigBuild.scratchData.deviceAddress = bigScratch.address;
    VkAccelerationStructureBuildRangeInfoKHR bigRange = {.primitiveCount = bigCount};
    const VkAccelerationStructureBuildRangeInfoKHR *bigRanges[] = {&bigRange};
    cmdBuild(cmd, 1, &bigBuild, bigRanges);
    asBarrier(cmd);
    cmdBuild(cmd, 1, &tlasBuilds[0], tlasRanges);
    asBarrier(cmd);
    vkCmdPipelineBarrier2(cmd, &dep);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tlasAddress), &tlasAddress);
    memset(results.map, 0, 4096);
    vkCmdDispatch(cmd, 1, 1, 1);
    submitAndWait(cmd);
    printf("after the larger build:\n");
    failures += checkRays(results.map);
    destroyBuffer(&bigVertices);
    destroyBuffer(&bigScratch);
  }

  vkDestroyPipeline(device, pipeline, NULL);
  vkDestroyPipelineLayout(device, pipelineLayout, NULL);
  vkDestroyShaderModule(device, module, NULL);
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
  if (generic)
    printf("%d overlap messages excused (declared rest-of-buffer ranges)\n", overlapCount);
  printf("%s: %d validation messages, %d failures\n", failures ? "FAIL" : "PASS", messageCount, failures);
  return failures ? 1 : 0;
}
