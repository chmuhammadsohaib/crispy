// SPDX-License-Identifier: MIT
// icbRobustTest [frames] [mode]: indirect-count draws with awkward but valid parameters, checked pixel-exact against a CPU
// model, for comparing GPU-built draws (KK_ICB_DRAWS=1) with the regular path (the HASH line must match between the
// two). Each frame is one command buffer of three render passes on a 256x256 R32_UINT target (1-pixel cells):
//   counts below, above (clamped), at 0 and at UINT32_MAX; padded strides; 16-bit, 32-bit and non-indexed calls;
//   negative vertexOffset; tags in firstInstance's high bits; zero-index / zero-instance draws; draws of 3 instances;
//   a 45000-draw call (several 16384-command executions, a chunk of its own) with a count the GPU writes; enough calls
//   to run past a render pass's ICB slot budget (later calls take the regular path, interleaved with GPU-built ones);
//   later passes that load and overwrite earlier passes' cells (ICB slot reuse across passes).
// Every frame gets fresh buffers in fresh device memory (residency churn), up to 3 frames are in flight, and a frame's
// memory is freed once its fence signals.
// mode: "exact" (default) expects every draw; "limit=N" expects KK_ICB_DRAW_LIMIT=N to drop the GPU-built draws of
// 2^N vertex invocations or more (only pass 2's small calls have such draws, and they stay GPU-built); "ub" adds a call
// with out-of-range firstIndex values that GPU-built draws drop (run it only with KK_ICB_DRAWS=1: the regular path
// reads those indices out of bounds). ICB_TEST_RQ=1 enables ray queries (the driver's ICBs then support ray tracing).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

#define W 256u
#define CELLS (W * W)
#define SLOTS 2048u          // quads in the index buffers
#define BIAS32 100000u       // the 32-bit index buffer's indices are offset by this, vertexOffset takes it back
#define MAX_CALLS 24
#define IN_FLIGHT 3

static VkDevice dev;
static VkPhysicalDevice pd;

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}
typedef struct { VkBuffer b; VkDeviceMemory m; void *map; } Buf;
static Buf buffer(VkDeviceSize size, VkBufferUsageFlags usage) {
  Buf r;
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
  CHECK(vkCreateBuffer(dev, &bci, NULL, &r.b) == VK_SUCCESS);
  VkMemoryRequirements q; vkGetBufferMemoryRequirements(dev, r.b, &q);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = q.size,
                              .memoryTypeIndex = memType(q.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  CHECK(vkAllocateMemory(dev, &mai, NULL, &r.m) == VK_SUCCESS);
  vkBindBufferMemory(dev, r.b, r.m, 0);
  vkMapMemory(dev, r.m, 0, VK_WHOLE_SIZE, 0, &r.map);
  return r;
}
static void freeBuf(Buf *b) { if (b->b) { vkDestroyBuffer(dev, b->b, NULL); vkFreeMemory(dev, b->m, NULL); b->b = VK_NULL_HANDLE; } }
static VkShaderModule shader(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) { printf("FAIL: %s missing\n", path); exit(1); }
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint32_t *code = malloc(n); fread(code, 1, n, f); fclose(f);
  VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = code};
  VkShaderModule m; vkCreateShaderModule(dev, &ci, NULL, &m); free(code); return m;
}
static VkPipeline pipeline(VkPipelineLayout layout, uint32_t nonIndexed) {
  VkSpecializationMapEntry me = {0, 0, 4};
  VkSpecializationInfo spec = {1, &me, 4, &nonIndexed};
  VkPipelineShaderStageCreateInfo st[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader("icbRobustTest.vert.spv"), .pName = "main", .pSpecializationInfo = &spec},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader("icbRobustTest.frag.spv"), .pName = "main"}};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkViewport vp = {0, 0, W, W, 0, 1}; VkRect2D sc = {{0, 0}, {W, W}};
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
  VkPipeline p; CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) == VK_SUCCESS); return p;
}

static uint32_t rng;
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

enum { NONIDX, IDX16, IDX32 };
typedef struct {
  int pass, type, gpuCount, ub;
  uint32_t maxDraws, count, stride, base, step, tag;
  VkDeviceSize argOff, countOff;
} Call;

typedef struct {
  Buf args, counts, idx16, idx32, readback;
  VkImage img; VkDeviceMemory imgMem; VkImageView view;
  VkCommandBuffer cb; VkFence fence;
  uint32_t *expect;
  int frame, busy;
} Frame;

static int limitLog2 = -1, ubMode;

