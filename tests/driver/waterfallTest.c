// SPDX-License-Identifier: MIT
// waterfallTest: scalarization loops over per-lane keys (waterfallTest.comp), checked against a CPU model per
// subgroup. Key layouts: uniform, two halves, a "mixed tile" edge, random. Run from this directory.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { GROUPS = 64, THREADS = GROUPS * 64 };
static int failures, reported;

static uint32_t findMemoryType(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}

static void *hostBuffer(VkDevice dev, VkPhysicalDevice pd, VkDeviceSize size, VkBuffer *buffer) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  vkCreateBuffer(dev, &bci, NULL, buffer);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, *buffer, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
    .memoryTypeIndex = findMemoryType(pd, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  VkDeviceMemory mem;
  vkAllocateMemory(dev, &mai, NULL, &mem);
  vkBindBufferMemory(dev, *buffer, mem, 0);
  void *map;
  vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &map);
  return map;
}

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);

  static uint32_t spv[65536];
  FILE *spvFile = fopen("waterfallTest.spv", "rb");
  if (!spvFile) { printf("FAIL: waterfallTest.spv missing\n"); return 1; }
  size_t spvSize = fread(spv, 1, sizeof(spv), spvFile);
  fclose(spvFile);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);
  VkDescriptorSetLayoutBinding bindings[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                              {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
    .layout = layout};
  VkPipeline pipeline;
  if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline)) { printf("FAIL: pipeline\n"); return 1; }

  VkBuffer keyBuf, outBuf;
  uint32_t *keys = hostBuffer(dev, pd, THREADS * 4, &keyBuf);
  uint32_t *results = hostBuffer(dev, pd, THREADS * 8 * 4, &outBuf);
  VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
  VkDescriptorPool pool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &pool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorBufferInfo infos[2] = {{keyBuf, 0, VK_WHOLE_SIZE}, {outBuf, 0, VK_WHOLE_SIZE}};
  VkWriteDescriptorSet writes[2] = {
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[0]},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[1]}};
  vkUpdateDescriptorSets(dev, 2, writes, 0, NULL);
  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool cmdPool;
  vkCreateCommandPool(dev, &cpi, NULL, &cmdPool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);

  static const char *layouts[4] = {"uniform", "halves", "tile edge", "random"};
  srand(7);
  for (int l = 0; l < 4; l++) {
    for (int i = 0; i < THREADS; i++) {
      int x = i % 8, y = (i % 64) / 8;
      keys[i] = l == 0 ? 5 : l == 1 ? (i % 64 < 32 ? 1 : 2) : l == 2 ? (x + y < 6 ? 9 : 4 + (i / 64) % 3) : (uint32_t)(rand() % 5);
    }
    memset(results, 0xee, THREADS * 8 * 4);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cb, GROUPS, 1, 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);

    int before = failures;
    for (int i = 0; i < THREADS; i++) {
      uint32_t *r = results + i * 8;
      uint32_t lane = r[7] & 0xff, sg = r[7] >> 8, group = i / 64;
      uint32_t sum = 0, n = 0, bits = 0;
      for (int j = group * 64; j < (int)group * 64 + 64; j++) {
        uint32_t *o = results + j * 8;
        if ((o[7] >> 8) == sg && keys[j] == keys[i]) { sum += j * 3 + 1; n++; bits |= 1u << (o[7] & 31); }
      }
      uint32_t want[7] = {keys[i], sum, n, r[3], bits, 1, sum};
      for (int k = 0; k < 7; k++)
        if (r[k] != want[k]) {
          failures++;
          if (reported++ < 100000)
            printf("FAIL %s thread %d (subgroup %u lane %u) field %d: got 0x%x want 0x%x\n", layouts[l], i, sg, lane, k, r[k], want[k]);
        }
    }
    printf("%s: %s (%d)\n", layouts[l], failures == before ? "ok" : "FAIL", failures - before);
  }
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
