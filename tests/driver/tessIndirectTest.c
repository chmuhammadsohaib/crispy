// SPDX-License-Identifier: MIT
// tessIndirectTest: tessellated patches drawn with vkCmdDraw and with vkCmdDrawIndirect must render the same. Each of
// 16x16 cells is one 4-control-point patch filled with cell + 1 (9999 when its control points got mixed up). The
// indirect path runs the emulated VS and TCS from GPU-written grid sizes; dispatching more threads than vertices or
// patches makes them write past their buffers. With a second argument "gs", a pass-through geometry shader follows
// tessellation (MESA_KK_EXPERIMENTAL=geometry). Every run also issues an indirect draw with instanceCount 0 (must draw
// nothing and not disturb the next draws). Run from this directory.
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
static bool withGs;
static VkPipeline pipeline(VkPipelineLayout layout) {
  VkPipelineShaderStageCreateInfo st[5] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader("tessIndirectTest.vert.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, .module = shader("tessIndirectTest.tesc.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, .module = shader("tessIndirectTest.tese.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader("drawCountTest.frag.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .pName = "main"}};
  if (withGs) {
    st[4].module = shader("gsPass.geom.spv");
    VkPipelineShaderStageCreateInfo fs = st[3]; st[3] = st[4]; st[4] = fs;
  }
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST};
  VkPipelineTessellationStateCreateInfo ts = {VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .patchControlPoints = 4};
  VkViewport vp = {0, 0, 128, 128, 0, 1}; VkRect2D sc = {{0, 0}, {128, 128}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
  VkFormat fmt = VK_FORMAT_R32_UINT;
  VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
  VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = withGs ? 5 : 4, .pStages = st,
    .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pTessellationState = &ts, .pViewportState = &vps,
    .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = layout};
  VkPipeline p; return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

int main(int argc, char **argv) {
  int repeat = argc > 1 ? atoi(argv[1]) : 20;
  withGs = argc > 2 && strcmp(argv[2], "gs") == 0;
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  const char *iext[] = {"VK_KHR_portability_enumeration"};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
    .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, .enabledExtensionCount = 1, .ppEnabledExtensionNames = iext};
  VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS);
  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13, .features = {.tessellationShader = VK_TRUE, .geometryShader = withGs}};
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
  CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  VkPipelineLayout layout; vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkPipeline pipe = pipeline(layout);
  CHECK(pipe);

  const uint32_t cells = 256;
  VkDrawIndirectCommand *args; VkBuffer ab = buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&args);
  args[0] = (VkDrawIndirectCommand){4 * cells, 1, 0, 0};
  args[1] = (VkDrawIndirectCommand){4 * cells, 0, 0, 0};

  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
    .extent = {128, 128, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  VkImage img; vkCreateImage(dev, &imci, NULL, &img);
  VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, img, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  VkDeviceMemory im; vkAllocateMemory(dev, &mai, NULL, &im); vkBindImageMemory(dev, img, im, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = VK_FORMAT_R32_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  VkImageView view; vkCreateImageView(dev, &ivci, NULL, &view);
  uint32_t *px; VkBuffer readback = buffer(128 * 128 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&px);

  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; vkCreateCommandPool(dev, &cpci, NULL, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
  VkCommandBuffer cb; vkAllocateCommandBuffers(dev, &cbai, &cb);

  for (int rep = 0; rep < repeat; rep++) {
    for (int indirect = 0; indirect < 2; indirect++) {
      VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      vkBeginCommandBuffer(cb, &bi);
      VkImageMemoryBarrier toAtt = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &toAtt);
      VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {128, 128}}, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &att};
      vkCmdBeginRendering(cb, &rinfo);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      // Several draws per pass, so one draw's stray writes can land in the next one's heap allocations
      for (uint32_t d = 0; d < 4; d++) {
        if (indirect) {
          vkCmdDrawIndirect(cb, ab, sizeof(VkDrawIndirectCommand), 1, sizeof(VkDrawIndirectCommand));  // zero instances
          vkCmdDrawIndirect(cb, ab, 0, 1, sizeof(VkDrawIndirectCommand));
        } else {
          vkCmdDraw(cb, 4 * cells, 1, 0, 0);
        }
      }
      vkCmdEndRendering(cb);
      VkImageMemoryBarrier toSrc = toAtt; toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      toSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
      VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {128, 128, 1}};
      vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
      vkEndCommandBuffer(cb);
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
      CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
      CHECK(vkQueueWaitIdle(q) == VK_SUCCESS);
      int wrong = 0;
      for (uint32_t cell = 0; cell < cells; cell++) {
        uint32_t got = px[(cell / 16 * 8 + 4) * 128 + cell % 16 * 8 + 4];
        if (got != cell + 1) { if (wrong++ < 4) printf("rep %d %s: cell %u reads %u, want %u\n", rep, indirect ? "indirect" : "direct", cell, got, cell + 1); }
      }
      failures += wrong != 0;
      vkResetCommandBuffer(cb, 0);
    }
  }
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
