// SPDX-License-Identifier: MIT
// mergePassTest: renderings that follow each other on the same attachments (KK_MERGE_PASSES=1 lets the second go on in
// the first one's Metal render encoder) must give what separate passes give. A 64x64 R32_UINT target A and a second
// target B, cleared to 7; each case draws grid cells (cell c gets the value c + 1) in renderings that end and begin
// again, with a copy, a barrier, another target, a clear or the command buffer's end between them, and reads the
// targets back. Run with KK_MERGE_PASSES=0 and =1: every case must pass in both; KK_RT_STATS=1 shows "merged N".
//   run from this directory (drawCountTestFlat.vert.spv, flat.frag.spv)
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define S 64u
static VkDevice dev;
static VkPhysicalDevice pd;
static VkQueue q;
static VkCommandBuffer cb;
static int failures;

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}
static VkBuffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
  VkBuffer b; CHECK(vkCreateBuffer(dev, &bci, NULL, &b) == VK_SUCCESS);
  VkMemoryRequirements r; vkGetBufferMemoryRequirements(dev, b, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
    .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  VkDeviceMemory m; CHECK(vkAllocateMemory(dev, &mai, NULL, &m) == VK_SUCCESS);
  vkBindBufferMemory(dev, b, m, 0);
  if (map) vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map);
  return b;
}
static VkShaderModule shader(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) { printf("FAIL: %s missing\n", path); exit(1); }
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint32_t *code = malloc(n); CHECK(fread(code, 1, n, f) == (size_t)n); fclose(f);
  VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = code};
  VkShaderModule m; CHECK(vkCreateShaderModule(dev, &ci, NULL, &m) == VK_SUCCESS); free(code); return m;
}

struct image { VkImage img; VkImageView view; };
static struct image image(uint32_t layers) {
  struct image r;
  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
    .extent = {S, S, 1}, .mipLevels = 1, .arrayLayers = layers, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
  CHECK(vkCreateImage(dev, &imci, NULL, &r.img) == VK_SUCCESS);
  VkMemoryRequirements req; vkGetImageMemoryRequirements(dev, r.img, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
    .memoryTypeIndex = memType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  VkDeviceMemory m; CHECK(vkAllocateMemory(dev, &mai, NULL, &m) == VK_SUCCESS);
  vkBindImageMemory(dev, r.img, m, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = r.img,
    .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
  CHECK(vkCreateImageView(dev, &ivci, NULL, &r.view) == VK_SUCCESS);
  return r;
}

static void begin(void) {
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  CHECK(vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS);
}
static void submit(void) {
  CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(q) == VK_SUCCESS);
}
static void toGeneral(VkImage img, uint32_t layers) {
  VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0,
                       NULL, 1, &b);
}
// A barrier makes the attachments visible to the copy (outside the rendering)
static void readback(VkImage img, uint32_t layers, VkBuffer rb) {
  VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL,
                       0, NULL);
  VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers}, .imageExtent = {S, S, 1}};
  vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, rb, 1, &copy);
}
static VkRenderingAttachmentInfo att(VkImageView v, bool clear, uint32_t value) {
  return (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
    .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue.color.uint32 = {value}};
}
// Every pixel of layer `layer` is want, except those of cell 0 (8x8 at the origin) when cell0 != ~0u, which are cell0
static void expect(const char *what, const uint32_t *px, uint32_t layer, uint32_t want, uint32_t cell0) {
  int wrong = 0;
  for (uint32_t y = 0; y < S; y++)
    for (uint32_t x = 0; x < S; x++) {
      const bool in0 = x < S / 8 && y < S / 8;
      if (in0 && cell0 == ~0u - 1u) continue;  // cell 0 drawn by a fan: only part of it is covered
      const uint32_t exp = in0 && cell0 != ~0u ? cell0 : want;
      const uint32_t got = px[layer * S * S + y * S + x];
      if (got != exp && wrong++ < 4) printf("  %s: layer %u (%u,%u) = %u, want %u\n", what, layer, x, y, got, exp);
    }
  printf("%-4s %s\n", what, wrong ? "FAIL" : "PASS");
  failures += wrong != 0;
}


