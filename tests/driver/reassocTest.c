// SPDX-License-Identifier: MIT
// reassocTest: sqrt(1 - x*x - y*y) must be 0, not NaN, when one of x, y is -1 and the other tiny, whichever comes
// first. DOOM: The Dark Ages rebuilds tangent frames that way, unclamped: in the written order (1 - x^2) - y^2 the
// unit-first case is sqrt(-1e-10) = NaN; Metal's fast math reassociates and breaks the tiny-first case instead; whole
// floors rendered black either way. Crispier computes the sum of squares first (msl_nir_group_squares) and keeps
// Metal from reassociating it back (#pragma clang fp reassociate(off)). (a + b) - a (1e20 + 1 - 1e20) is reported but NIR folds it to b.
// Run from this directory.
//   shader: glslangValidator -V --target-env vulkan1.2 reassocTest.comp -o reassocTest.comp.spv
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t memType(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}

static VkBuffer newBuffer(VkDevice dev, VkPhysicalDevice pd, VkDeviceSize size, VkDeviceMemory *mem, void **map) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  VkBuffer buf;
  vkCreateBuffer(dev, &bci, NULL, &buf);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, buf, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = memType(pd, req.memoryTypeBits,
                                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  vkAllocateMemory(dev, &mai, NULL, mem);
  vkBindBufferMemory(dev, buf, *mem, 0);
  vkMapMemory(dev, *mem, 0, VK_WHOLE_SIZE, 0, map);
  return buf;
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

  VkDeviceMemory inMem, outMem;
  float *in, *out;
  VkBuffer inBuf = newBuffer(dev, pd, 32, &inMem, (void **)&in);
  VkBuffer outBuf = newBuffer(dev, pd, 16, &outMem, (void **)&out);
  in[0] = 1e20f; in[1] = 1.0f; in[2] = 1e-5f; in[3] = -1.0f; in[4] = -1.0f; in[5] = 1e-5f;
  memset(out, 0, 16);

  VkDescriptorSetLayoutBinding bindings[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                              {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2,
                                           .pBindings = bindings};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &dsl};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  static uint32_t spv[16384];
  FILE *f = fopen("reassocTest.comp.spv", "rb");
  if (!f) { printf("FAIL: reassocTest.comp.spv missing\n"); return 1; }
  const size_t spvSize = fread(spv, 1, sizeof(spv), f);
  fclose(f);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
              .module = module, .pName = "main"},
    .layout = layout};
  VkPipeline pipeline;
  if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline)) { printf("FAIL: pipeline\n"); return 1; }
  VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
                                     .pPoolSizes = &ps};
  VkDescriptorPool dpool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool,
                                      .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorBufferInfo dbi[2] = {{inBuf, 0, VK_WHOLE_SIZE}, {outBuf, 0, VK_WHOLE_SIZE}};
  VkWriteDescriptorSet w[2] = {
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[0]},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[1]}};
  vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool cmdPool;
  vkCreateCommandPool(dev, &cpi, NULL, &cmdPool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cb, &bi);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdDispatch(cb, 1, 1, 1);
  vkEndCommandBuffer(cb);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
  vkQueueWaitIdle(queue);

  const bool addOk = out[0] == 0.0f, sqrtOk = out[1] == 0.0f && out[2] == 0.0f;
  // (a+b)-a is folded to b by NIR's algebraic optimizer before Metal sees it (as on RADV and NVK): reported only
  printf("(a+b)-a = %g (%s; NIR folds it), sqrt(1-x*x-y*y): tiny first %g, unit first %g (%s)\n", out[0],
         addOk ? "written order" : "folded", out[1], out[2], sqrtOk ? "both 0" : "NaN: wrong order");
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf(sqrtOk ? "PASS: 0 failures\n" : "FAIL: a sum of squares subtracted in an order that loses it\n");
  return sqrtOk ? 0 : 1;
}
