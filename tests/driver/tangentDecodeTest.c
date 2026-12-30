// SPDX-License-Identifier: MIT
// tangentDecodeTest: DOOM: The Dark Ages decodes 16-bit unorm tangent frames as x = u / 65535 * 2 - 1 and rebuilds
// z = sqrt(1 - x^2 - y^2) with no clamp (tangentDecodeTest.comp). A flat floor's frame has one component +-1 (code 0
// or 65535) and the other tiny (code 32767): (1 - x^2) - y^2 is NaN when the unit one comes first, the reassociated
// (1 - y^2) - x^2 when it comes second, and only 1 - (x^2 + y^2) is 0 for both. Fails when an axis-aligned pair
// decodes to NaN in either order. Run from this directory.
//   shader: glslangValidator -V --target-env vulkan1.2 tangentDecodeTest.comp -o tangentDecodeTest.comp.spv
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 128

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
  VkBuffer inBuf = newBuffer(dev, pd, N * 8, &inMem, (void **)&in);
  VkBuffer outBuf = newBuffer(dev, pd, N * 16, &outMem, (void **)&out);
  // Every (x, y) code pair near an axis-aligned tangent: x near 0/65535, y near the middle 32767/32768
  uint32_t *codes = (uint32_t *)in;
  // Both orders: the tiny component first (x code near 32767, y code 0/65535: what DOOM: The Dark Ages' degenerate
  // tangent frames hold, black floors) and the unit component first
  static const uint32_t ends[] = {0, 1, 2, 65533, 65534, 65535};
  int n = 0;
  for (int a = 0; a < 6; a++)
    for (uint32_t mid = 32764; mid < 32772 && n + 1 < N; mid++, n += 2) {
      codes[n * 2] = mid;
      codes[n * 2 + 1] = ends[a];
      codes[n * 2 + 2] = ends[a];
      codes[n * 2 + 3] = mid;
    }
  for (; n < N; n++) { codes[n * 2] = 32767; codes[n * 2 + 1] = 32767; }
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
  FILE *f = fopen("tangentDecodeTest.comp.spv", "rb");
  if (!f) { printf("FAIL: tangentDecodeTest.comp.spv missing\n"); return 1; }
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

  int gpuNan = 0, ieeeNan = 0, mulNan = 0;
  for (int i = 0; i < 96; i++) {
    const uint32_t ux = codes[i * 2], uy = codes[i * 2 + 1];
    // IEEE as written, and with the divide as a multiply by the reciprocal (a common vendor lowering)
    const float x = (float)ux / 65535.0f * 2.0f - 1.0f, y = (float)uy / 65535.0f * 2.0f - 1.0f;
    const float r = 1.0f / 65535.0f, xm = (float)ux * r * 2.0f - 1.0f, ym = (float)uy * r * 2.0f - 1.0f;
    const bool ieee = isnan(sqrtf(1.0f - x * x - y * y)), mul = isnan(sqrtf(1.0f - xm * xm - ym * ym));
    const bool gpu = isnan(out[i * 4 + 2]);
    gpuNan += gpu; ieeeNan += ieee; mulNan += mul;
    if (gpu || ieee || mul)
      printf("u=(%5u,%5u) gpu x=%.9g 1-x2-y2=%.3g z=%g | ieee %s | x*rcp %s\n", ux, uy, out[i * 4], out[i * 4 + 3],
             out[i * 4 + 2], ieee ? "NaN" : "ok", mul ? "NaN" : "ok");
  }
  int spurious = 0;
  for (int i = 0; i < 96; i++) {
    const float x = (float)codes[i * 2] / 65535.0f * 2.0f - 1.0f, y = (float)codes[i * 2 + 1] / 65535.0f * 2.0f - 1.0f;
    volatile float t = 1.0f - x * x; // no contraction or reassociation on the CPU side
    // An axis-aligned pair (one component +-1, the other tiny) must decode to a finite z in either order
    (void)t;
    const float lo = fminf(fabsf(x), fabsf(y)), hi = fmaxf(fabsf(x), fabsf(y));
    if (isnan(out[i * 4 + 2]) && hi > 0.9999f && lo < 1e-4f)
      spurious++;
  }
  printf("NaN z of 96 code pairs: GPU %d, IEEE divide %d, multiply by rcp %d; axis-aligned codes decoded to NaN: %d\n",
         gpuNan, ieeeNan, mulNan, spurious);
  printf(spurious ? "FAIL\n" : "PASS\n");
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return spurious ? 1 : 0;
}
