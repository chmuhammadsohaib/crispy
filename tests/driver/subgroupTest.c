// SPDX-License-Identifier: MIT
// subgroupTest: KHR subgroup operations (subgroupTest.comp) in several workgroup shapes, including ones whose last
// subgroup is partial, checked against a CPU model of each subgroup. Run from this directory.
// Lanes are grouped by the SubgroupID/SubgroupInvocationID the GPU reports, so the check doesn't assume a layout;
// whether lanes follow LocalInvocationIndex (as on NVIDIA and AMD) is reported separately.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FIELDS 40
static int failures;
static int reported;

static const char *fieldNames[FIELDS] = {
  "lane", "subgroupID", "numSubgroups", "subgroupSize", "localIndex", "v", "ballot(odd)", "bitCount(v%3==0)",
  "add", "min", "max", "inclusiveAdd", "exclusiveAdd", "shuffle", "shuffleXor5", "shuffleUp1", "shuffleDown1",
  "quadBroadcast2", "quadSwapH", "quadSwapV", "quadSwapD", "clusteredAdd4", "clusteredMax8", "broadcast3", "all",
  "any", "findLSB(lane>=7)", "findMSB(lane<=9)", "and", "or", "xor", "allEqual", "exclusiveBitCount", "eqMask",
  "ltMask", "fadd", "divergentAdd", "divergentElect", "broadcastFirst(lane>=5)", "inclusiveMax"};

static void mismatch(int wx, int wy, int group, int sg, int lane, int field, uint32_t got, uint32_t want) {
  failures++;
  if (reported++ < 30)
    printf("FAIL %dx%d group %d subgroup %d lane %d %s: got 0x%x want 0x%x\n", wx, wy, group, sg, lane,
           fieldNames[field], got, want);
}