static int cmp(const void *a, const void *b) {
  const double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
  (void)argc; (void)argv;
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  const char *iext[] = {"VK_KHR_portability_enumeration"};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
    .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, .enabledExtensionCount = 1, .ppEnabledExtensionNames = iext};
  VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS);
  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13,
    .drawIndirectCount = VK_TRUE};
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1,
    .pQueueCreateInfos = &qci};
  CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  vkGetDeviceQueue(dev, 0, 0, &q);

  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  VkPipelineLayout layout; vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkPipelineShaderStageCreateInfo st[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
     .module = shader("drawCountTestFlat.vert.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
     .module = shader("flat.frag.spv"), .pName = "main"}};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
  VkViewport vp = {0, 0, (float)S, (float)S, 0, 1}; VkRect2D sc = {{0, 0}, {S, S}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
    .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
    .pAttachments = &cba};
  VkFormat fmt = VK_FORMAT_R32_UINT;
  VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
    .pColorAttachmentFormats = &fmt};
  VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
    .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
    .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = layout};
  VkPipeline pipe; CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &pipe) == VK_SUCCESS);

  uint32_t *args; VkBuffer ab = buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&args);
  args[0] = 4; args[1] = 1; args[2] = 0; args[3] = 0; args[8] = 1;
  VkBuffer scratch = buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, NULL);
  struct image a = image(1);
  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; vkCreateCommandPool(dev, &cpci, NULL, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
  CHECK(vkAllocateCommandBuffers(dev, &cbai, &cb) == VK_SUCCESS);
  begin(); toGeneral(a.img, 1); submit();

  struct image b = image(1);
  uint32_t *pa, *pb, *pm;
  VkBuffer rba = buffer(S * S * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&pa);
  VkBuffer rbb = buffer(S * S * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&pb);
  VkBuffer rbm = buffer(S * S * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&pm);
  begin(); toGeneral(b.img, 1); submit();
#define BEGIN_R(view, clear, value) do { VkRenderingAttachmentInfo ca_ = att(view, clear, value); \
    VkRenderingInfo info_ = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {S, S}}, .layerCount = 1, \
      .colorAttachmentCount = 1, .pColorAttachments = &ca_}; \
    vkCmdBeginRendering(cb, &info_); vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); } while (0)
#define CELL(c) vkCmdDraw(cb, 4, 1, 4 * (c), (c))
#define END_R() vkCmdEndRendering(cb)
#define CLEAR_BOTH() do { BEGIN_R(a.view, true, 7); END_R(); BEGIN_R(b.view, true, 7); END_R(); } while (0)
  // want[c]: 0 = the cleared value 7, else the value of the cell
