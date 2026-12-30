// SPDX-License-Identifier: MIT
// visSplitTest: occlusion queries across a Metal render encoder split inside one Vulkan render pass. Crispier ends
// the render encoder for compute work mid-pass (vkCmdDrawIndirectCount patches its arguments on the GPU, conditional
// rendering predicates every draw) and starts a new one that loads the attachments; all passes share one device-wide
// visibility buffer, and a new encoder must not clear counts written before it. Each case renders 100x100 rectangles
// into a 256x256 target (1 sample) inside one dynamic-rendering pass and checks the query against the pixel count:
//   a  quad, split (indirect count 0, draws nothing), EndQuery: 10000
//   b  quad, split, second quad: 20000
//   c  quad, no split: 10000 (control); c2 two quads, no split: 20000 (control)
//   d  query 0 around a quad ended before the split, query 1 begun after it around a quad; then a second command
//      buffer (own submit) counts a third quad in query 2: query 0 and 1 must keep 10000 after both
//   e  "a" with a non-precise query: nonzero
//   f  "a" with the split coming from a zero-area draw under conditional rendering (predicate 1): 10000;
//      f2 the conditional draw is a second quad: 20000 (needs VK_EXT_conditional_rendering)
// With KK_ICB_DRAWS=1 indirect-count draws may not split the encoder, so "a", "b", "d" and "e" can pass without
// testing anything. GPU test: run from this directory, no argument needed (an argument repeats the cases N times).
//          clang -arch x86_64 -O2 -I/usr/local/include visSplitTest.c -L/usr/local/lib -lvulkan \
//            -Wl,-rpath,/usr/local/lib -o visSplitTest_x86
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
#define SIZE 256u
static int failures;
static VkDevice dev;
static VkPhysicalDevice pd;
static VkQueue q;
static VkCommandPool cmdPool;
static VkPipelineLayout layout;
static VkPipeline pipe;
static VkImage img;
static VkImageView view;
static VkBuffer readback, args, countBuf, condBuf;
static uint8_t *px;
static VkQueryPool queries;
static PFN_vkCmdBeginConditionalRenderingEXT beginCond;
static PFN_vkCmdEndConditionalRenderingEXT endCond;

