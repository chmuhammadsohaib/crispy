// SPDX-License-Identifier: MIT
// drawCountTest: vkCmdDrawIndexedIndirectCount / vkCmdDrawIndirectCount in one render pass. Each draw fills one cell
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

int main(int argc, char **argv) {
  int repeat = argc > 1 ? atoi(argv[1]) : 1;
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
  VkPipeline indexed = pipeline(layout, "drawCountTest.vert.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
  VkPipeline flat = pipeline(layout, "drawCountTestFlat.vert.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
  CHECK(indexed && flat);

  // Index buffer: two copies of the quad, so firstIndex matters
  uint16_t *idx; VkBuffer ib = buffer(64, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, (void **)&idx);
  uint16_t quad[6] = {0, 1, 2, 2, 1, 3}; memcpy(idx, quad, 12); memcpy(idx + 6, quad, 12);
  // Draw arguments: indexed calls A (cells 0-15, stride 20) and B (cells 16-31, stride 32); non-indexed C (32-47) and
  // D (48-63), stride 16 and 24
  uint8_t *args; VkBuffer ab = buffer(4096, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&args);
  uint32_t offA = 0, offB = 512, offC = 1536, offD = 2048, strideA = 20, strideB = 32, strideC = 16, strideD = 24;
  for (uint32_t i = 0; i < 16; i++) {
    uint32_t cA = i, cB = 16 + i, cC = 32 + i, cD = 48 + i;
    VkDrawIndexedIndirectCommand a = {6, 1, 6 * (cA % 2), (int32_t)(4 * cA), cA};
    VkDrawIndexedIndirectCommand b = {6, 1, 6 * (cB % 2), (int32_t)(4 * cB), cB};
    VkDrawIndirectCommand c = {4, 1, 4 * cC, cC};
    VkDrawIndirectCommand d = {4, cD == 50 ? 0u : 1u, 4 * cD, cD};
    memcpy(args + offA + i * strideA, &a, sizeof(a)); memcpy(args + offB + i * strideB, &b, sizeof(b));
    memcpy(args + offC + i * strideC, &c, sizeof(c)); memcpy(args + offD + i * strideD, &d, sizeof(d));
  }
  uint32_t *counts; VkBuffer cbuf = buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&counts);
  counts[0] = 10; counts[1] = 0; /* B: written on the GPU */ counts[2] = 0; counts[3] = 7;

  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
    .extent = {64, 64, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  VkImage img; vkCreateImage(dev, &imci, NULL, &img);
  VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, img, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  VkDeviceMemory im; vkAllocateMemory(dev, &mai, NULL, &im); vkBindImageMemory(dev, img, im, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = VK_FORMAT_R32_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  VkImageView view; vkCreateImageView(dev, &ivci, NULL, &view);
  uint32_t *px; VkBuffer readback = buffer(64 * 64 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&px);

  // Queries around the draws: games poll these, so they have to become available
  VkQueryPoolCreateInfo tsci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
  VkQueryPool tsPool; vkCreateQueryPool(dev, &tsci, NULL, &tsPool);
  VkQueryPoolCreateInfo oqci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
  VkQueryPool oqPool; vkCreateQueryPool(dev, &oqci, NULL, &oqPool);

  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; vkCreateCommandPool(dev, &cpci, NULL, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
  VkCommandBuffer cb; vkAllocateCommandBuffers(dev, &cbai, &cb);

  for (int rep = 0; rep < repeat; rep++) {
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdResetQueryPool(cb, tsPool, 0, 2);
    vkCmdResetQueryPool(cb, oqPool, 0, 1);
    uint32_t gpuCount = 20;  // above B's maximum of 16
    vkCmdUpdateBuffer(cb, cbuf, 4, 4, &gpuCount);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
    VkImageMemoryBarrier toAtt = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = img,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 1, &mb, 0, NULL, 1, &toAtt);
    VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {64, 64}}, .layerCount = 1,
      .colorAttachmentCount = 1, .pColorAttachments = &att};
    vkCmdBeginRendering(cb, &rinfo);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, tsPool, 0);
    vkCmdBeginQuery(cb, oqPool, 0, 0);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, indexed);
    vkCmdBindIndexBuffer(cb, ib, 0, VK_INDEX_TYPE_UINT16);
    vkCmdDrawIndexedIndirectCount(cb, ab, offA, cbuf, 0, 16, strideA);
    vkCmdDrawIndexedIndirectCount(cb, ab, offB, cbuf, 4, 16, strideB);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, flat);
    vkCmdDrawIndirectCount(cb, ab, offC, cbuf, 8, 16, strideC);
    vkCmdDrawIndirectCount(cb, ab, offD, cbuf, 12, 16, strideD);
    vkCmdEndQuery(cb, oqPool, 0);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tsPool, 1);
    vkCmdEndRendering(cb);
    VkImageMemoryBarrier toSrc = toAtt; toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {64, 64, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(q) == VK_SUCCESS);

    uint64_t ts[2] = {0, 0}, samples = 0;
    VkResult tr = vkGetQueryPoolResults(dev, tsPool, 0, 2, sizeof(ts), ts, 8, VK_QUERY_RESULT_64_BIT);
    VkResult orr = vkGetQueryPoolResults(dev, oqPool, 0, 1, sizeof(samples), &samples, 8, VK_QUERY_RESULT_64_BIT);
    if (tr != VK_SUCCESS || orr != VK_SUCCESS || samples == 0) {
      printf("queries: timestamps %d (%llu, %llu), occlusion %d (%llu samples)\n", tr, (unsigned long long)ts[0],
             (unsigned long long)ts[1], orr, (unsigned long long)samples);
      failures++;
    }
    int wrong = 0;
    for (uint32_t cell = 0; cell < 64; cell++) {
      bool drawn = cell < 10 || (cell >= 16 && cell < 32) || (cell >= 48 && cell < 55 && cell != 50);
      uint32_t want = drawn ? cell + 1 : 0;
      uint32_t got = px[(cell / 8 * 8 + 4) * 64 + cell % 8 * 8 + 4];
      if (got != want) { if (wrong++ < 8) printf("cell %u: %u, want %u\n", cell, got, want); }
    }
    failures += wrong != 0;
    vkResetCommandBuffer(cb, 0);
  }
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
