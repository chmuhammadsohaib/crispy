// SPDX-License-Identifier: MIT
// icbPassTest [frames] [calls]: GPU-built draws (KK_ICB_DRAWS=1) the way DOOM: The Dark Ages makes them (KK_ICB_LOG): indexed
// 16-bit triangle lists, stride 20, calls of up to ROW possible draws with counts a compute pass writes, several
// render passes per command buffer and several command buffers in flight. Every pass paints its cells with a tag of
// the pass and frame whose arguments it drew, so a command executed before its encoding landed (a stale draw from
// another pass or frame, or a missing one) shows up as a wrong cell instead of only as a GPU hang.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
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

enum { GRID = 256, CELLS = GRID * GRID, PASSES = 4, INFLIGHT = 3, TAGS = 2 * PASSES };
static uint32_t CALLS = 16, ROW = CELLS / 16;  // icbPassTest [frames] [calls per pass]: fewer calls, more draws each
                                                // (the grid's last CELLS % calls cells stay empty)

static uint32_t countFor(uint32_t frame, uint32_t i) {  // icbPassCount.comp's formula
  uint32_t h = (frame * 2654435761u) ^ (i * 40503u + 7u);
  h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
  return h % (ROW + 256u);
}

// Push constant per call, so a draw that reads another call's root (or none) paints the wrong value
static uint32_t keyFor(int frame, int pass, int call) {
  return ((uint32_t)frame * 7919u + (uint32_t)pass * 131u + (uint32_t)call * 17u + 1u) << 24;
}

struct slot {
  VkCommandBuffer cb;
  VkFence fence;
  VkBuffer counts, readback;
  uint32_t *countsMap, *px;
  VkDescriptorSet set;
  VkImage img[PASSES];
  VkImageView view[PASSES];
  int frame;
};

