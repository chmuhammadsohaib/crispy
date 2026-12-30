// SPDX-License-Identifier: MIT
// clockTest: the shader clock (clockTest.comp) must compile and advance between reads.
// Metal has no shader clock; Crispier counts per invocation. Run from this directory.
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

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

  static const float inputs[8] = {1.5f, -2.25f, 3.0f, 0.1f, 1000.75f, -0.5f, 7.0f, 2.5f};
  VkBuffer inBuf, outBuf;
  VkDeviceMemory inMem = makeBuffer(dev, pd, sizeof(inputs), &inBuf);
  VkDeviceMemory outMem = makeBuffer(dev, pd, 8 * 6 * sizeof(float), &outBuf);
  void *map;
  vkMapMemory(dev, inMem, 0, VK_WHOLE_SIZE, 0, &map);
  memcpy(map, inputs, sizeof(inputs));
  vkUnmapMemory(dev, inMem);
  float *results;
  vkMapMemory(dev, outMem, 0, VK_WHOLE_SIZE, 0, (void **)&results);
  for (int i = 0; i < 48; i++) results[i] = -12345.0f;

  static uint32_t spv[65536];
  FILE *spvFile = fopen("clockTest.spv", "rb");
  if (!spvFile) { printf("FAIL: clockTest.spv missing\n"); return 1; }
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
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
    .layout = layout};
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkResult pr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline);
  CHECK(pr == VK_SUCCESS && pipeline);
  if (pr != VK_SUCCESS) { printf("FAIL (pipeline %d)\n", pr); return 1; }

  VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
  VkDescriptorPool pool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &pool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorBufferInfo infos[2] = {{inBuf, 0, VK_WHOLE_SIZE}, {outBuf, 0, VK_WHOLE_SIZE}};
  VkWriteDescriptorSet writes[2] = {
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[0]},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[1]}};
  vkUpdateDescriptorSets(dev, 2, writes, 0, NULL);

  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool cmdPool;
  vkCreateCommandPool(dev, &cpi, NULL, &cmdPool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cb, &bi);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdDispatch(cb, 1, 1, 1);
  vkEndCommandBuffer(cb);
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);

  // results[] holds (clock & 127, advanced) pairs for 8 invocations of the group
  uint32_t *r = (uint32_t *)results;
  for (int i = 0; i < 8; i++)
    if (r[i * 2] > 127 || r[i * 2 + 1] != 1) { printf("FAIL invocation %d: low bits %u advanced %u\n", i, r[i * 2], r[i * 2 + 1]); failures++; }
  // The game uses the low bits as a random number, so they must differ between invocations and between submits
  // (a clock whose low bits never change made the same objects lose every time and never stream in)
  uint32_t firstRun[8];
  int distinct = 0;
  for (int i = 0; i < 8; i++) {
    firstRun[i] = r[i * 2];
    distinct += i > 0 && r[i * 2] != r[0];
  }
  CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
  int changed = 0;
  for (int i = 0; i < 8; i++) changed += r[i * 2] != firstRun[i];
  printf("low bits: %d of 7 invocations differ from the first, %d of 8 changed on the next submit\n", distinct, changed);
  CHECK(distinct > 0);
  CHECK(changed > 0);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
