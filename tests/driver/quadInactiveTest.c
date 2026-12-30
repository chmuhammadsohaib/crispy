// SPDX-License-Identifier: MIT
// quadInactiveTest: a quad swap inside a branch whose partner lane is inactive (quadInactiveTest.comp). Vulkan leaves
// the value undefined, but NVIDIA/AMD compute the source in the whole quad, so games get the partner's value; DOOM: The
// Dark Ages averages G-buffer normals this way (a NaN or garbage partner makes length(avg) - 1 NaN, black specks).
// Even lanes (w = 1) take the branch and read their odd partner's normalized vector; every input is a unit-ish vector,
// so a correct partner value is finite and length(avg) - 1 is in [-1, 0]. Reports what the active lanes received.
// Run from this directory.
//   shader: glslangValidator -V --target-env vulkan1.2 quadInactiveTest.comp -o quadInactiveTest.comp.spv
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 4096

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
  VkBuffer inBuf = newBuffer(dev, pd, N * 16, &inMem, (void **)&in);
  VkBuffer outBuf = newBuffer(dev, pd, N * 16, &outMem, (void **)&out);
  for (int i = 0; i < N; i++) {
    in[i * 4 + 0] = 0.6f + 0.001f * (i % 7);
    in[i * 4 + 1] = 0.8f;
    in[i * 4 + 2] = 0.1f * (i % 3);
    in[i * 4 + 3] = (i & 1) ? 0.0f : 1.0f;
  }
  memset(out, 0, N * 16);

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
  FILE *f = fopen("quadInactiveTest.comp.spv", "rb");
  if (!f) { printf("FAIL: quadInactiveTest.comp.spv missing\n"); return 1; }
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
  vkCmdDispatch(cb, N / 64, 1, 1);
  vkEndCommandBuffer(cb);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
  vkQueueWaitIdle(queue);

  int nan = 0, wrong = 0, ok = 0;
  for (int i = 0; i < N; i += 2) {
    const float *r = &out[i * 4], *p = &in[(i + 1) * 4];
    const float len = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    if (isnan(r[0]) || isnan(r[1])) nan++;
    else if (fabsf(r[1] - p[0] / len) > 1e-4f) wrong++;
    else ok++;
  }
  for (int i = 0; i < 8; i += 2)
    printf("lane %d: own x %.4f partner x %.4f got h=(%.4f %.4f %.4f) len(avg)-1=%.4f\n", i,
           in[i * 4] / sqrtf(in[i*4]*in[i*4] + in[i*4+1]*in[i*4+1] + in[i*4+2]*in[i*4+2]),
           in[(i + 1) * 4] / sqrtf(in[(i+1)*4]*in[(i+1)*4] + in[(i+1)*4+1]*in[(i+1)*4+1] + in[(i+1)*4+2]*in[(i+1)*4+2]),
           out[i * 4 + 1], out[i * 4 + 2], out[i * 4 + 3], out[i * 4]);
  printf("active lanes: %d got the partner's value, %d got another finite value, %d got NaN\n", ok, wrong, nan);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf(ok == N / 2 ? "PASS: 0 failures\n" : "FAIL: %d lanes did not get the partner's value\n", N / 2 - ok);
  return ok == N / 2 ? 0 : 1;
}
