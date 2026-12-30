// SPDX-License-Identifier: MIT
// sparseTest: Crispier sparse buffers and images . Based on asTest.c:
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
static VkQueue queue, bindQueue; // bindQueue: a second queue, for tests that bind on another queue
static VkCommandPool commandPool;
static uint32_t memoryType = UINT32_MAX;
static int messageCount;
static VkBool32 residencyQueries;
static VkBool32 nullDescriptors; // set before setupDevice: enable robustness2 null descriptors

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

  VkPhysicalDeviceVulkan13Features features13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                                 .synchronization2 = VK_TRUE};
  VkPhysicalDeviceVulkan12Features features12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13,
                                                 .bufferDeviceAddress = VK_TRUE};
  VkPhysicalDeviceFeatures supported;
  vkGetPhysicalDeviceFeatures(physicalDevice, &supported);
  residencyQueries = supported.shaderResourceResidency;
  VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features12,
    .features = {.sparseBinding = VK_TRUE, .sparseResidencyBuffer = VK_TRUE, .sparseResidencyImage2D = VK_TRUE, .shaderResourceMinLod = VK_TRUE,
                 .shaderResourceResidency = residencyQueries}};
  printf("shaderResourceResidency %u, residencyNonResidentStrict %u, standard 2D shapes %u\n", residencyQueries,
         props.sparseProperties.residencyNonResidentStrict, props.sparseProperties.residencyStandard2DBlockShape);
  float priority = 1.0f;
  float priorities[2] = {1.0f, 1.0f};
  (void)priority;
  // A second queue when the family has one (KK_QUEUE_COUNT), for tests that bind on another queue
  uint32_t familyCount = 1;
  VkQueueFamilyProperties family;
  vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &familyCount, &family);
  const uint32_t queueCount = family.queueCount > 1 ? 2 : 1;
  VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = queueCount,
                                       .pQueuePriorities = priorities};
  VkPhysicalDeviceRobustness2FeaturesEXT robustness2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
                                                       .nullDescriptor = VK_TRUE};
  const char *robustnessExt[] = {"VK_EXT_robustness2"};
  if (nullDescriptors) {
    robustness2.pNext = features2.pNext;
    features2.pNext = &robustness2;
  }
  VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features2, .queueCreateInfoCount = 1,
                                   .pQueueCreateInfos = &queueInfo, .enabledExtensionCount = nullDescriptors ? 1 : 0,
                                   .ppEnabledExtensionNames = robustnessExt};
  CHECK(vkCreateDevice(physicalDevice, &deviceInfo, NULL, &device));
  vkGetDeviceQueue(device, 0, 0, &queue);
  if (queueCount > 1) vkGetDeviceQueue(device, 0, 1, &bindQueue);
  else bindQueue = queue;
  VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  CHECK(vkCreateCommandPool(device, &poolInfo, NULL, &commandPool));

}


static uint32_t sparseMemoryType(uint32_t bits) {
  VkPhysicalDeviceMemoryProperties props;
  vkGetPhysicalDeviceMemoryProperties(physicalDevice, &props);
  // SPARSE_MEM_TYPE=n: bind memory of type n if the resource allows it (vkd3d-proton binds D3D12 heap memory picked
  // from a regular buffer's types); "last" picks the highest allowed type
  const char *forced = getenv("SPARSE_MEM_TYPE");
  if (forced) {
    if (!strcmp(forced, "last")) {
      for (uint32_t i = props.memoryTypeCount; i-- > 0;)
        if (bits & (1u << i)) return i;
    } else if (bits & (1u << atoi(forced))) {
      return (uint32_t)atoi(forced);
    }
    printf("SPARSE_MEM_TYPE=%s not allowed by memoryTypeBits 0x%x\n", forced, bits);
    exit(1);
  }
  for (uint32_t i = 0; i < props.memoryTypeCount; i++)
    if (bits & (1u << i)) return i;
  return UINT32_MAX;
}

static VkDeviceMemory allocate(VkDeviceSize size, uint32_t type) {
  VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = size, .memoryTypeIndex = type};
  VkDeviceMemory mem;
  CHECK(vkAllocateMemory(device, &alloc, NULL, &mem));
  return mem;
}

static void bindSparse(const VkBindSparseInfo *info) {
  VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence;
  CHECK(vkCreateFence(device, &fenceInfo, NULL, &fence));
  CHECK(vkQueueBindSparse(queue, 1, info, fence));
  CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
  vkDestroyFence(device, fence, NULL);
}

