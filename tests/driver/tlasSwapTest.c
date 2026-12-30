// SPDX-License-Identifier: MIT
// tlasSwapTest [nan]: a top-level update (Metal refit, or a build with KK_TLAS_UPDATE_REBUILD=1) that points an
// instance at another BLAS, with an inactive instance (null reference; NaN transform with "nan") and a masked-out
// one. Checks the rays see the new BLAS after the update. Run with the Vulkan validation layer.
//   shader: glslangValidator --target-env vulkan1.3 -V tlasSwapTest.comp -o tlasSwapTest.spv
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
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "tlasSwapTest", .apiVersion = VK_API_VERSION_1_3};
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


// Traces two rays (x = 0 and x = 10, both +z) through a TLAS of 3 instances: [0] the BLAS at x = 0, [1] inactive
// (null reference, and a NaN transform with "nan"), [2] the BLAS at x = 0 again but masked out (mask 0).
// Then an in-place update (mode UPDATE, ALLOW_UPDATE TLAS, scratch of exactly updateScratchSize at the end of
// its buffer) points instance 0 at the BLAS at x = 10, and the rays are traced again.
static void trace(VkPipeline pipeline, VkPipelineLayout layout, VkDescriptorSet set, uint32_t slot) {
  VkCommandBuffer cmd = beginCommands();
  VkMemoryBarrier2 toTrace = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                              .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                              .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &toTrace};
  vkCmdPipelineBarrier2(cmd, &dep);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(slot), &slot);
  vkCmdDispatch(cmd, 1, 1, 1);
  submitAndWait(cmd);
}

