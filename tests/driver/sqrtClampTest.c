// sqrtClampTest: KK_SQRT_CLAMP (on by default) must turn sqrt of a negative input into 0 (scalar and
// swizzled vector sources) and leave non-negative inputs exact; with KK_SQRT_CLAMP=0 negative inputs are NaN (reported,
// not a failure). Run from this directory; the expectation follows KK_SQRT_CLAMP in the environment.
//   shader: glslangValidator -V --target-env vulkan1.2 sqrtClampTest.comp -o sqrtClampTest.comp.spv
// SPDX-License-Identifier: MIT
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 64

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

/* 0 for a negative input when clamping; NaN marks "any NaN or 0 accepted" otherwise */
static int check(float in, float got, bool clamp, int *nans) {
  if (in < 0.0f || (in == 0.0f && signbit(in))) {
    if (isnan(got)) {
      if (in < 0.0f) (*nans)++;
      return in < 0.0f ? clamp : 1; /* sqrt(-0) is -0 */
    }
    return got != 0.0f;
  }
  const float want = sqrtf(in);
  if (isinf(want)) return !(isinf(got) && got > 0);
  return !(fabsf(got - want) <= 2e-7f * want + 1e-38f);
}

int main(void) {
  const char *e = getenv("KK_SQRT_CLAMP");
  const bool clamp = !e || !(!strcmp(e, "0") || !strcasecmp(e, "false") || !strcasecmp(e, "no"));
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
  VkBuffer inBuf = newBuffer(dev, pd, N * 8, &inMem, (void **)&in);
  VkBuffer outBuf = newBuffer(dev, pd, N * 16, &outMem, (void **)&out);
  static const float vals[] = {-1.0f, -1e-7f, -1e-30f, -0.0f, 0.0f, 1e-30f, 1e-7f, 0.25f, 1.0f, 4.0f, 1e30f,
                               -INFINITY, INFINITY, -3.5e-8f, 2.0f, -2.0f};
  const int nv = sizeof(vals) / sizeof(vals[0]);
  for (int i = 0; i < N; i++) {
    in[i * 2] = vals[i % nv];
    in[i * 2 + 1] = vals[(i * 7 + 3) % nv];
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
  FILE *f = fopen("sqrtClampTest.comp.spv", "rb");
  if (!f) { printf("FAIL: sqrtClampTest.comp.spv missing\n"); return 1; }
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

  int wrong = 0, nans = 0;
  for (int i = 0; i < N; i++) {
    const float x = in[i * 2], y = in[i * 2 + 1];
    /* r.x = sqrt(x); r.yz = sqrt(vec2(y, x)) (swizzled source) */
    const float ins[3] = {x, y, x}, got[3] = {out[i * 4], out[i * 4 + 1], out[i * 4 + 2]};
    for (int c = 0; c < 3; c++)
      if (check(ins[c], got[c], clamp, &nans)) {
        wrong++;
        printf("wrong: lane %d component %d sqrt(%g) = %g\n", i, c, ins[c], got[c]);
      }
  }
  printf("KK_SQRT_CLAMP=%d: %d results, %d wrong, %d NaN from negative inputs\n", clamp, N * 3, wrong, nans);
  printf(wrong ? "FAIL\n" : "PASS\n");
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return wrong ? 1 : 0;
}