#define CHECK_CELLS(what, px, ...) do { const uint32_t want_[64] = {__VA_ARGS__}; int wrong_ = 0; \
    for (uint32_t y = 0; y < S; y++) for (uint32_t x = 0; x < S; x++) { \
      const uint32_t c_ = (y / (S / 8)) * 8 + x / (S / 8), exp_ = want_[c_] ? want_[c_] : 7u; \
      if ((px)[y * S + x] != exp_ && wrong_++ < 3) printf("  %s: (%u,%u) = %u, want %u\n", what, x, y, (px)[y * S + x], exp_); } \
    printf("%-58s %s\n", what, wrong_ ? "FAIL" : "PASS"); failures += wrong_ != 0; } while (0)
  const VkMemoryBarrier w2r = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
  const VkMemoryBarrier r2r = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT,
    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};

  // a: two renderings of A, the second loads
  begin(); CLEAR_BOTH(); BEGIN_R(a.view, false, 0); CELL(0); END_R(); BEGIN_R(a.view, false, 0); CELL(1); END_R();
  readback(a.img, 1, rba); submit();
  CHECK_CELLS("a  two renderings in a row", pa, 1, 2);
  // b: five in a row, with barriers that need no restart between them
  begin(); CLEAR_BOTH();
  for (uint32_t i = 0; i < 5; i++) {
    BEGIN_R(a.view, false, 0); CELL(i + 8); END_R();
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &r2r, 0, NULL, 0, NULL);
  }
  readback(a.img, 1, rba); submit();
  CHECK_CELLS("b  five in a row, read-to-write barriers between", pa, 0, 0, 0, 0, 0, 0, 0, 0, 9, 10, 11, 12, 13);
  // c: a copy of the target between the two reads what the first drew
  begin(); CLEAR_BOTH(); BEGIN_R(a.view, false, 0); CELL(2); END_R(); readback(a.img, 1, rbm);
  BEGIN_R(a.view, false, 0); CELL(3); END_R(); readback(a.img, 1, rba); submit();
  CHECK_CELLS("c  copy between: the copy", pm, 0, 0, 3);
  CHECK_CELLS("c  copy between: the end", pa, 0, 0, 3, 4);
  // d: a write-to-read barrier between the two
  begin(); CLEAR_BOTH(); BEGIN_R(a.view, false, 0); CELL(4); END_R();
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &w2r, 0, NULL, 0, NULL);
  BEGIN_R(a.view, false, 0); CELL(5); END_R(); readback(a.img, 1, rba); submit();
  CHECK_CELLS("d  write-to-read barrier between", pa, 0, 0, 0, 0, 5, 6);
  // e: another target between two renderings of A
  begin(); CLEAR_BOTH(); BEGIN_R(a.view, false, 0); CELL(6); END_R(); BEGIN_R(b.view, false, 0); CELL(7); END_R();
  BEGIN_R(a.view, false, 0); CELL(16); END_R(); readback(a.img, 1, rba); readback(b.img, 1, rbb); submit();
  CHECK_CELLS("e  another target between: A", pa, 0, 0, 0, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 17);
  CHECK_CELLS("e  another target between: B", pb, 0, 0, 0, 0, 0, 0, 0, 8);
  // f: the second rendering clears
  begin(); CLEAR_BOTH(); BEGIN_R(a.view, false, 0); CELL(0); END_R(); BEGIN_R(a.view, true, 7); CELL(1); END_R();
  readback(a.img, 1, rba); submit();
  CHECK_CELLS("f  the second clears", pa, 0, 2);
  // g: the command buffer ends after the rendering; the next command buffer goes on and reads back
  begin(); CLEAR_BOTH(); BEGIN_R(a.view, false, 0); CELL(9); END_R(); submit();
  begin(); BEGIN_R(a.view, false, 0); CELL(10); END_R(); readback(a.img, 1, rba); submit();
  CHECK_CELLS("g  across two command buffers", pa, 0, 0, 0, 0, 0, 0, 0, 0, 0, 10, 11);
  // h: a buffer fill (compute work) between the two, and a rendering without draws between two with
  begin(); CLEAR_BOTH(); BEGIN_R(a.view, false, 0); CELL(20); END_R(); vkCmdFillBuffer(cb, scratch, 0, 64, 5);
  BEGIN_R(a.view, false, 0); END_R(); BEGIN_R(a.view, false, 0); CELL(21); END_R(); readback(a.img, 1, rba); submit();
  CHECK_CELLS("h  compute work and an empty rendering between", pa, [20] = 21, [21] = 22);
  // i: 200 renderings in a row, each one cell (cells repeat)
  begin(); CLEAR_BOTH(); for (uint32_t i = 0; i < 200; i++) { BEGIN_R(a.view, false, 0); CELL(32 + i % 16); END_R(); }
  readback(a.img, 1, rba); submit();
  CHECK_CELLS("i  200 in a row", pa, [32] = 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48);
  (void)args; (void)ab; (void)cmp;
  printf(failures ? "FAILED: %d\n" : "PASS: 0 failures\n", failures);
  return failures != 0;
}
