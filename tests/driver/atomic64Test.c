// SPDX-License-Identifier: MIT
// atomic64Test: 64-bit atomics Metal doesn't have (atomic64Test.comp): an open-addressing hash table filled with
// atomicCompSwap by 64K invocations with heavy collisions, plus 64-bit add, max and exchange. Checks every key is in
// the table exactly once (none lost, none duplicated), the 64-bit sum and max, and that each exchanged slot holds a
// key of its workgroup. Repeated with several table sizes and salts; a hang shows as the timeout. Needs
// KK_ATOMIC64_EMULATION=1 on Crispier (without it the pipeline fails to compile). Run from this directory.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double nowMs(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

enum { groupSize = 64, groupCount = 1024, invocations = groupSize * groupCount };

static VkDeviceMemory makeBuffer(VkDevice dev, VkPhysicalDevice pd, VkDeviceSize size, VkBuffer *buffer, void **map) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  vkCreateBuffer(dev, &bci, NULL, buffer);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, *buffer, &req);
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  uint32_t type = 0;
  while (!(req.memoryTypeBits & (1u << type)) || !(mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
    type++;
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
  VkDeviceMemory mem;
  vkAllocateMemory(dev, &mai, NULL, &mem);
  vkBindBufferMemory(dev, *buffer, mem, 0);
  vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, map);
  return mem;
}

static uint64_t keyOf(uint32_t i, uint32_t salt) {
  return ((uint64_t)(i % 977u + 1u) << 32) | (uint64_t)(i / 977u * 7919u + salt + 1u);
}