// One frame's calls, their arguments in fr->args and the expected picture
static int buildFrame(Frame *fr, Call *calls) {
  int n = 0;
  uint32_t gpuCountValue = 40000u + rnd() % 4000u;
  #define CALL(...) (calls[n] = (Call){__VA_ARGS__}, n++)
  // pass 0
  CALL(.pass = 0, .type = IDX16, .maxDraws = 1000, .count = 600 + rnd() % 400, .stride = 20);
  CALL(.pass = 0, .type = IDX32, .maxDraws = 3000, .count = 5000, .stride = 32);
  CALL(.pass = 0, .type = NONIDX, .maxDraws = 500, .count = 0, .stride = 16);
  CALL(.pass = 0, .type = NONIDX, .maxDraws = 800, .count = UINT32_MAX, .stride = 16);
  CALL(.pass = 0, .type = IDX16, .maxDraws = 45000, .count = 0, .gpuCount = 1, .stride = 20);
  for (int i = 0; i < 5; i++)   // past the 65536-slot pass budget: some of these take the regular path
    CALL(.pass = 0, .type = i & 1 ? IDX16 : IDX32, .maxDraws = 9000, .count = 9000 - rnd() % 50, .stride = 20);
  CALL(.pass = 0, .type = IDX16, .maxDraws = 64, .count = 64, .stride = 24);
  // pass 1: loads pass 0's picture, reuses its slots
  CALL(.pass = 1, .type = IDX32, .maxDraws = 6000, .count = 6000, .stride = 20);
  CALL(.pass = 1, .type = NONIDX, .maxDraws = 300, .count = 250 + rnd() % 50, .stride = 16);   // has 3-instance draws
  CALL(.pass = 1, .type = IDX16, .maxDraws = 200, .count = 200, .stride = 20);                // has 3-instance draws
  if (ubMode) CALL(.pass = 1, .type = IDX16, .maxDraws = 100, .count = 100, .stride = 20, .ub = 1);
  // pass 2: small calls of every kind again
  CALL(.pass = 2, .type = NONIDX, .maxDraws = 128, .count = 100, .stride = 20);
  CALL(.pass = 2, .type = IDX32, .maxDraws = 16385, .count = 16385, .stride = 20);   // one past an execution's limit
  CALL(.pass = 2, .type = IDX16, .maxDraws = 1, .count = 1, .stride = 20);
  #undef CALL

  uint8_t *args = fr->args.map; uint32_t *counts = fr->counts.map;
  VkDeviceSize off = 0;
  memset(fr->expect, 0, CELLS * 4);
  for (int c = 0; c < n; c++) {
    Call *k = &calls[c];
    k->tag = 1 + c + (c == n - 2 ? 200 : 0);   // one call with a big tag
    k->base = rnd() % CELLS;
    k->step = (rnd() % 4000u) * 2u + 1u;       // odd: a call never repeats a cell
    k->argOff = off; off += (VkDeviceSize)k->maxDraws * k->stride; off = (off + 63) & ~63ull;
    k->countOff = 4u * c;
    counts[c] = k->gpuCount ? 0u : k->count;
    if (k->gpuCount) k->count = gpuCountValue;
    uint32_t draws = k->count < k->maxDraws ? k->count : k->maxDraws;
    for (uint32_t i = 0; i < k->maxDraws; i++) {
      uint32_t cell = (k->base + i * k->step) % CELLS;
      uint32_t inst = 1;
      if (k->pass == 1 && k->type != IDX32 && i % 5 == 0 && cell < CELLS - 2) inst = 3;
      if (k->type == NONIDX && i % 7 == 3) inst = 0;
      uint32_t first = (k->tag << 16) | cell;
      uint32_t verts = 6;
      if (k->type == NONIDX) {
        if (i % 11 == 5) verts = 0;
        VkDrawIndirectCommand d = {verts, inst, 6u * cell, first};
        memcpy(args + k->argOff + (VkDeviceSize)i * k->stride, &d, sizeof(d));
      } else {
        uint32_t slot = (cell * 7u + i) % SLOTS;
        uint32_t bias = k->type == IDX32 ? BIAS32 : 0u;
        if (k->type == IDX16 && i % 13 == 6) verts = 0;
        uint32_t firstIndex = 6u * slot;
        if (k->ub) firstIndex = 6u * SLOTS + 6u * (i % 3) + (i % 2 ? 1000000u : 0u);   // past the bound range
        VkDrawIndexedIndirectCommand d = {verts, inst, firstIndex, (int32_t)(4u * cell) - (int32_t)(4u * slot) - (int32_t)bias, first};
        memcpy(args + k->argOff + (VkDeviceSize)i * k->stride, &d, sizeof(d));
      }
      // Draws past the count stay in memory (garbage-looking but never drawn); the model skips them
      if (i >= draws || verts == 0 || inst == 0 || k->ub) continue;
      if (limitLog2 >= 0 && k->pass == 1 && (((uint64_t)verts * inst) >> limitLog2) != 0) continue;
      for (uint32_t j = 0; j < inst; j++) fr->expect[cell + j] = k->tag * 65536u + cell + j + 1u;
    }
    // Records past maxDraws within the stride padding: poison
    if (k->stride > 20) for (uint32_t i = 0; i < k->maxDraws; i++) memset(args + k->argOff + (VkDeviceSize)i * k->stride + 20, 0xee, k->stride - 20);
  }
  return n;
}