// The rectangles: x, y, width, height in pixels, none overlapping
static const float rectA[4] = {16, 16, 100, 100}, rectB[4] = {140, 16, 100, 100}, rectC[4] = {16, 140, 100, 100},
                   rectEmpty[4] = {140, 140, 0, 0};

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
static VkPipeline pipeline(void) {
  VkPipelineShaderStageCreateInfo st[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader("visSplitTest.vert.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader("visSplitTest.frag.spv"), .pName = "main"}};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
  VkViewport vp = {0, 0, SIZE, SIZE, 0, 1}; VkRect2D sc = {{0, 0}, {SIZE, SIZE}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
  VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
  VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
    .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
    .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = layout};
  VkPipeline p; return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

// Recording helpers
static void quad(VkCommandBuffer cb, const float rect[4]) {
  vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rect);
  vkCmdDraw(cb, 4, 1, 0, 0);
}
// Ends the Metal render encoder: the count is patched by a compute dispatch (count 0, so nothing is drawn)
static void split(VkCommandBuffer cb) {
  vkCmdDrawIndirectCount(cb, args, 0, countBuf, 0, 1, sizeof(VkDrawIndirectCommand));
}
// Ends it too: conditional rendering predicates the draw with a compute dispatch (predicate 1, so it runs)
static void condQuad(VkCommandBuffer cb, const float rect[4]) {
  VkConditionalRenderingBeginInfoEXT cri = {VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, .buffer = condBuf};
  beginCond(cb, &cri);
  quad(cb, rect);
  endCond(cb);
}
static VkCommandBuffer beginCmd(uint32_t firstQuery, uint32_t queryCount) {
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool, .commandBufferCount = 1};
  VkCommandBuffer cb; vkAllocateCommandBuffers(dev, &cbai, &cb);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  vkBeginCommandBuffer(cb, &bi);
  if (queryCount) vkCmdResetQueryPool(cb, queries, firstQuery, queryCount);
  VkImageMemoryBarrier toAtt = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = img,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &toAtt);
  VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
  VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {SIZE, SIZE}}, .layerCount = 1,
    .colorAttachmentCount = 1, .pColorAttachments = &att};
  vkCmdBeginRendering(cb, &rinfo);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
  return cb;
}
// Ends the pass, copies the target out, submits and waits; returns the number of lit pixels
static int endCmd(VkCommandBuffer cb) {
  vkCmdEndRendering(cb);
  VkImageMemoryBarrier toSrc = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
  VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {SIZE, SIZE, 1}};
  vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
  vkEndCommandBuffer(cb);
  memset(px, 0x55, SIZE * SIZE * 4);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  if (vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(q) != VK_SUCCESS) {
    printf("FAIL: submit or wait failed\n");
    exit(1);
  }
  vkFreeCommandBuffers(dev, cmdPool, 1, &cb);
  int lit = 0;
  for (uint32_t i = 0; i < SIZE * SIZE; i++) lit += px[i * 4] != 0;
  return lit;
}
static uint64_t result(uint32_t query) {
  uint64_t v = 0;
  VkResult r = vkGetQueryPoolResults(dev, queries, query, 1, sizeof(v), &v, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
  if (r != VK_SUCCESS) { printf("  query %u: vkGetQueryPoolResults %d\n", query, r); return UINT64_MAX; }
  return v;
}
// Exact: got == want; otherwise any nonzero count passes (boolean queries)
static void report(const char *name, const char *what, uint64_t got, uint64_t want, bool exact, int lit) {
  bool ok = exact ? got == want : got != 0 && got != UINT64_MAX;
  printf("%-3s %-62s %s: samples %llu, want %s%llu, pixels %d\n", name, what, ok ? "PASS" : "FAIL",
         (unsigned long long)got, exact ? "" : "nonzero, e.g. ", (unsigned long long)want, lit);
  failures += !ok;
}

// One query around the recorded draws; the draws are picked by the case letter
static void singleCase(const char *name, const char *what, VkQueryControlFlags flags, uint64_t want) {
  VkCommandBuffer cb = beginCmd(0, 1);
  vkCmdBeginQuery(cb, queries, 0, flags);
  quad(cb, rectA);
  if (!strcmp(name, "a") || !strcmp(name, "e")) split(cb);
  if (!strcmp(name, "b")) { split(cb); quad(cb, rectB); }
  if (!strcmp(name, "c2")) quad(cb, rectB);
  if (!strcmp(name, "f")) condQuad(cb, rectEmpty);
  if (!strcmp(name, "f2")) condQuad(cb, rectB);
  vkCmdEndQuery(cb, queries, 0);
  int lit = endCmd(cb);
  report(name, what, result(0), want, flags & VK_QUERY_CONTROL_PRECISE_BIT, lit);
}

// Query 0 ends before the split, query 1 starts after it; a later command buffer uses query 2
static void slotsCase(void) {
  VkCommandBuffer cb = beginCmd(0, 3);
  vkCmdBeginQuery(cb, queries, 0, VK_QUERY_CONTROL_PRECISE_BIT);
  quad(cb, rectA);
  vkCmdEndQuery(cb, queries, 0);
  split(cb);
  vkCmdBeginQuery(cb, queries, 1, VK_QUERY_CONTROL_PRECISE_BIT);
  quad(cb, rectB);
  vkCmdEndQuery(cb, queries, 1);
  int lit = endCmd(cb);
  report("d", "query 0 (ended before the split), after its command buffer", result(0), 10000, true, lit);
  report("d", "query 1 (begun after the split), after its command buffer", result(1), 10000, true, lit);

  cb = beginCmd(0, 0);
  vkCmdBeginQuery(cb, queries, 2, VK_QUERY_CONTROL_PRECISE_BIT);
  quad(cb, rectC);
  vkCmdEndQuery(cb, queries, 2);
  lit = endCmd(cb);
  report("d", "query 0, after a second command buffer counted query 2", result(0), 10000, true, lit);
  report("d", "query 1, after a second command buffer counted query 2", result(1), 10000, true, lit);
  report("d", "query 2 (second command buffer, one quad)", result(2), 10000, true, lit);
}

int main(int argc, char **argv) {
  int repeat = argc > 1 ? atoi(argv[1]) : 1;
  const char *icb = getenv("KK_ICB_DRAWS");
  if (icb && *icb && strcmp(icb, "0") && strcmp(icb, "false"))
    printf("note: KK_ICB_DRAWS=%s, indirect-count draws may not split the render encoder\n", icb);
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  const char *iext[] = {"VK_KHR_portability_enumeration"};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
    .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, .enabledExtensionCount = 1, .ppEnabledExtensionNames = iext};
  VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS);
  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
  CHECK(n == 1);
  VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
  printf("device: %s\n", props.deviceName);

  // Conditional rendering is optional: "f" and "f2" are skipped without it
  bool hasCond = false;
  uint32_t extCount = 0; vkEnumerateDeviceExtensionProperties(pd, NULL, &extCount, NULL);
  VkExtensionProperties *exts = calloc(extCount, sizeof(*exts));
  vkEnumerateDeviceExtensionProperties(pd, NULL, &extCount, exts);
  for (uint32_t i = 0; i < extCount; i++) hasCond |= !strcmp(exts[i].extensionName, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME);
  free(exts);
  VkPhysicalDeviceConditionalRenderingFeaturesEXT condF = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT};
  VkPhysicalDeviceFeatures2 have = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = hasCond ? &condF : NULL};
  vkGetPhysicalDeviceFeatures2(pd, &have);
  CHECK(have.features.occlusionQueryPrecise);
  hasCond = hasCond && condF.conditionalRendering;

  VkPhysicalDeviceConditionalRenderingFeaturesEXT condOn = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT, .conditionalRendering = VK_TRUE};
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = hasCond ? &condOn : NULL, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13, .drawIndirectCount = VK_TRUE};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12, .features.occlusionQueryPrecise = VK_TRUE};
  const char *dext[] = {VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME};
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
    .enabledExtensionCount = hasCond ? 1 : 0, .ppEnabledExtensionNames = dext};
  CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  vkGetDeviceQueue(dev, 0, 0, &q);
  if (hasCond) {
    beginCond = (PFN_vkCmdBeginConditionalRenderingEXT)vkGetDeviceProcAddr(dev, "vkCmdBeginConditionalRenderingEXT");
    endCond = (PFN_vkCmdEndConditionalRenderingEXT)vkGetDeviceProcAddr(dev, "vkCmdEndConditionalRenderingEXT");
    hasCond = beginCond && endCond;
  }

  VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  CHECK((pipe = pipeline()) != VK_NULL_HANDLE);

  // Indirect arguments for one full quad; the count buffer says 0 of them run
  VkDrawIndirectCommand *cmdArgs; args = buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&cmdArgs);
  *cmdArgs = (VkDrawIndirectCommand){4, 1, 0, 0};
  uint32_t *count; countBuf = buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&count);
  *count = 0;
  uint32_t *pred; condBuf = buffer(64, hasCond ? VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT : VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&pred);
  *pred = 1;

  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
    .extent = {SIZE, SIZE, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  CHECK(vkCreateImage(dev, &imci, NULL, &img) == VK_SUCCESS);
  VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, img, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  VkDeviceMemory im; vkAllocateMemory(dev, &mai, NULL, &im); vkBindImageMemory(dev, img, im, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  CHECK(vkCreateImageView(dev, &ivci, NULL, &view) == VK_SUCCESS);
  readback = buffer(SIZE * SIZE * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&px);

  VkQueryPoolCreateInfo qpci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 4};
  CHECK(vkCreateQueryPool(dev, &qpci, NULL, &queries) == VK_SUCCESS);
  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  CHECK(vkCreateCommandPool(dev, &cpci, NULL, &cmdPool) == VK_SUCCESS);

  const VkQueryControlFlags precise = VK_QUERY_CONTROL_PRECISE_BIT;
  for (int rep = 0; rep < repeat; rep++) {
    singleCase("c", "control: one quad, no split", precise, 10000);
    singleCase("c2", "control: two quads, no split", precise, 20000);
    singleCase("a", "quad, split (indirect count 0)", precise, 10000);
    singleCase("b", "quad, split, second quad", precise, 20000);
    slotsCase();
    singleCase("e", "quad, split, non-precise query", 0, 10000);
    if (hasCond) {
      singleCase("f", "quad, split by a conditional zero-area draw (predicate 1)", precise, 10000);
      singleCase("f2", "quad, split by a conditional second quad (predicate 1)", precise, 20000);
    } else {
      printf("f   skipped: no VK_EXT_conditional_rendering\n");
    }
  }
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
