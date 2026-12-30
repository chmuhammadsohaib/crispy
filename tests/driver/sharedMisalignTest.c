// SPDX-License-Identifier: MIT
// sharedMisalignTest: explicit-layout shared memory (sharedMisalignTest.comp, GL_EXT_shared_memory_block with scalar
// layout): a uvec4 array at byte 4 and a uvec2 array at byte 1028, so the vectors are only 4-byte aligned, aliased by
// a uint[385] block. Crispier accesses them as *(threadgroup uint4*)&shared_data[off] (MSL uint4 is 16-aligned,
// uint2 8-aligned). Each invocation writes v[i] = (4i, 4i+1, 4i+2, 4i+3) and w[i] = (0x10000+2i, 0x10001+2i) after
// invocation 0 wrote pad = 0xCAFEF00D, then reads raw[0], raw[1+4i+k], raw[257+2i+k] as scalars and v[(i+1)&63],
// w[(i+1)&63] as vectors; every value must be exact. Needs VK_KHR_workgroup_memory_explicit_layout
// (workgroupMemoryExplicitLayout + ScalarBlockLayout) and scalarBlockLayout, otherwise prints SKIP and exits 0.
// GPU test: run from this directory (loads sharedMisalignTest.spv).
//   shader: glslangValidator -V --target-env vulkan1.2 sharedMisalignTest.comp -o sharedMisalignTest.spv
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static VkDeviceMemory makeBuffer(VkDevice dev, VkPhysicalDevice pd, VkDeviceSize size, VkBuffer *buffer, void **map) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  vkCreateBuffer(dev, &bci, NULL, buffer);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, *buffer, &req);
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  uint32_t type = 0;
  while (!(req.memoryTypeBits & (1u << type)) ||
         (mp.memoryTypes[type].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) !=
           (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
    type++;
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
  VkDeviceMemory mem;
  vkAllocateMemory(dev, &mai, NULL, &mem);
  vkBindBufferMemory(dev, *buffer, mem, 0);
  vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, map);
  return mem;
}

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);

  uint32_t extCount = 0;
  vkEnumerateDeviceExtensionProperties(pd, NULL, &extCount, NULL);
  VkExtensionProperties *exts = calloc(extCount, sizeof(*exts));
  vkEnumerateDeviceExtensionProperties(pd, NULL, &extCount, exts);
  int hasExt = 0;
  for (uint32_t e = 0; e < extCount; e++)
    hasExt |= !strcmp(exts[e].extensionName, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
  free(exts);
  VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wg = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = hasExt ? &wg : NULL};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
  vkGetPhysicalDeviceFeatures2(pd, &f2);
  if (!hasExt || !wg.workgroupMemoryExplicitLayout || !wg.workgroupMemoryExplicitLayoutScalarBlockLayout ||
      !f12.scalarBlockLayout) {
    printf("SKIP: %s=%d workgroupMemoryExplicitLayout=%d ScalarBlockLayout=%d scalarBlockLayout=%d\n",
           VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME, hasExt, wg.workgroupMemoryExplicitLayout,
           wg.workgroupMemoryExplicitLayoutScalarBlockLayout, f12.scalarBlockLayout);
    return 0;
  }
  VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wgOn = {
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR, .workgroupMemoryExplicitLayout = VK_TRUE,
    .workgroupMemoryExplicitLayoutScalarBlockLayout = VK_TRUE};
  VkPhysicalDeviceVulkan12Features f12On = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &wgOn,
                                            .scalarBlockLayout = VK_TRUE};
  const char *extName = VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME;
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12On, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extName};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;

  static uint32_t spv[65536];
  FILE *spvFile = fopen("sharedMisalignTest.spv", "rb");
  if (!spvFile) { printf("FAIL: sharedMisalignTest.spv missing\n"); return 1; }
  size_t spvSize = fread(spv, 1, sizeof(spv), spvFile);
  fclose(spvFile);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(dev, &smci, NULL, &module) == VK_SUCCESS);

  VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
    .layout = layout};
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkResult pr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline);
  if (pr != VK_SUCCESS || !pipeline) { printf("FAIL: pipeline creation (%d)\n", pr); return 1; }

  VkBuffer outBuf;
  uint32_t *out;
  makeBuffer(dev, pd, 64 * 16 * 4, &outBuf, (void **)&out);
  VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
  VkDescriptorPool pool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &pool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorBufferInfo info = {outBuf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info};
  vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);

  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool cmdPool;
  vkCreateCommandPool(dev, &cpi, NULL, &cmdPool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);

  memset(out, 0xEE, 64 * 16 * 4);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cb, &bi);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdDispatch(cb, 1, 1, 1);
  vkEndCommandBuffer(cb);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);

  static const char *what[13] = {"raw[0]", "raw[1+4i]", "raw[2+4i]", "raw[3+4i]", "raw[4+4i]", "raw[257+2i]",
                                 "raw[258+2i]", "v[i+1].x", "v[i+1].y", "v[i+1].z", "v[i+1].w", "w[i+1].x", "w[i+1].y"};
  unsigned wrong = 0;
  for (uint32_t i = 0; i < 64; i++) {
    uint32_t j = (i + 1) & 63;
    uint32_t want[13] = {0xCAFEF00Du, 4 * i, 4 * i + 1, 4 * i + 2, 4 * i + 3, 0x10000 + 2 * i, 0x10001 + 2 * i,
                         4 * j, 4 * j + 1, 4 * j + 2, 4 * j + 3, 0x10000 + 2 * j, 0x10001 + 2 * j};
    for (int k = 0; k < 13; k++) {
      uint32_t got = out[i * 16 + k];
      if (got != want[k]) {
        if (wrong < 24) printf("  i=%u %s = 0x%X, want 0x%X\n", i, what[k], got, want[k]);
        wrong++;
      }
    }
  }
  printf("B: %u of %u values wrong\n", wrong, 64 * 13);
  CHECK(wrong == 0);

  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
