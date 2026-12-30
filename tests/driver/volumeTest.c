// SPDX-License-Identifier: MIT
// volumeTest: 3D images written through their 3D view or (2D_ARRAY_COMPATIBLE) 2D-array view must read back the
// same through every view. Volumetric fog froxel volumes use these paths. Run from this directory.
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

enum { W = 64, H = 64, D = 32 };
static int failures;

static uint32_t findMemoryType(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}

static void pattern(int x, int y, int z, float out[4]) {
  out[0] = x / 64.0f; out[1] = y / 64.0f; out[2] = z / 32.0f; out[3] = ((x * 7 + y * 3 + z) & 15) / 16.0f;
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
  FILE *spvFile = fopen("volumeTest.spv", "rb");
  if (!spvFile) { printf("FAIL: volumeTest.spv missing\n"); return 1; }
  size_t spvSize = fread(spv, 1, sizeof(spv), spvFile);
  fclose(spvFile);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);

  VkDescriptorSetLayoutBinding bindings[4] = {
    {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = bindings};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
    .layout = layout};
  VkPipeline pipeline;
  if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline)) { printf("FAIL: pipeline\n"); return 1; }

  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)W * H * D * 3 * 16,
                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  VkBuffer outBuf;
  vkCreateBuffer(dev, &bci, NULL, &outBuf);
  VkMemoryRequirements breq;
  vkGetBufferMemoryRequirements(dev, outBuf, &breq);
  VkMemoryAllocateInfo bmai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = breq.size,
    .memoryTypeIndex = findMemoryType(pd, breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  VkDeviceMemory outMem;
  vkAllocateMemory(dev, &bmai, NULL, &outMem);
  vkBindBufferMemory(dev, outBuf, outMem, 0);
  float *results;
  vkMapMemory(dev, outMem, 0, VK_WHOLE_SIZE, 0, (void **)&results);

  VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST};
  VkSampler sampler;
  vkCreateSampler(dev, &sci, NULL, &sampler);
  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool cmdPool;
  vkCreateCommandPool(dev, &cpi, NULL, &cmdPool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);

  // case 0: plain 3D image, write via 3D. case 1: 2D_ARRAY_COMPATIBLE, write via 3D. case 2: compatible, write via 2D array.
  static const char *caseNames[3] = {"3d write, plain image", "3d write, 2d-array-compatible", "2d-array write, 2d-array-compatible"};
  for (int c = 0; c < 3; c++) {
    bool compatible = c > 0;
    VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .flags = compatible ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0,
      .imageType = VK_IMAGE_TYPE_3D, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {W, H, D}, .mipLevels = 1,
      .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VkImage image;
    if (vkCreateImage(dev, &imci, NULL, &image)) { printf("FAIL case %d: image\n", c); failures++; continue; }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, image, &req);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
      .memoryTypeIndex = findMemoryType(pd, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory mem;
    vkAllocateMemory(dev, &mai, NULL, &mem);
    vkBindImageMemory(dev, image, mem, 0);
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_3D,
      .format = VK_FORMAT_R16G16B16A16_SFLOAT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view3d, viewArray = VK_NULL_HANDLE;
    vkCreateImageView(dev, &vci, NULL, &view3d);
    if (compatible) {
      vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      vci.subresourceRange.layerCount = D;
      vkCreateImageView(dev, &vci, NULL, &viewArray);
    }

    VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = sizes};
    VkDescriptorPool pool;
    vkCreateDescriptorPool(dev, &dpci, NULL, &pool);
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
    VkDescriptorSet set;
    vkAllocateDescriptorSets(dev, &dsai, &set);
    VkDescriptorImageInfo img0 = {VK_NULL_HANDLE, view3d, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo img1 = {VK_NULL_HANDLE, compatible ? viewArray : view3d, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo img2 = {sampler, view3d, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo buf = {outBuf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[4] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &img0},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &img1},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &img2},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buf}};
    // Plain images bind the 3D view in the array slot too; the shader doesn't read it in that mode
    vkUpdateDescriptorSets(dev, compatible ? 4 : 4, writes, 0, NULL);

    memset(results, 0, (size_t)W * H * D * 3 * 16);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier toGeneral = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &toGeneral);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    uint32_t push[4] = {c == 2 ? 1u : 0u, W, H, D};
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, push);
    vkCmdDispatch(cb, W / 8, H / 8, 1);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    push[0] = compatible ? 2u : 3u;
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, push);
    vkCmdDispatch(cb, W / 8, H / 8, 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);

    int bad[3] = {0, 0, 0}, shown = 0;
    for (int z = 0; z < D; z++)
      for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
          float want[4];
          pattern(x, y, z, want);
          float *row = results + (((size_t)z * H + y) * W + x) * 12;
          for (int r = 0; r < 3; r++) {
            if (r == 1 && !compatible) continue;
            float *got = row + r * 4;
            bool ok = true;
            for (int k = 0; k < 4; k++) ok &= fabsf(got[k] - want[k]) < 2e-3f;
            if (!ok) {
              bad[r]++;
              if (shown++ < 6)
                printf("  case %d read %s at (%d,%d,%d): got %.3f %.3f %.3f %.3f want %.3f %.3f %.3f %.3f\n", c,
                       r == 0 ? "3d" : r == 1 ? "2d-array" : "sampled", x, y, z, got[0], got[1], got[2], got[3],
                       want[0], want[1], want[2], want[3]);
            }
          }
        }
    int total = bad[0] + bad[1] + bad[2];
    printf("%s: %s (bad texels: 3d %d, 2d-array %d, sampled %d of %d)\n", caseNames[c], total ? "FAIL" : "ok",
           bad[0], bad[1], bad[2], W * H * D);
    failures += total ? 1 : 0;
    vkDestroyDescriptorPool(dev, pool, NULL);
    if (viewArray) vkDestroyImageView(dev, viewArray, NULL);
    vkDestroyImageView(dev, view3d, NULL);
    vkDestroyImage(dev, image, NULL);
    vkFreeMemory(dev, mem, NULL);
  }
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
