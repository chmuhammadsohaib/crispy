// SPDX-License-Identifier: MIT
// (helpers shared with drawCountTest) vkCmdDrawIndexedIndirectCount / vkCmdDrawIndirectCount in one render pass. Each draw fills one cell
// of an 8x8 grid with cell + 1 (9999 if its vertex offset didn't arrive). Calls: count below the maximum, a padded
// stride with count above the maximum (clamped), count 0, non-indexed with a zero-instance draw, and a count the GPU
// writes before the pass. The host checks every cell.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
static int failures;
static VkDevice dev;
static VkPhysicalDevice pd;

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}
static VkBuffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
  VkBuffer b; vkCreateBuffer(dev, &bci, NULL, &b);
  VkMemoryRequirements r; vkGetBufferMemoryRequirements(dev, b, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
                              .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  VkDeviceMemory m; vkAllocateMemory(dev, &mai, NULL, &m); vkBindBufferMemory(dev, b, m, 0);
  vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map);
  return b;
}
static VkShaderModule shader(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) { printf("FAIL: %s missing\n", path); exit(1); }
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint32_t *code = malloc(n); fread(code, 1, n, f); fclose(f);
  VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = code};
  VkShaderModule m; vkCreateShaderModule(dev, &ci, NULL, &m); free(code); return m;
}
static VkPipeline pipeline(VkPipelineLayout layout, const char *vs, VkPrimitiveTopology topo) {
  VkPipelineShaderStageCreateInfo st[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader(vs), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader("drawCountTest.frag.spv"), .pName = "main"}};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo};
  VkViewport vp = {0, 0, 64, 64, 0, 1}; VkRect2D sc = {{0, 0}, {64, 64}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
  VkFormat fmt = VK_FORMAT_R32_UINT;
  VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
  VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
    .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
    .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = layout};
  VkPipeline p; return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
}