static void transferBarrier(VkCommandBuffer cmd) {
  VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                              .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                              .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                              .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
  vkCmdPipelineBarrier2(cmd, &dep);
}

static int residencyPass(VkImage image, VkExtent3D gran, uint32_t tailLevel, uint32_t tailSize, const uint32_t *up,
                         VkDeviceSize tileBytes) {
  static uint32_t spv[16384];
  FILE *f = fopen("sparseResidency.spv", "rb");
  if (!f) { printf("FAIL: sparseResidency.spv missing (run from the tests directory)\n"); return 1; }
  size_t spvSize = fread(spv, 1, sizeof(spv), f);
  fclose(f);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(device, &smci, NULL, &module));
  VkDescriptorSetLayoutBinding bindings[4] = {
    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4,
                                           .pBindings = bindings};
  VkDescriptorSetLayout setLayout;
  CHECK(vkCreateDescriptorSetLayout(device, &dslci, NULL, &setLayout));
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &setLayout};
  VkPipelineLayout pipelineLayout;
  CHECK(vkCreatePipelineLayout(device, &plci, NULL, &pipelineLayout));
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
              .module = module, .pName = "main"},
    .layout = pipelineLayout};
  VkPipeline pipeline;
  CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline));

  VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
  VkImageView sampledView, storageView;
  CHECK(vkCreateImageView(device, &vci, NULL, &sampledView));
  vci.subresourceRange.levelCount = 1;
  CHECK(vkCreateImageView(device, &vci, NULL, &storageView));
  VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
    .minFilter = VK_FILTER_NEAREST, .mipmapMode = getenv("LINEAR_MIP") ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST, .maxLod = VK_LOD_CLAMP_NONE};
  VkSampler sampler;
  CHECK(vkCreateSampler(device, &sci, NULL, &sampler));

  enum { PROBES = 3 };
  Buffer out = createBuffer(PROBES * 4 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  Buffer probes = createBuffer(PROBES * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  memset(out.map, 0xff, PROBES * 4 * 16);
  int32_t *pr = probes.map;
  const int32_t px = 5, py = 7;
  const int32_t probeData[PROBES][4] = {
    {(int32_t)gran.width + px, (int32_t)gran.height + py, 0, 1024}, // bound tile
    {3, 3, 0, 1024},                                                  // unbound tile
    {1, 2, (int32_t)tailLevel, (int32_t)tailSize}};                   // mip tail
  memcpy(pr, probeData, sizeof(probeData));
  const uint32_t expected[PROBES] = {up[py * gran.width + px], 0u, up[tileBytes / 4 + 2 * tailSize + 1]};
  const uint32_t expectResident[PROBES] = {1, 0, 1};

  VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 3,
                                     .pPoolSizes = sizes};
  VkDescriptorPool pool;
  CHECK(vkCreateDescriptorPool(device, &dpci, NULL, &pool));
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                      .descriptorSetCount = 1, .pSetLayouts = &setLayout};
  VkDescriptorSet set;
  CHECK(vkAllocateDescriptorSets(device, &dsai, &set));
  VkDescriptorImageInfo sampled = {sampler, sampledView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorImageInfo storage = {VK_NULL_HANDLE, storageView, VK_IMAGE_LAYOUT_GENERAL};
  VkDescriptorBufferInfo outInfo = {out.buffer, 0, VK_WHOLE_SIZE}, probeInfo = {probes.buffer, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet writes[4] = {
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &sampled},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &storage},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &outInfo},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 3, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &probeInfo}};
  vkUpdateDescriptorSets(device, 4, writes, 0, NULL);

  VkCommandBuffer cmd = beginCommands();
  VkMemoryBarrier2 toShader = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
    .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
    .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &toShader};
  vkCmdPipelineBarrier2(cmd, &dep);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, NULL);
  vkCmdDispatch(cmd, PROBES, 1, 1);
  submitAndWait(cmd);

  static const char *probeNames[PROBES] = {"bound tile", "unbound tile", "mip tail"};
  static const char *pathNames[4] = {"fetch", "sample", "gather", "image load"};
  const uint32_t (*o)[4] = out.map;
  int failures = 0;
  for (int i = 0; i < PROBES; i++) {
    for (int path = 0; path < 4; path++) {
      const uint32_t *r = o[i * 4 + path];
      if (path == 3 && r[0] == 2) continue; // image load covers level 0 only
      // gather reads level 0 at the probe's uv: only the level-0 probes have a known footprint
      if (path == 2 && probeData[i][2] != 0) continue;
      uint32_t want = path == 2 ? (expected[i] & 0xff) : expected[i];
      int ok = r[0] == expectResident[i] && r[1] == want;
      if (path == 0)
        printf("residency: %-12s grad: huge gradient (clamps to last level) resident %u, huge gradient + min lod clamp 0 resident %u\n",
               probeNames[i], r[2], r[3]);
      if (path == 1) printf("residency: %-12s lod 20 resident %u\n", probeNames[i], r[2]);
      // Every probe image has its last level mapped: LODs clamped to it are resident
      if (path == 0) failures += (r[2] != 1) + (r[3] != 1);
      if (path == 1) failures += r[2] != 1;
      printf("residency: %-12s %-10s resident %u value %08x (want %u %08x) %s\n", probeNames[i], pathNames[path],
             r[0], r[1], expectResident[i], want, ok ? "ok" : "WRONG");
      failures += !ok;
    }
  }

  vkDestroyDescriptorPool(device, pool, NULL);
  destroyBuffer(&out);
  destroyBuffer(&probes);
  vkDestroySampler(device, sampler, NULL);
  vkDestroyImageView(device, sampledView, NULL);
  vkDestroyImageView(device, storageView, NULL);
  vkDestroyPipeline(device, pipeline, NULL);
  vkDestroyPipelineLayout(device, pipelineLayout, NULL);
  vkDestroyDescriptorSetLayout(device, setLayout, NULL);
  vkDestroyShaderModule(device, module, NULL);
  return failures;
}