static VkDeviceMemory makeBuffer(VkDevice dev, VkPhysicalDevice pd, VkDeviceSize size, VkBuffer *buffer) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  vkCreateBuffer(dev, &bci, NULL, buffer);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, *buffer, &req);
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  uint32_t type = 0;
  while (!(req.memoryTypeBits & (1u << type)) ||
         !(mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
    type++;
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
  VkDeviceMemory mem;
  vkAllocateMemory(dev, &mai, NULL, &mem);
  vkBindBufferMemory(dev, *buffer, mem, 0);
  return mem;
}

// Checks one subgroup: rows[lane] is that lane's result row, NULL if the lane isn't active
static void checkSubgroup(int wx, int wy, int group, int sg, uint32_t size, uint32_t **rows) {
  uint32_t v[128] = {0}, active = 0;
  for (uint32_t l = 0; l < size; l++)
    if (rows[l]) { v[l] = rows[l][5]; active++; }
  uint32_t ballotOdd = 0, count3 = 0, sum = 0, mn = ~0u, mx = 0, andAll = ~0u, orAll = 0, xorAll = 0;
  uint32_t lsb7 = ~0u, msb9 = ~0u, firstAtLeast5 = 0xdead, oddSum = 0, firstOdd = ~0u;
  float fsum = 0;
  for (uint32_t l = 0; l < size; l++) {
    if (!rows[l]) continue;
    if (v[l] & 1) ballotOdd |= 1u << (l & 31);
    if (v[l] % 3 == 0) count3++;
    sum += v[l]; mn = v[l] < mn ? v[l] : mn; mx = v[l] > mx ? v[l] : mx;
    andAll &= v[l] | 0x8000; orAll |= v[l] & 0xf; xorAll ^= v[l];
    fsum += (float)(v[l] & 0xff) * 0.5f;
    if (l >= 7 && lsb7 == ~0u) lsb7 = l;
    if (l <= 9) msb9 = l;
    if (l >= 5 && firstAtLeast5 == 0xdead) firstAtLeast5 = v[l];
    if (l & 1) { oddSum += v[l]; if (firstOdd == ~0u) firstOdd = l; }
  }
  uint32_t prefix = 0, prefixMax = 0, bits2 = 0;
  for (uint32_t l = 0; l < size; l++) {
    uint32_t *r = rows[l];
    if (!r) continue;
    uint32_t want[FIELDS];
    for (int f = 0; f < FIELDS; f++) want[f] = r[f];  // unchecked fields compare equal
    want[0] = l; want[1] = sg; want[3] = size;
    want[6] = size <= 32 ? ballotOdd : r[6];
    want[7] = count3;
    want[8] = sum; want[9] = mn; want[10] = mx;
    want[12] = prefix;
    prefix += v[l];
    want[11] = prefix;
    prefixMax = v[l] > prefixMax ? v[l] : prefixMax;
    want[39] = prefixMax;
    uint32_t src = (l * 7 + 3) % size;
    if (rows[src]) want[13] = v[src];
    if ((l ^ 5) < size && rows[l ^ 5]) want[14] = v[l ^ 5];
    if (l >= 1 && rows[l - 1]) want[15] = v[l - 1];
    if (l + 1 < size && rows[l + 1]) want[16] = v[l + 1];
    uint32_t quad = l & ~3u;
    if (rows[quad + 2]) want[17] = v[quad + 2];
    if (rows[l ^ 1]) want[18] = v[l ^ 1];
    if (rows[l ^ 2]) want[19] = v[l ^ 2];
    if (rows[l ^ 3]) want[20] = v[l ^ 3];
    uint32_t c4 = 0, c8 = 0;
    for (uint32_t k = l & ~3u; k < (l & ~3u) + 4; k++) if (rows[k]) c4 += v[k];
    for (uint32_t k = l & ~7u; k < (l & ~7u) + 8; k++) if (rows[k] && v[k] > c8) c8 = v[k];
    want[21] = c4; want[22] = c8;
    if (rows[3]) want[23] = v[3];
    want[24] = 1; want[25] = 0;
    want[26] = lsb7; want[27] = msb9;
    want[28] = andAll; want[29] = orAll; want[30] = xorAll; want[31] = 1;
    want[32] = bits2;
    if (v[l] & 2) bits2++;
    if (size <= 32) { want[33] = 1u << l; want[34] = (1u << l) - 1; }
    float gotF; memcpy(&gotF, &r[35], 4);
    if (gotF != fsum && (gotF - fsum > 0.01f || fsum - gotF > 0.01f)) mismatch(wx, wy, group, sg, l, 35, r[35], 0);
    want[35] = r[35];
    want[36] = (l & 1) ? oddSum : 0xdead;
    want[37] = (l & 1) ? (l == firstOdd) : 0xdead;
    want[38] = l >= 5 ? firstAtLeast5 : 0xdead;
    for (int f = 0; f < FIELDS; f++)
      if (r[f] != want[f]) mismatch(wx, wy, group, sg, l, f, r[f], want[f]);
  }
  (void)active;
}

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  VkPhysicalDeviceSubgroupProperties sgp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
  VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sgp};
  vkGetPhysicalDeviceProperties2(pd, &props);
  printf("subgroup size %u, stages 0x%x, ops 0x%x, quad in all stages %u\n", sgp.subgroupSize,
         sgp.supportedStages, sgp.supportedOperations, sgp.quadOperationsInAllStages);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);

  static uint32_t spv[65536];
  FILE *spvFile = fopen("subgroupTest.spv", "rb");
  if (!spvFile) { printf("FAIL: subgroupTest.spv missing\n"); return 1; }
  size_t spvSize = fread(spv, 1, sizeof(spv), spvFile);
  fclose(spvFile);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);

  VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
  VkDescriptorPool pool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &pool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  const int groups = 3, maxThreads = 1024;
  VkBuffer outBuf;
  makeBuffer(dev, pd, (VkDeviceSize)groups * maxThreads * FIELDS * 4, &outBuf);
  VkDeviceMemory outMem;
  {
    // makeBuffer bound the memory; map it through a second query
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, outBuf, &req);
    (void)req;
  }
  VkDescriptorBufferInfo info = {outBuf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info};
  vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
  (void)outMem;

  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool cmdPool;
  vkCreateCommandPool(dev, &cpi, NULL, &cmdPool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);

  static const int shapes[][2] = {{8, 8}, {16, 16}, {10, 10}, {32, 1}, {4, 4}, {64, 1}, {8, 4}, {16, 8}, {12, 12}, {32, 32}};
  int nonLinear = 0;
  for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
    int wx = shapes[s][0], wy = shapes[s][1], threads = wx * wy;
    uint32_t specData[2] = {(uint32_t)wx, (uint32_t)wy};
    VkSpecializationMapEntry entries[2] = {{0, 0, 4}, {1, 4, 4}};
    VkSpecializationInfo spec = {2, entries, sizeof(specData), specData};
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module,
                .pName = "main", .pSpecializationInfo = &spec},
      .layout = layout};
    VkPipeline pipeline;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline)) {
      printf("FAIL %dx%d: pipeline\n", wx, wy);
      failures++;
      continue;
    }
    VkDeviceMemory mem;
    {
      // Fresh host-visible buffer per shape so stale rows can't pass
      VkBuffer b;
      mem = makeBuffer(dev, pd, (VkDeviceSize)groups * threads * FIELDS * 4, &b);
      info.buffer = b;
      vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);
    }
    uint32_t *results;
    vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&results);
    memset(results, 0xee, (size_t)groups * threads * FIELDS * 4);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cb, groups, 1, 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);

    int before = failures;
    for (int g = 0; g < groups; g++) {
      uint32_t *rows0 = results + (size_t)g * threads * FIELDS;
      uint32_t size = rows0[3], numSubgroups = rows0[2];
      if (size == 0 || size > 128 || numSubgroups == 0 || numSubgroups > 64) {
        printf("FAIL %dx%d: bad subgroup size %u / count %u\n", wx, wy, size, numSubgroups);
        failures++;
        break;
      }
      for (int i = 0; i < threads; i++) {
        uint32_t *r = rows0 + (size_t)i * FIELDS;
        if (r[4] != (uint32_t)i) mismatch(wx, wy, g, -1, i, 4, r[4], i);
        if (r[2] != numSubgroups) mismatch(wx, wy, g, -1, i, 2, r[2], numSubgroups);
        if (r[0] != i % size || r[1] != i / size) nonLinear++;
      }
      if (numSubgroups != (threads + size - 1) / size)
        mismatch(wx, wy, g, -1, 0, 2, numSubgroups, (threads + size - 1) / size);
      for (uint32_t sg = 0; sg < numSubgroups; sg++) {
        uint32_t *rows[128] = {0};
        for (int i = 0; i < threads; i++) {
          uint32_t *r = rows0 + (size_t)i * FIELDS;
          if (r[1] == sg && r[0] < size) {
            if (rows[r[0]]) mismatch(wx, wy, g, sg, r[0], 0, r[0], 0xffffffff);
            rows[r[0]] = r;
          }
        }
        checkSubgroup(wx, wy, g, sg, size, rows);
      }
    }
    printf("%dx%d: %s (%d failures)\n", wx, wy, failures == before ? "ok" : "FAIL", failures - before);
    vkUnmapMemory(dev, mem);
    vkDestroyPipeline(dev, pipeline, NULL);
  }
  if (nonLinear)
    printf("NOTE: %d invocations whose lane isn't LocalInvocationIndex %% subgroupSize\n", nonLinear);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