// icbStressTest: many indirect-count calls in one render pass, as DOOM: The Dark Ages makes, so GPU-built draws
// (KK_ICB_DRAWS=1) reuse their command slots call after call. Each frame: CALLS calls of up to ROW draws; call c draws
// cells of grid row c, firstInstance = cell, count from a buffer that changes every frame. A call that runs another
// call's commands, or half-written ones, paints cells of the wrong row or the wrong value. Small on purpose: even
// garbage draws stay far from the GPU watchdog.
enum { ROW = 64, CALLS = 64, CELLS = ROW * CALLS, SIZE = 64 };  // the shared pipeline's viewport is 64x64: one pixel per cell
int main(int argc, char **argv) {
  int frames = argc > 1 ? atoi(argv[1]) : 100;
  int gpuCounts = argc > 2 && strcmp(argv[2], "gpu") == 0;  // counts from a compute pass in the same command buffer
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  const char *iext[] = {"VK_KHR_portability_enumeration"};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
    .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, .enabledExtensionCount = 1, .ppEnabledExtensionNames = iext};
  VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS);
  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13, .drawIndirectCount = VK_TRUE};
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
  CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  VkPipelineLayout layout; vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkPipeline pipe = pipeline(layout, "icbStressTest.vert.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
  CHECK(pipe);

  uint16_t *idx; VkBuffer ib = buffer(64, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, (void **)&idx);
  uint16_t quad[6] = {0, 1, 2, 2, 1, 3}; memcpy(idx, quad, 12);
  // All calls' arguments, ROW per call, stride 20
  VkDrawIndexedIndirectCommand *args;
  VkBuffer ab = buffer(sizeof(*args) * CELLS, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&args);
  for (uint32_t cell = 0; cell < CELLS; cell++)
    args[cell] = (VkDrawIndexedIndirectCommand){6, 1, 0, (int32_t)(4 * cell), cell};
  uint32_t *counts; VkBuffer cbuf = buffer(4 * CALLS, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, (void **)&counts);
  // Compute pipeline writing the counts
  VkDescriptorSetLayoutBinding cb0 = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &cb0};
  VkDescriptorSetLayout dsl; vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
  VkPipelineLayoutCreateInfo cplci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
    .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
  VkPipelineLayout clayout; vkCreatePipelineLayout(dev, &cplci, NULL, &clayout);
  VkComputePipelineCreateInfo cpci2 = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
              .module = shader("icbStressCount.comp.spv"), .pName = "main"}, .layout = clayout};
  VkPipeline cpipe; CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci2, NULL, &cpipe) == VK_SUCCESS);
  VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
  VkDescriptorPool dp; vkCreateDescriptorPool(dev, &dpci, NULL, &dp);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet dset; vkAllocateDescriptorSets(dev, &dsai, &dset);
  VkDescriptorBufferInfo dbi = {cbuf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet wds = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
  vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
    .extent = {SIZE, SIZE, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  VkImage img; vkCreateImage(dev, &imci, NULL, &img);
  VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, img, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  VkDeviceMemory im; vkAllocateMemory(dev, &mai, NULL, &im); vkBindImageMemory(dev, img, im, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = VK_FORMAT_R32_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  VkImageView view; vkCreateImageView(dev, &ivci, NULL, &view);
  uint32_t *px; VkBuffer readback = buffer(SIZE * SIZE * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&px);
  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; vkCreateCommandPool(dev, &cpci, NULL, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
  VkCommandBuffer cb; vkAllocateCommandBuffers(dev, &cbai, &cb);

  unsigned seed = 12345, badFrames = 0, badCells = 0;
  for (int f = 0; f < frames; f++) {
    uint32_t want[CALLS];
    for (int c = 0; c < CALLS; c++) {
      if (gpuCounts) {  // the shader's formula
        uint32_t h = ((uint32_t)f * 2654435761u) ^ ((uint32_t)c * 40503u + 7u);
        h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
        want[c] = h % 72u;
        counts[c] = 0xDEADu;  // stale garbage the GPU pass must replace
      } else {
        seed = seed * 1103515245u + 12345u; counts[c] = want[c] = (seed >> 8) % (ROW + 8);  // some above max
      }
    }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier toAtt = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = img,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (gpuCounts) {
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, clayout, 0, 1, &dset, 0, NULL);
      uint32_t frame = (uint32_t)f;
      vkCmdPushConstants(cb, clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &frame);
      vkCmdDispatch(cb, 1, 1, 1);
      VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &toAtt);
    VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {SIZE, SIZE}}, .layerCount = 1,
      .colorAttachmentCount = 1, .pColorAttachments = &att};
    vkCmdBeginRendering(cb, &rinfo);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindIndexBuffer(cb, ib, 0, VK_INDEX_TYPE_UINT16);
    for (int c = 0; c < CALLS; c++)
      vkCmdDrawIndexedIndirectCount(cb, ab, sizeof(*args) * ROW * c, cbuf, 4 * c, ROW, sizeof(*args));
    vkCmdEndRendering(cb);
    VkImageMemoryBarrier toSrc = toAtt; toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {SIZE, SIZE, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    if (vkQueueWaitIdle(q) != VK_SUCCESS) { printf("FAIL: device lost at frame %d\n", f); return 1; }
    unsigned wrong = 0;
    for (uint32_t cell = 0; cell < CELLS; cell++) {
      uint32_t c = cell / ROW, j = cell % ROW, k = want[c] < ROW ? want[c] : ROW;
      uint32_t want = j < k ? cell + 1 : 0;
      uint32_t got = px[(cell / ROW) * SIZE + cell % ROW];
      if (got != want && wrong++ < 4) printf("frame %d cell %u (call %u draw %u): %u, want %u\n", f, cell, c, j, got, want);
    }
    badCells += wrong; badFrames += wrong != 0;
    vkResetCommandBuffer(cb, 0);
  }
  printf("%d frames of %d calls: %u frames with wrong cells (%u cells)\n", frames, CALLS, badFrames, badCells);
  printf("%s\n", badFrames ? "FAIL" : "PASS");
  return badFrames != 0;
}