int main(void) {
  setupDevice();
  int failures = 0;
  // The sparse page size: the alignment of a sparse buffer (16 KiB, or 64 KiB with MESA_KK_EXPERIMENTAL=sparse_64k)
  VkDeviceSize page;
  {
    VkBufferCreateInfo probe = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT,
                                .size = 65536, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer b; CHECK(vkCreateBuffer(device, &probe, NULL, &b));
    VkMemoryRequirements r; vkGetBufferMemoryRequirements(device, b, &r); vkDestroyBuffer(device, b, NULL);
    page = r.alignment;
    printf("sparse page: %llu bytes\n", (unsigned long long)page);
  }

  // --- Sparse buffers ---
  VkBufferCreateInfo sparseInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4 * page,
    .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  VkBuffer bufA, bufB;
  CHECK(vkCreateBuffer(device, &sparseInfo, NULL, &bufA));
  sparseInfo.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
  sparseInfo.size = page;
  CHECK(vkCreateBuffer(device, &sparseInfo, NULL, &bufB));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(device, bufA, &req);
  uint32_t type = sparseMemoryType(req.memoryTypeBits);
  printf("sparse buffer: size %llu align %llu memoryTypeBits 0x%x -> type %u\n", (unsigned long long)req.size,
         (unsigned long long)req.alignment, req.memoryTypeBits, type);
  VkDeviceMemory backing = allocate(2 * page, type);

  // A: page 0 -> memory page 1, page 2 -> memory page 0. B: page 0 -> memory page 1 (aliases A page 0).
  VkSparseMemoryBind aBinds[2] = {{0, page, backing, page}, {2 * page, page, backing, 0}};
  VkSparseMemoryBind bBind = {0, page, backing, page};
  VkSparseBufferMemoryBindInfo bufferBinds[2] = {{bufA, 2, aBinds}, {bufB, 1, &bBind}};
  VkBindSparseInfo bindInfo = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 2, .pBufferBinds = bufferBinds};
  bindSparse(&bindInfo);

  Buffer readback = createBuffer(4 * page, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  VkCommandBuffer cmd = beginCommands();
  vkCmdFillBuffer(cmd, bufA, 0, page, 0x11111111u);
  vkCmdFillBuffer(cmd, bufA, 2 * page, page, 0x22222222u);
  vkCmdFillBuffer(cmd, bufA, page, page, 0x33333333u); // unbound page: discarded
  transferBarrier(cmd);
  VkBufferCopy copies[2] = {{0, 0, page}, {2 * page, page, page}};
  vkCmdCopyBuffer(cmd, bufA, readback.buffer, 2, copies);
  VkBufferCopy aliasCopy = {0, 2 * page, page};
  vkCmdCopyBuffer(cmd, bufB, readback.buffer, 1, &aliasCopy);
  submitAndWait(cmd);
  const uint32_t *rb = readback.map;
  const uint32_t words = page / 4;
  printf("buffer: A page0 %08x, A page2 %08x, B page0 (aliases A page0) %08x\n", rb[0], rb[words], rb[2 * words]);
  if (rb[0] != 0x11111111u || rb[words - 1] != 0x11111111u || rb[words] != 0x22222222u ||
      rb[2 * words] != 0x11111111u) {
    printf("FAIL: sparse buffer contents\n");
    failures++;
  }

  // Unbind A page 2, then bind it to memory page 1 (now it aliases A page 0 too).
  VkSparseMemoryBind unbind = {2 * page, page, VK_NULL_HANDLE, 0};
  VkSparseBufferMemoryBindInfo unbindInfo = {bufA, 1, &unbind};
  bindInfo = (VkBindSparseInfo){VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 1, .pBufferBinds = &unbindInfo};
  bindSparse(&bindInfo);
  VkSparseMemoryBind rebind = {2 * page, page, backing, page};
  VkSparseBufferMemoryBindInfo rebindInfo = {bufA, 1, &rebind};
  bindInfo = (VkBindSparseInfo){VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .bufferBindCount = 1, .pBufferBinds = &rebindInfo};
  bindSparse(&bindInfo);
  cmd = beginCommands();
  VkBufferCopy rebound[2] = {{2 * page, 3 * page, page}, {page, page, page}};
  vkCmdCopyBuffer(cmd, bufA, readback.buffer, 2, rebound);
  submitAndWait(cmd);
  // residencyNonResidentStrict: the unbound page reads as zeros despite the earlier fill
  printf("buffer: unbound A page1 reads %08x %08x\n", rb[words], rb[2 * words - 1]);
  if (rb[words] != 0 || rb[2 * words - 1] != 0) {
    printf("FAIL: unbound buffer page not zero\n");
    failures++;
  }
  printf("buffer: A page2 after rebind to memory page 1: %08x\n", rb[3 * words]);
  if (rb[3 * words] != 0x11111111u) {
    printf("FAIL: rebind\n");
    failures++;
  }

  // --- Sparse image ---
  const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
  VkSparseImageFormatProperties fmtProps[2];
  uint32_t fmtCount = 2;
  vkGetPhysicalDeviceSparseImageFormatProperties(physicalDevice, format, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT,
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
    VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_TILING_OPTIMAL, &fmtCount, fmtProps);
  VkImageCreateInfo imageInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT,
    .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {1024, 1024, 1}, .mipLevels = 11, .arrayLayers = 1,
    .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
             VK_IMAGE_USAGE_STORAGE_BIT};
  VkImage image;
  CHECK(vkCreateImage(device, &imageInfo, NULL, &image));
  VkMemoryRequirements imageReq;
  vkGetImageMemoryRequirements(device, image, &imageReq);
  VkSparseImageMemoryRequirements sparseReq;
  uint32_t sparseReqCount = 1;
  vkGetImageSparseMemoryRequirements(device, image, &sparseReqCount, &sparseReq);
  const VkExtent3D gran = sparseReq.formatProperties.imageGranularity;
  printf("sparse image: format props %u (granularity %ux%ux%u), size %llu, tail from level %u size %llu offset %llu\n",
         fmtCount, fmtProps[0].imageGranularity.width, fmtProps[0].imageGranularity.height,
         fmtProps[0].imageGranularity.depth, (unsigned long long)imageReq.size, sparseReq.imageMipTailFirstLod,
         (unsigned long long)sparseReq.imageMipTailSize, (unsigned long long)sparseReq.imageMipTailOffset);
  if (fmtCount != 1 || sparseReqCount != 1 || gran.width == 0) {
    printf("FAIL: sparse image queries\n");
    return 1;
  }

  // One level-0 tile at (1, 1) via an image bind, and the mip tail via an opaque bind.
  VkDeviceMemory imageMem = allocate(page + sparseReq.imageMipTailSize, sparseMemoryType(imageReq.memoryTypeBits));
  VkSparseImageMemoryBind tileBind = {.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0},
    .offset = {(int32_t)gran.width, (int32_t)gran.height, 0}, .extent = gran, .memory = imageMem, .memoryOffset = 0};
  VkSparseImageMemoryBindInfo imageBinds = {image, 1, &tileBind};
  VkSparseMemoryBind tailBind = {sparseReq.imageMipTailOffset, sparseReq.imageMipTailSize, imageMem, page};
  VkSparseImageOpaqueMemoryBindInfo opaqueBinds = {image, 1, &tailBind};
  bindInfo = (VkBindSparseInfo){VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .imageOpaqueBindCount = 1,
                                .pImageOpaqueBinds = &opaqueBinds, .imageBindCount = 1, .pImageBinds = &imageBinds};
  bindSparse(&bindInfo);

  // Upload a pattern into the tile and into the first tail level, then read both back.
  const uint32_t tailLevel = sparseReq.imageMipTailFirstLod;
  const uint32_t tailSize = 1024 >> tailLevel;
  const VkDeviceSize tileBytes = (VkDeviceSize)gran.width * gran.height * 4;
  Buffer upload = createBuffer(2 * tileBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  Buffer imageReadback = createBuffer(2 * tileBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  uint32_t *up = upload.map;
  for (uint32_t i = 0; i < 2 * tileBytes / 4; i++) up[i] = 0x01000000u * (i < tileBytes / 4 ? 0x5a : 0xa5) + i;
  memset(imageReadback.map, 0, 2 * tileBytes);

  cmd = beginCommands();
  VkImageMemoryBarrier2 toDst = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
    .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = image,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 11, 0, 1}};
  VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &toDst};
  vkCmdPipelineBarrier2(cmd, &dep);
  VkBufferImageCopy tileCopy = {.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
    .imageOffset = {(int32_t)gran.width, (int32_t)gran.height, 0}, .imageExtent = gran};
  VkBufferImageCopy tailCopy = {.bufferOffset = tileBytes, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, tailLevel, 0, 1},
    .imageExtent = {tailSize, tailSize, 1}};
  VkBufferImageCopy imageCopies[2] = {tileCopy, tailCopy};
  vkCmdCopyBufferToImage(cmd, upload.buffer, image, VK_IMAGE_LAYOUT_GENERAL, 2, imageCopies);
  transferBarrier(cmd);
  vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, imageReadback.buffer, 2, imageCopies);
  submitAndWait(cmd);
  const uint32_t *ir = imageReadback.map;
  const uint32_t tailTexels = tailSize * tailSize;
  int tileOk = memcmp(ir, up, tileBytes) == 0;
  int tailOk = memcmp(ir + tileBytes / 4, up + tileBytes / 4, tailTexels * 4) == 0;
  printf("image: level-0 tile round trip %s, mip tail level %u (%ux%u) round trip %s\n", tileOk ? "ok" : "WRONG",
         tailLevel, tailSize, tailSize, tailOk ? "ok" : "WRONG");
  failures += !tileOk + !tailOk;

  // sparseResidencyAliased: tile (2, 1) bound to the same memory as tile (1, 1) shows its contents.
  VkSparseImageMemoryBind aliasBind = tileBind;
  aliasBind.offset.x = 2 * (int32_t)gran.width;
  VkSparseImageMemoryBindInfo aliasBinds = {image, 1, &aliasBind};
  VkBindSparseInfo aliasInfo = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, .imageBindCount = 1, .pImageBinds = &aliasBinds};
  bindSparse(&aliasInfo);
  memset(imageReadback.map, 0, 2 * tileBytes);
  cmd = beginCommands();
  VkBufferImageCopy tileAliasCopy = tileCopy;
  tileAliasCopy.imageOffset.x = 2 * (int32_t)gran.width;
  vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, imageReadback.buffer, 1, &tileAliasCopy);
  submitAndWait(cmd);
  int aliasOk = memcmp(imageReadback.map, up, tileBytes) == 0;
  printf("image: tile (2,1) aliasing tile (1,1) memory %s\n", aliasOk ? "ok" : "WRONG");
  failures += !aliasOk;
  // Unbind it again so the residency pass sees only tile (1, 1) and the tail.
  aliasBind.memory = VK_NULL_HANDLE;
  bindSparse(&aliasInfo);

  // Shader residency queries: a texel in the bound tile, one in the unbound tile at (0, 0), one in the mip tail.
  // Each is read by fetch, sample, gather and storage-image load; unbound texels must read as non-resident zeros.
  if (residencyQueries) failures += residencyPass(image, gran, tailLevel, tailSize, up, tileBytes);
  else printf("residency: shaderResourceResidency not supported, skipped\n");

  vkDestroyImage(device, image, NULL);
  vkFreeMemory(device, imageMem, NULL);
  destroyBuffer(&upload);
  destroyBuffer(&imageReadback);
  destroyBuffer(&readback);
  vkDestroyBuffer(device, bufA, NULL);
  vkDestroyBuffer(device, bufB, NULL);
  vkFreeMemory(device, backing, NULL);
  vkDestroyCommandPool(device, commandPool, NULL);
  vkDestroyDevice(device, NULL);

  failures += messageCount;
  printf("%s: %d validation messages, %d failures\n", failures ? "FAIL" : "PASS", messageCount, failures);
  return failures ? 1 : 0;
}