static int compareKeys(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
  // Optional: workgroups for the dedupe rounds (64 invocations each), and "hot" for the counter hot spot
  uint32_t dedupeGroups = argc > 1 ? (uint32_t)atoi(argv[1]) : groupCount;
  if (dedupeGroups < 1 || dedupeGroups > groupCount) dedupeGroups = groupCount;
  int hot = argc > 2 && strcmp(argv[2], "hot") == 0;
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .shaderBufferInt64Atomics = VK_TRUE};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12, .features = {.shaderInt64 = VK_TRUE}};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) {
    /* Without the feature advertised, create the device without it: the shader still uses the atomics */
    f12.shaderBufferInt64Atomics = VK_FALSE;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
  }

  static uint32_t spv[65536];
  FILE *spvFile = fopen("atomic64Test.spv", "rb");
  if (!spvFile) { printf("FAIL: atomic64Test.spv missing\n"); return 1; }
  size_t spvSize = fread(spv, 1, sizeof(spv), spvFile);
  fclose(spvFile);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  CHECK(vkCreateShaderModule(dev, &smci, NULL, &module) == VK_SUCCESS);

  VkDescriptorSetLayoutBinding bindings[2] = {
    {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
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

  /* Up to 2x the keys in slots: 1.02x is a nearly full table, the hard case for probing */
  static const double loads[] = {2.0, 1.25, 1.02};
  const uint32_t maxSlots = (uint32_t)(invocations * 2.0);
  VkBuffer tableBuf, totalsBuf;
  uint64_t *table, *totals;
  makeBuffer(dev, pd, (VkDeviceSize)maxSlots * 8, &tableBuf, (void **)&table);
  makeBuffer(dev, pd, (3 + groupCount) * 8, &totalsBuf, (void **)&totals);

  VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
  VkDescriptorPool pool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &pool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorBufferInfo infos[2] = {{tableBuf, 0, VK_WHOLE_SIZE}, {totalsBuf, 0, VK_WHOLE_SIZE}};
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
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);

  static uint64_t found[invocations], wanted[invocations];
  for (int round = 0; round < 6; round++) {
    const uint32_t salt = 1000003u * (uint32_t)round;
    const uint32_t slotCount = (uint32_t)(invocations * loads[round % 3]);
    memset(table, 0, (size_t)slotCount * 8);
    memset(totals, 0, (3 + groupCount) * 8);
    const uint32_t push[2] = {slotCount, salt};

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkResetCommandBuffer(cb, 0);
    vkBeginCommandBuffer(cb, &bi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
    vkCmdDispatch(cb, groupCount, 1, 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    /* Every key exactly once */
    uint32_t n = 0, extra = 0;
    for (uint32_t s = 0; s < slotCount; s++)
      if (table[s]) {
        if (n < invocations) found[n++] = table[s];
        else extra++;
      }
    uint64_t sum = 0, maxKey = 0;
    for (uint32_t i = 0; i < invocations; i++) {
      wanted[i] = keyOf(i, salt);
      sum += wanted[i];
      if (wanted[i] > maxKey) maxKey = wanted[i];
    }
    qsort(found, n, 8, compareKeys);
    qsort(wanted, invocations, 8, compareKeys);
    uint32_t mismatched = n == invocations ? 0 : invocations;
    for (uint32_t i = 0; i < n && !mismatched; i++)
      mismatched += found[i] != wanted[i];
    uint32_t badExchange = 0;
    for (uint32_t g = 0; g < groupCount; g++) {
      uint64_t k = totals[3 + g];
      int ok = 0;
      for (uint32_t l = 0; l < groupSize && !ok; l++)
        ok = k == keyOf(g * groupSize + l, salt);
      badExchange += !ok;
    }
    printf("round %d: %u slots (load %.2f), %.1f ms, %u keys stored (%u extra), %u wrong, sum %s, max %s, "
           "exchange %u wrong, %.2f probes per insert\n", round, slotCount, 1.0 / loads[round % 3],
           (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6, n, extra, mismatched,
           totals[0] == sum ? "ok" : "WRONG", totals[1] == maxKey ? "ok" : "WRONG", badExchange,
           (double)totals[2] / invocations);
    CHECK(n == invocations && !extra && !mismatched);
    CHECK(totals[0] == sum && totals[1] == maxKey && !badExchange);
  }

  // Dedupe: dedupeGroups * 64 invocations insert 16 keys; each key must end up in the table exactly once
  for (int round = 0; round < 3; round++) {
    const uint32_t dslots = 4096;
    memset(table, 0, dslots * 8);
    const uint32_t dpush[2] = {dslots, 0xFFFFFFFFu};
    VkCommandBufferBeginInfo dbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkResetCommandBuffer(cb, 0);
    vkBeginCommandBuffer(cb, &dbi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dpush), dpush);
    vkCmdDispatch(cb, dedupeGroups, 1, 1);
    vkEndCommandBuffer(cb);
    double d0 = nowMs();
    VkSubmitInfo dsi = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(queue, 1, &dsi, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
    double d1 = nowMs();
    unsigned found[16] = {0}, other = 0;
    for (uint32_t s2 = 0; s2 < dslots; s2++) {
      if (!table[s2]) continue;
      uint32_t k = (uint32_t)(table[s2] >> 32) - 1u;
      if (k < 16 && table[s2] == (((uint64_t)(k + 1u) << 32) | (uint64_t)(k * 7919u + 1u))) found[k]++;
      else other++;
    }
    unsigned bad = other;
    for (int k = 0; k < 16; k++) bad += found[k] != 1;
    printf("dedupe %d: %u invocations insert 16 keys, %.1f ms, %u wrong\n", round, dedupeGroups * 64u, d1 - d0, bad);
    CHECK(bad == 0);
  }

  // Hot spot (only with "hot"; can run for seconds): invocations / 8 compare-and-swap increments on 8 counters
  for (int round = 0; hot && round < 3; round++) {
    memset(table, 0, 8 * 8);
    const uint32_t push[2] = {0u, 0u};
    VkCommandBufferBeginInfo hbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkResetCommandBuffer(cb, 0);
    vkBeginCommandBuffer(cb, &hbi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
    vkCmdDispatch(cb, groupCount, 1, 1);
    vkEndCommandBuffer(cb);
    double h0 = nowMs();
    VkSubmitInfo hsi = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(queue, 1, &hsi, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
    double h1 = nowMs();
    unsigned bad = 0;
    for (int c = 0; c < 8; c++)
      bad += table[c] != invocations / 8;
    printf("hot spot %d: %u compare-and-swap increments on 8 counters, %.1f ms, %u counters wrong\n", round,
           invocations, h1 - h0, bad);
    CHECK(bad == 0);
  }

  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