static uint32_t fnv(const uint32_t *p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
  return h;
}

int main(int argc, char **argv) {
  int frames = argc > 1 ? atoi(argv[1]) : 12;
  const char *mode = argc > 2 ? argv[2] : "exact";
  if (!strncmp(mode, "limit=", 6)) limitLog2 = atoi(mode + 6);
  ubMode = !strcmp(mode, "ub");
  setvbuf(stdout, NULL, _IONBF, 0);

  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  const char *iext[] = {"VK_KHR_portability_enumeration"};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
    .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, .enabledExtensionCount = 1, .ppEnabledExtensionNames = iext};
  VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS);
  uint32_t np = 1; vkEnumeratePhysicalDevices(inst, &np, &pd);
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13, .drawIndirectCount = VK_TRUE};
  VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12, .shaderDrawParameters = VK_TRUE};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
  f2.features.drawIndirectFirstInstance = VK_TRUE;
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
  // ICB_TEST_RQ=1: ray queries enabled, as DOOM: The Dark Ages has them, so the driver's ICBs support ray tracing
  const char *rqExt[] = {"VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_deferred_host_operations"};
  VkPhysicalDeviceRayQueryFeaturesKHR rqf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, .rayQuery = VK_TRUE};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR asf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &rqf, .accelerationStructure = VK_TRUE};
  if (getenv("ICB_TEST_RQ") && atoi(getenv("ICB_TEST_RQ"))) {
    f13.pNext = &asf; f12.bufferDeviceAddress = VK_TRUE;
    dci.enabledExtensionCount = 3; dci.ppEnabledExtensionNames = rqExt;
    printf("ray queries enabled\n");
  }
  CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  VkPipelineLayout layout; vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkPipeline pIdx = pipeline(layout, 0), pFlat = pipeline(layout, 1);
  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; vkCreateCommandPool(dev, &cpci, NULL, &pool);

  Frame fr[IN_FLIGHT]; memset(fr, 0, sizeof(fr));
  for (int s = 0; s < IN_FLIGHT; s++) {
    VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
      .extent = {W, W, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    vkCreateImage(dev, &imci, NULL, &fr[s].img);
    VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, fr[s].img, &r);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    vkAllocateMemory(dev, &mai, NULL, &fr[s].imgMem); vkBindImageMemory(dev, fr[s].img, fr[s].imgMem, 0);
    VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = fr[s].img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = VK_FORMAT_R32_UINT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCreateImageView(dev, &ivci, NULL, &fr[s].view);
    fr[s].readback = buffer(CELLS * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
    vkAllocateCommandBuffers(dev, &cbai, &fr[s].cb);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(dev, &fci, NULL, &fr[s].fence);
    fr[s].expect = malloc(CELLS * 4);
  }

  int failures = 0;
  uint32_t total = 2166136261u;
  // Checks a finished frame, then frees its per-frame memory
  #define RETIRE(F) do { \
    Frame *f_ = (F); \
    CHECK(vkWaitForFences(dev, 1, &f_->fence, VK_TRUE, 20000000000ull) == VK_SUCCESS); \
    const uint32_t *px = f_->readback.map; int wrong = 0; \
    for (uint32_t c_ = 0; c_ < CELLS; c_++) \
      if (px[c_] != f_->expect[c_] && wrong++ < 6) \
        printf("frame %d cell %u: 0x%x, want 0x%x\n", f_->frame, c_, px[c_], f_->expect[c_]); \
    uint32_t h_ = fnv(px, CELLS); total = (total ^ h_) * 16777619u; \
    printf("frame %d: %s, hash %08x%s\n", f_->frame, wrong ? "WRONG" : "ok", h_, wrong ? "" : ""); \
    if (wrong) { printf("frame %d: %d wrong cells\n", f_->frame, wrong); failures++; } \
    freeBuf(&f_->args); freeBuf(&f_->counts); freeBuf(&f_->idx16); freeBuf(&f_->idx32); \
    vkResetFences(dev, 1, &f_->fence); vkResetCommandBuffer(f_->cb, 0); f_->busy = 0; \
  } while (0)

  for (int frame = 0; frame < frames; frame++) {
    Frame *f = &fr[frame % IN_FLIGHT];
    if (f->busy) RETIRE(f);
    f->frame = frame; rng = 0x1234567u + frame * 7919u;
    // Fresh memory every frame, sized a little differently each time
    f->args = buffer((4u << 20) + (rnd() % 64u) * 4096u, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
    f->counts = buffer(256, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    f->idx16 = buffer(SLOTS * 6 * 2, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    f->idx32 = buffer(SLOTS * 6 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    static const uint32_t quad[6] = {0, 1, 2, 2, 1, 3};
    for (uint32_t s = 0; s < SLOTS; s++)
      for (int k = 0; k < 6; k++) {
        ((uint16_t *)f->idx16.map)[s * 6 + k] = (uint16_t)(4u * s + quad[k]);
        ((uint32_t *)f->idx32.map)[s * 6 + k] = 4u * s + quad[k] + BIAS32;
      }
    Call calls[MAX_CALLS];
    int n = buildFrame(f, calls);

    VkCommandBuffer cb = f->cb;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    for (int c = 0; c < n; c++)
      if (calls[c].gpuCount) vkCmdUpdateBuffer(cb, f->counts.b, calls[c].countOff, 4, &calls[c].count);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
    VkImageMemoryBarrier toAtt = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = f->img,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 1, &mb, 0, NULL, 1, &toAtt);
    int c = 0;
    for (int pass = 0; pass < 3; pass++) {
      VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = f->view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = pass ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo rinfo = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W, W}}, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &att};
      vkCmdBeginRendering(cb, &rinfo);
      for (; c < n && calls[c].pass == pass; c++) {
        Call *k = &calls[c];
        if (k->type == NONIDX) {
          vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pFlat);
          vkCmdDrawIndirectCount(cb, f->args.b, k->argOff, f->counts.b, k->countOff, k->maxDraws, k->stride);
        } else {
          vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pIdx);
          if (k->type == IDX16) vkCmdBindIndexBuffer(cb, f->idx16.b, 0, VK_INDEX_TYPE_UINT16);
          else vkCmdBindIndexBuffer(cb, f->idx32.b, 0, VK_INDEX_TYPE_UINT32);
          vkCmdDrawIndexedIndirectCount(cb, f->args.b, k->argOff, f->counts.b, k->countOff, k->maxDraws, k->stride);
        }
      }
      vkCmdEndRendering(cb);
      if (pass < 2) {
        VkImageMemoryBarrier rw = toAtt; rw.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        rw.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        rw.oldLayout = rw.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &rw);
      }
    }
    VkImageMemoryBarrier toSrc = toAtt; toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toSrc.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, W, 1}};
    vkCmdCopyImageToBuffer(cb, f->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f->readback.b, 1, &copy);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(q, 1, &si, f->fence) == VK_SUCCESS);
    f->busy = 1;
  }
  for (int i = 0; i < frames + IN_FLIGHT; i++)
    if (fr[i % IN_FLIGHT].busy && fr[i % IN_FLIGHT].frame == i) RETIRE(&fr[i % IN_FLIGHT]);
  CHECK(vkDeviceWaitIdle(dev) == VK_SUCCESS);
  // Teardown, so the driver's exit reports (KK_ICB_LOG, KK_ICB_DEBUG) print
  for (int s = 0; s < IN_FLIGHT; s++) {
    freeBuf(&fr[s].readback); vkDestroyFence(dev, fr[s].fence, NULL); vkDestroyImageView(dev, fr[s].view, NULL);
    vkDestroyImage(dev, fr[s].img, NULL); vkFreeMemory(dev, fr[s].imgMem, NULL); free(fr[s].expect);
  }
  vkDestroyCommandPool(dev, pool, NULL);
  vkDestroyPipeline(dev, pIdx, NULL); vkDestroyPipeline(dev, pFlat, NULL); vkDestroyPipelineLayout(dev, layout, NULL);
  vkDestroyDevice(dev, NULL);
  printf("HASH %08x (%d frames, mode %s)\n", total, frames, mode);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
