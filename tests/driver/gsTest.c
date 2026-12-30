// SPDX-License-Identifier: MIT
// gsTest: geometry shaders (MESA_KK_EXPERIMENTAL=geometry). An 8x8 grid of points goes through a geometry shader:
// "quad" turns each into a quad filling its cell (fixed output, checks gl_PrimitiveIDIn), "split" into the cell's
// lower-left triangle plus, for even cells, its upper-right one as a second strip. Each is drawn directly,
// indirectly and indexed-indirectly (the GPU sizes the emulation). "strip" draws each cell as a triangle strip
// separated by primitive restarts through a pass-through geometry shader (restart unrolling); "layered" writes each
// quad to 4 layers with one invocation per layer (gl_Layer). "adjacency" reads triangles with adjacency; "noclip" is
// "quad" with depth clamp and depth clip both off (viewport Z emulation in the rasterization program); "sidefx" counts
// vertex shader invocations in a storage buffer before a geometry shader that emits nothing (the vertex shader must
// still run); "adjacency, no GS" must not crash (Crispier skips such draws). Pixels are checked per cell and layer.
// Run from this directory.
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
static VkPipeline pipelineEx(VkPipelineLayout layout, const char *vs, const char *gs, VkPrimitiveTopology topo, bool noClip) {
  VkPipelineShaderStageCreateInfo st[3] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader(vs), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = gs ? shader(gs) : VK_NULL_HANDLE, .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader("drawCountTest.frag.spv"), .pName = "main"}};
  if (!gs) st[1] = st[2];
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo,
    .primitiveRestartEnable = topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
  VkViewport vp = {0, 0, 64, 64, 0, 1}; VkRect2D sc = {{0, 0}, {64, 64}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
  VkPipelineRasterizationDepthClipStateCreateInfoEXT clip = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT,
    .depthClipEnable = VK_FALSE};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .pNext = noClip ? &clip : NULL,
    .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
  VkFormat fmt = VK_FORMAT_R32_UINT;
  VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
  VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = gs ? 3 : 2, .pStages = st,
    .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
    .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = layout};
  VkPipeline p; return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
}
static VkPipeline pipeline(VkPipelineLayout layout, const char *vs, const char *gs, VkPrimitiveTopology topo) {
  return pipelineEx(layout, vs, gs, topo, false);
}

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  const char *iext[] = {"VK_KHR_portability_enumeration"};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
    .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, .enabledExtensionCount = 1, .ppEnabledExtensionNames = iext};
  VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS);
  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
  VkPhysicalDeviceFeatures supported; vkGetPhysicalDeviceFeatures(pd, &supported);
  if (!supported.geometryShader) { printf("SKIP: geometryShader not supported (MESA_KK_EXPERIMENTAL=geometry)\n"); return 0; }
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceDepthClipEnableFeaturesEXT fclip = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, .pNext = &f13,
    .depthClipEnable = VK_TRUE};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fclip,
    .features = {.geometryShader = VK_TRUE, .vertexPipelineStoresAndAtomics = VK_TRUE}};
  const char *dext[] = {"VK_EXT_depth_clip_enable"};
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
    .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext};
  CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
  // One storage buffer for "sidefx"; the other pipelines ignore it
  VkDescriptorSetLayoutBinding sbind = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &sbind};
  VkDescriptorSetLayout setLayout; vkCreateDescriptorSetLayout(dev, &dslci, NULL, &setLayout);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &setLayout};
  VkPipelineLayout layout; vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  uint32_t *counter; VkBuffer cbuf = buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, (void **)&counter);
  VkDescriptorPoolSize psize = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &psize};
  VkDescriptorPool dpool; vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1,
    .pSetLayouts = &setLayout};
  VkDescriptorSet set; vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorBufferInfo cinfo = {cbuf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cinfo};
  vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
  const char *names[8] = {"quad", "split", "strip", "layered", "adjacency", "noclip", "sidefx", "adjacency, no GS"};
  VkPipeline pipes[8] = {
    pipeline(layout, "gsTest.vert.spv", "gsQuad.geom.spv", VK_PRIMITIVE_TOPOLOGY_POINT_LIST),
    pipeline(layout, "gsTest.vert.spv", "gsSplit.geom.spv", VK_PRIMITIVE_TOPOLOGY_POINT_LIST),
    pipeline(layout, "gsStrip.vert.spv", "gsPass.geom.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP),
    pipeline(layout, "gsTest.vert.spv", "gsLayered.geom.spv", VK_PRIMITIVE_TOPOLOGY_POINT_LIST),
    pipeline(layout, "gsAdj.vert.spv", "gsAdj.geom.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY),
    pipelineEx(layout, "gsTest.vert.spv", "gsQuad.geom.spv", VK_PRIMITIVE_TOPOLOGY_POINT_LIST, true),
    pipeline(layout, "gsSideFx.vert.spv", "gsNothing.geom.spv", VK_PRIMITIVE_TOPOLOGY_POINT_LIST),
    pipeline(layout, "gsAdj.vert.spv", NULL, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY)};
  for (int i = 0; i < 8; i++) if (!pipes[i]) { printf("FAIL: pipeline %s\n", names[i]); return 1; }

  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
    .extent = {64, 64, 1}, .mipLevels = 1, .arrayLayers = 4, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  VkImage img; vkCreateImage(dev, &imci, NULL, &img);
  VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, img, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  VkDeviceMemory im; vkAllocateMemory(dev, &mai, NULL, &im); vkBindImageMemory(dev, img, im, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
    .format = VK_FORMAT_R32_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 4}};
  VkImageView view; vkCreateImageView(dev, &ivci, NULL, &view);
  uint32_t *px; VkBuffer readback = buffer(4 * 64 * 64 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&px);
  // Indirect arguments, and an identity index buffer for the indexed draw
  uint8_t *args; VkBuffer ab = buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&args);
  VkDrawIndirectCommand da = {64, 1, 0, 0};
  VkDrawIndexedIndirectCommand dia = {64, 1, 0, 0, 0};
  memcpy(args, &da, sizeof(da)); memcpy(args + 32, &dia, sizeof(dia));
  uint16_t *idx; VkBuffer ib = buffer(128, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, (void **)&idx);
  for (uint16_t i = 0; i < 64; i++) idx[i] = i;
  // Strip draw: per cell its 4 vertices then a restart
  uint16_t *sidx; VkBuffer sib = buffer(64 * 5 * 2, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, (void **)&sidx);
  for (uint16_t c = 0; c < 64; c++) {
    for (uint16_t k = 0; k < 4; k++) sidx[c * 5 + k] = c * 4 + k;
    sidx[c * 5 + 4] = 0xffff;
  }
  const char *modes[3] = {"direct", "indirect", "indexed indirect"};
  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; vkCreateCommandPool(dev, &cpci, NULL, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
  VkCommandBuffer cb; vkAllocateCommandBuffers(dev, &cbai, &cb);

  // quad and split in all three modes, then strip and layered directly
  const int runs[12][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}, {0, 2}, {1, 2}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {7, 0}};
  for (int run = 0; run < 12; run++) {
    int v = runs[run][0], mode = runs[run][1];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier toAtt = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = img,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 4}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &toAtt);
    VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {64, 64}}, .layerCount = 4,
      .colorAttachmentCount = 1, .pColorAttachments = &att};
    vkCmdBeginRendering(cb, &rinfo);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[v]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    counter[0] = 0;
    if (v == 4 || v == 7) {
      vkCmdDraw(cb, 64 * 6, 1, 0, 0);
    } else if (v == 2) {
      vkCmdBindIndexBuffer(cb, sib, 0, VK_INDEX_TYPE_UINT16);
      vkCmdDrawIndexed(cb, 64 * 5, 1, 0, 0, 0);
    } else if (mode == 0) vkCmdDraw(cb, 64, 1, 0, 0);
    else if (mode == 1) vkCmdDrawIndirect(cb, ab, 0, 1, sizeof(VkDrawIndirectCommand));
    else {
      vkCmdBindIndexBuffer(cb, ib, 0, VK_INDEX_TYPE_UINT16);
      vkCmdDrawIndexedIndirect(cb, ab, 32, 1, sizeof(VkDrawIndexedIndirectCommand));
    }
    vkCmdEndRendering(cb);
    VkImageMemoryBarrier toSrc = toAtt; toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 4}, .imageExtent = {64, 64, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(q) == VK_SUCCESS);
    int wrong = 0;
    for (uint32_t i = 0; i < (v == 3 ? 256u : 64u); i++) {
      uint32_t cell = i % 64, layer = i / 64, x0 = cell % 8 * 8, y0 = cell / 8 * 8;
      const uint32_t *lp = px + layer * 64 * 64;
      // pixel (1, 1) of the cell is in the lower-left triangle, (6, 6) in the upper-right one
      uint32_t a = lp[(y0 + 1) * 64 + x0 + 1], b = lp[(y0 + 6) * 64 + x0 + 6];
      uint32_t wantA = cell + 1 + 1000 * layer, wantB = (v != 1 || cell % 2 == 0) ? wantA : 0;
      if (v == 4) wantB = 0;                       // only the lower-left triangle
      if (v == 6 || v == 7) wantA = wantB = 0;     // nothing drawn
      if (a != wantA || b != wantB) {
        if (wrong++ < 6) printf("%s %s: cell %u reads %u / %u, want %u / %u\n", names[v], modes[mode], cell, a, b, wantA, wantB);
      }
    }
    if (v == 6 && counter[0] != 64) {
      printf("sidefx: %u vertex shader invocations, want 64\n", counter[0]);
      wrong++;
    }
    printf("%s %s: %s\n", names[v], modes[mode], wrong ? "WRONG" : "ok");
    failures += wrong != 0;
    vkResetCommandBuffer(cb, 0);
  }
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