int main(int argc, char **argv) {
  const int nan = argc > 1 && !strcmp(argv[1], "nan");
  setupDevice();
  const VkBufferUsageFlags inputUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  const VkBufferUsageFlags storageUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
  const VkBufferUsageFlags scratchUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

  // Two single-triangle BLASes: around x = 0 and around x = 10, at z = 0.
  Buffer vertices = createBuffer(4096, inputUsage);
  float vertexData[] = {-1, -1, 0, 1, -1, 0, 0, 1, 0, 9, -1, 0, 11, -1, 0, 10, 1, 0};
  memcpy(vertices.map, vertexData, sizeof(vertexData));
  VkAccelerationStructureGeometryKHR geometry[2];
  for (int b = 0; b < 2; b++)
    geometry[b] = (VkAccelerationStructureGeometryKHR){VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
      .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR, .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
      .geometry.triangles = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                             .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
                             .vertexData.deviceAddress = vertices.address + b * 36, .vertexStride = 12,
                             .maxVertex = 2, .indexType = VK_INDEX_TYPE_NONE_KHR}};
  VkAccelerationStructureBuildGeometryInfoKHR blasBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1};
  VkAccelerationStructureBuildSizesInfoKHR blasSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  uint32_t one = 1;
  blasBuild.pGeometries = &geometry[0];
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blasBuild, &one, &blasSizes);
  Buffer blasStorage = createBuffer(1 << 20, storageUsage);
  Buffer scratch = createBuffer(1 << 20, scratchUsage);
  VkAccelerationStructureKHR blas[2];
  VkAccelerationStructureBuildGeometryInfoKHR blasBuilds[2];
  VkAccelerationStructureBuildRangeInfoKHR blasRange = {.primitiveCount = 1};
  const VkAccelerationStructureBuildRangeInfoKHR *blasRanges[] = {&blasRange, &blasRange};
  for (int b = 0; b < 2; b++) {
    blas[b] = createAsIn(&blasStorage, b * 65536, blasSizes.accelerationStructureSize,
                         VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
    blasBuilds[b] = blasBuild;
    blasBuilds[b].pGeometries = &geometry[b];
    blasBuilds[b].dstAccelerationStructure = blas[b];
    blasBuilds[b].scratchData.deviceAddress = scratch.address + b * 65536;
  }
  VkCommandBuffer cmd = beginCommands();
  cmdBuild(cmd, 2, blasBuilds, blasRanges);
  asBarrier(cmd);
  submitAndWait(cmd);

  VkTransformMatrixKHR identity = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
  VkTransformMatrixKHR inactiveTransform = identity;
  if (nan)
    for (int r = 0; r < 3; r++)
      for (int c = 0; c < 4; c++)
        inactiveTransform.matrix[r][c] = __builtin_nanf("");
  VkAccelerationStructureInstanceKHR instanceData[3] = {
    {.transform = identity, .instanceCustomIndex = 1, .mask = 0xff, .accelerationStructureReference = asAddress(blas[0])},
    {.transform = inactiveTransform, .instanceCustomIndex = 2, .mask = 0xff, .accelerationStructureReference = 0},
    {.transform = identity, .instanceCustomIndex = 3, .mask = 0x00, .accelerationStructureReference = asAddress(blas[0])},
  };
  Buffer instances = createBuffer(4096, inputUsage);
  memcpy(instances.map, instanceData, sizeof(instanceData));

  VkAccelerationStructureGeometryKHR instGeometry = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
    .geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                           .data.deviceAddress = instances.address}};
  VkAccelerationStructureBuildGeometryInfoKHR tlasBuild = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &instGeometry};
  VkAccelerationStructureBuildSizesInfoKHR tlasSizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  uint32_t instanceCount = 3;
  getBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlasBuild, &instanceCount, &tlasSizes);
  printf("TLAS: size %llu build scratch %llu update scratch %llu\n", (unsigned long long)tlasSizes.accelerationStructureSize,
         (unsigned long long)tlasSizes.buildScratchSize, (unsigned long long)tlasSizes.updateScratchSize);
  Buffer tlasStorage = createBuffer(1 << 20, storageUsage);
  VkAccelerationStructureKHR tlas = createAsIn(&tlasStorage, 0, tlasSizes.accelerationStructureSize,
                                               VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
  // The update's scratch ends where its buffer ends, so writing past updateScratchSize would be out of bounds
  Buffer updateScratch = createBuffer((tlasSizes.updateScratchSize + 255) & ~255ull, scratchUsage);
  VkMemoryRequirements updateReq;
  vkGetBufferMemoryRequirements(device, updateScratch.buffer, &updateReq);

  VkAccelerationStructureBuildRangeInfoKHR tlasRange = {.primitiveCount = 3};
  const VkAccelerationStructureBuildRangeInfoKHR *tlasRanges[] = {&tlasRange};
  cmd = beginCommands();
  tlasBuild.dstAccelerationStructure = tlas;
  tlasBuild.scratchData.deviceAddress = scratch.address;
  cmdBuild(cmd, 1, &tlasBuild, tlasRanges);
  asBarrier(cmd);
  submitAndWait(cmd);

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

  FILE *spvFile = fopen("tlasSwapTest.spv", "rb");
  if (!spvFile) { printf("FAIL: tlasSwapTest.spv missing\n"); return 1; }
  static uint32_t spv[16384];
  size_t spvSize = fread(spv, 1, sizeof(spv), spvFile);
  fclose(spvFile);
  VkShaderModuleCreateInfo moduleInfo = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(device, &moduleInfo, NULL, &module));
  VkPushConstantRange pushRange = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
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

  trace(pipeline, pipelineLayout, set, 0);

  // Update in place: instance 0 now references the BLAS at x = 10, instance 2 moves there too (still masked out)
  ((VkAccelerationStructureInstanceKHR *)instances.map)[0].accelerationStructureReference = asAddress(blas[1]);
  ((VkAccelerationStructureInstanceKHR *)instances.map)[2].accelerationStructureReference = asAddress(blas[1]);
  cmd = beginCommands();
  VkAccelerationStructureBuildGeometryInfoKHR tlasUpdate = tlasBuild;
  tlasUpdate.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
  tlasUpdate.srcAccelerationStructure = tlas;
  tlasUpdate.dstAccelerationStructure = tlas;
  tlasUpdate.scratchData.deviceAddress = updateScratch.address;
  cmdBuild(cmd, 1, &tlasUpdate, tlasRanges);
  asBarrier(cmd);
  submitAndWait(cmd);
  trace(pipeline, pipelineLayout, set, 1);

  // Expected: {hit, t, custom index, instance id} for x = 0 and x = 10, before and after the update
  const float expected[4][4] = {
    {1, 5.0f, 1, 0}, {0, -1, -1, -1},
    {0, -1, -1, -1}, {1, 5.0f, 1, 0},
  };
  const float (*out)[4] = results.map;
  int failures = 0;
  for (int i = 0; i < 4; i++) {
    int ok = 1;
    for (int j = 0; j < 4; j++)
      if (out[i][j] < expected[i][j] - 1e-3f || out[i][j] > expected[i][j] + 1e-3f)
        ok = 0;
    printf("%s, ray at x = %d: hit %.0f t %.3f custom %.0f instance %.0f %s\n", i < 2 ? "built" : "updated",
           (i & 1) ? 10 : 0, out[i][0], out[i][1], out[i][2], out[i][3], ok ? "ok" : "WRONG");
    failures += !ok;
  }

  vkDestroyPipeline(device, pipeline, NULL);
  vkDestroyPipelineLayout(device, pipelineLayout, NULL);
  vkDestroyShaderModule(device, module, NULL);
  vkDestroyDescriptorPool(device, descriptorPool, NULL);
  vkDestroyDescriptorSetLayout(device, setLayout, NULL);
  destroyAs(device, tlas, NULL);
  destroyAs(device, blas[0], NULL);
  destroyAs(device, blas[1], NULL);
  Buffer *buffers[] = {&vertices, &blasStorage, &scratch, &instances, &tlasStorage, &updateScratch, &results};
  for (unsigned i = 0; i < sizeof(buffers) / sizeof(buffers[0]); i++)
    destroyBuffer(buffers[i]);
  vkDestroyCommandPool(device, commandPool, NULL);
  vkDestroyDevice(device, NULL);

  failures += messageCount;
  printf("%s: %d validation messages, %d failures\n", failures ? "FAIL" : "PASS", messageCount, failures);
  return failures ? 1 : 0;
}