int main(int argc, char **argv) {
  int frames = argc > 1 ? atoi(argv[1]) : 60;
  if (argc > 2 && atoi(argv[2]) > 0) {
    CALLS = (uint32_t)atoi(argv[2]);
    ROW = CELLS / CALLS;
  }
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

  // Graphics pipeline
  VkPushConstantRange vpcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 4};
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &vpcr};
  VkPipelineLayout layout; vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkPipelineShaderStageCreateInfo st[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader("icbPassTest.vert.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader("drawCountTest.frag.spv"), .pName = "main"}};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkViewport vp = {0, 0, GRID, GRID, 0, 1}; VkRect2D sc = {{0, 0}, {GRID, GRID}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
  VkFormat fmt = VK_FORMAT_R32_UINT;
  VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
  VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
    .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
    .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = layout};
  VkPipeline pipe; CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &pipe) == VK_SUCCESS);

  // Count pipeline
  VkDescriptorSetLayoutBinding b0 = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b0};
  VkDescriptorSetLayout dsl; vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
  VkPipelineLayoutCreateInfo cplci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
    .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
  VkPipelineLayout clayout; vkCreatePipelineLayout(dev, &cplci, NULL, &clayout);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
              .module = shader("icbPassCount.comp.spv"), .pName = "main"}, .layout = clayout};
  VkPipeline cpipe; CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &cpipe) == VK_SUCCESS);
  VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, INFLIGHT};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = INFLIGHT, .poolSizeCount = 1, .pPoolSizes = &ps};
  VkDescriptorPool dp; vkCreateDescriptorPool(dev, &dpci, NULL, &dp);

  // Quad indices; arguments for every tag (pass + frame parity), call and draw
  uint16_t *idx; VkBuffer ib = buffer(64, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, (void **)&idx);
  uint16_t quad[6] = {0, 1, 2, 2, 1, 3}; memcpy(idx, quad, 12);
  VkDrawIndexedIndirectCommand *args;
  VkBuffer ab = buffer(sizeof(*args) * TAGS * CELLS, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&args);
  for (uint32_t tag = 0; tag < TAGS; tag++)
    for (uint32_t cell = 0; cell < CELLS; cell++)
      args[tag * CELLS + cell] = (VkDrawIndexedIndirectCommand){6, 1, 0, (int32_t)(4 * cell), (tag << 16) | cell};

  VkCommandPoolCreateInfo cpoolci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; vkCreateCommandPool(dev, &cpoolci, NULL, &pool);
  struct slot slots[INFLIGHT];
  for (int s = 0; s < INFLIGHT; s++) {
    struct slot *sl = &slots[s];
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
    vkAllocateCommandBuffers(dev, &cbai, &sl->cb);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(dev, &fci, NULL, &sl->fence);
    sl->counts = buffer(4 * PASSES * CALLS, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, (void **)&sl->countsMap);
    sl->readback = buffer(4 * CELLS * PASSES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&sl->px);
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl};
    vkAllocateDescriptorSets(dev, &dsai, &sl->set);
    VkDescriptorBufferInfo dbi = {sl->counts, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wds = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sl->set, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);
    for (int p = 0; p < PASSES; p++) {
      VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
        .extent = {GRID, GRID, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
      vkCreateImage(dev, &imci, NULL, &sl->img[p]);
      VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, sl->img[p], &r);
      VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      VkDeviceMemory im; vkAllocateMemory(dev, &mai, NULL, &im); vkBindImageMemory(dev, sl->img[p], im, 0);
      VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = sl->img[p], .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R32_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCreateImageView(dev, &ivci, NULL, &sl->view[p]);
    }
    sl->frame = -1;
  }

  unsigned badFrames = 0, badCells = 0, stale = 0, missing = 0, mixed = 0, extra = 0, wrongKey = 0;
  // Checks a finished slot's frame
  #define VERIFY(sl) do { \
    unsigned wrong = 0; \
    for (int p = 0; p < PASSES; p++) { \
      uint32_t tag = p + PASSES * ((sl)->frame & 1); \
      for (uint32_t cell = 0; cell < CELLS; cell++) { \
        uint32_t c = cell / ROW, j = cell % ROW, k = c < CALLS ? countFor((sl)->frame, p * CALLS + c) : 0; \
        uint32_t want = c < CALLS && j < (k < ROW ? k : ROW) ? (((tag + 1u) << 16) | cell) ^ keyFor((sl)->frame, p, c) : 0; \
        uint32_t got = (sl)->px[p * CELLS + cell]; \
        if (got == want) continue; \
        if (!got) missing++; else if (got == 0xFFFFFFFFu) mixed++; else if (!want) extra++; else if ((got & 0xFFFFFFu) == (want & 0xFFFFFFu)) wrongKey++; else stale++; \
        if (wrong++ < 4) printf("frame %d pass %d cell %u (call %u draw %u): 0x%x, want 0x%x\n", (sl)->frame, p, cell, c, j, got, want); \
      } \
    } \
    badCells += wrong; badFrames += wrong != 0; \
  } while (0)

  for (int f = 0; f < frames + INFLIGHT; f++) {
    struct slot *sl = &slots[f % INFLIGHT];
    if (sl->frame >= 0) {
      if (vkWaitForFences(dev, 1, &sl->fence, VK_TRUE, 10ull * 1000000000ull) != VK_SUCCESS) {
        printf("FAIL: frame %d didn't finish (device lost or hung)\n", sl->frame);
        return 1;
      }
      VERIFY(sl);
      vkResetFences(dev, 1, &sl->fence);
      sl->frame = -1;
    }
    if (f >= frames)
      continue;
    sl->frame = f;
    VkCommandBuffer cb = sl->cb;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    for (uint32_t i = 0; i < PASSES * CALLS; i++)
      sl->countsMap[i] = 0xDEADu;  // stale garbage the GPU pass must replace
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, clayout, 0, 1, &sl->set, 0, NULL);
    uint32_t push[3] = {(uint32_t)f, PASSES * CALLS, ROW + 256u};
    vkCmdPushConstants(cb, clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, push);
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    for (int p = 0; p < PASSES; p++) {
      uint32_t tag = p + PASSES * (f & 1);
      VkImageMemoryBarrier toAtt = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = sl->img[p],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &toAtt);
      VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = sl->view[p], .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {GRID, GRID}}, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &att};
      vkCmdBeginRendering(cb, &rinfo);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      vkCmdBindIndexBuffer(cb, ib, 0, VK_INDEX_TYPE_UINT16);
      for (int c = 0; c < CALLS; c++) {
        uint32_t key = keyFor(f, p, c);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &key);
        vkCmdDrawIndexedIndirectCount(cb, ab, sizeof(*args) * ((VkDeviceSize)tag * CELLS + (VkDeviceSize)c * ROW),
                                      sl->counts, 4 * (p * CALLS + c), ROW, sizeof(*args));
      }
      vkCmdEndRendering(cb);
      VkImageMemoryBarrier toSrc = toAtt; toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      toSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
      VkBufferImageCopy copy = {.bufferOffset = 4ull * CELLS * p, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {GRID, GRID, 1}};
      vkCmdCopyImageToBuffer(cb, sl->img[p], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl->readback, 1, &copy);
    }
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(q, 1, &si, sl->fence) == VK_SUCCESS);
  }
  printf("%d frames of %d passes x %d calls of up to %d draws: %u frames with wrong cells (%u cells: %u stale, %u missing, %u mixed, %u extra, %u wrong push constant)\n",
         frames, PASSES, CALLS, ROW, badFrames, badCells, stale, missing, mixed, extra, wrongKey);
  printf("%s\n", badFrames ? "FAIL" : "PASS");
  vkDeviceWaitIdle(dev);
  vkDestroyDevice(dev, NULL);  // the driver's teardown reports (KK_ICB_DEBUG)
  return badFrames != 0;
}
