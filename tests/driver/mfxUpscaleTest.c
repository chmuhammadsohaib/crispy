// SPDX-License-Identifier: MIT
// mfxUpscaleTest: Stage 1 of the MetalFX plan. Renders an analytic scene at 256x256 with DLSS-style jitter and
// motion vectors (mfxUpscaleScene.comp), upscales it to 512x512 through the private NVX channel
// (vkCmdCuLaunchKernelNVX, see kk_mfx_channel.h) and compares the result with the exact scene at output resolution
// and with a bilinear upscale. Run from this directory.
//   ./mfxUpscaleTest          static and moving scene with the driver's default sign mapping; exit 1 on failure
//   ./mfxUpscaleTest sweep [jx,jy,mx,my ...]   tries DLSS -> MetalFX mappings (KK_MFX_SIGNS) and prints the errors
//   ./mfxUpscaleTest nan      NaN/Inf in color and motion (the input sanitizing pass, KK_MFX_SANITIZE): no black holes,
//                             and the same output as the frame with those pixels set to what they should become
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "kk_mfx_channel.h"

// -DRENDER_SIZE=1390 -DOUTPUT_SIZE=2780 builds the bench at a game's pixel counts (1728x1117 -> 3456x2234)
#ifndef RENDER_SIZE
#define RENDER_SIZE 256
#define OUTPUT_SIZE 512
#endif
enum { renderSize = RENDER_SIZE, outputSize = OUTPUT_SIZE, frameCount = 48 };
// bench mode: each frame's time from vkQueueSubmit to vkQueueWaitIdle (ms), 0 = off
static int benchOn;
static double benchMs[1024];

static int failures;
static int frames = frameCount;
// nan mode: what runSceneWith writes into its inputs after the scene, every frame (injectBad), and its last output
enum { injectNone, injectColor, injectColorReference, injectMotion };
static int inject;
static _Float16 lastOutput[outputSize * outputSize * 4];
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

typedef struct {
  VkInstance instance;
  VkPhysicalDevice pd;
  VkDevice dev;
  VkQueue queue;
  VkCommandPool pool;
} Context;

typedef struct {
  VkImage image;
  VkDeviceMemory mem;
  VkImageView view;
} Image;

static uint32_t memoryType(Context *ctx, uint32_t bits, VkMemoryPropertyFlags flags) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(ctx->pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags)
      return i;
  return 0;
}

static Image makeImage(Context *ctx, VkFormat format, uint32_t size, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
  Image img = {0};
  VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                           .extent = {size, size, 1}, .mipLevels = 1, .arrayLayers = 1,
                           .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
  CHECK(vkCreateImage(ctx->dev, &ici, NULL, &img.image) == VK_SUCCESS);
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(ctx->dev, img.image, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = memoryType(ctx, req.memoryTypeBits, 0)};
  vkAllocateMemory(ctx->dev, &mai, NULL, &img.mem);
  vkBindImageMemory(ctx->dev, img.image, img.mem, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img.image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                .subresourceRange = {aspect, 0, 1, 0, 1}};
  CHECK(vkCreateImageView(ctx->dev, &ivci, NULL, &img.view) == VK_SUCCESS);
  return img;
}

static void destroyImage(Context *ctx, Image *img) {
  vkDestroyImageView(ctx->dev, img->view, NULL);
  vkDestroyImage(ctx->dev, img->image, NULL);
  vkFreeMemory(ctx->dev, img->mem, NULL);
}

static int createContext(Context *ctx) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  if (vkCreateInstance(&ici, NULL, &ctx->instance)) return 0;
  uint32_t count = 1;
  vkEnumeratePhysicalDevices(ctx->instance, &count, &ctx->pd);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  const char *exts[] = {VK_NVX_BINARY_IMPORT_EXTENSION_NAME, VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = 2, .ppEnabledExtensionNames = exts};
  if (vkCreateDevice(ctx->pd, &dci, NULL, &ctx->dev)) return 0;
  vkGetDeviceQueue(ctx->dev, 0, 0, &ctx->queue);
  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                 .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  vkCreateCommandPool(ctx->dev, &cpi, NULL, &ctx->pool);
  return 1;
}

static void destroyContext(Context *ctx) {
  vkDestroyCommandPool(ctx->dev, ctx->pool, NULL);
  vkDestroyDevice(ctx->dev, NULL);
  vkDestroyInstance(ctx->instance, NULL);
}

static float pattern(float x, float y) {
  float waves = 0.5f + 0.3f * sinf(6.2831853f * 0.31f * x) * cosf(6.2831853f * 0.27f * y);
  float disc = hypotf(x - 128.0f, y - 128.0f) < 60.0f ? 0.2f : 0.0f;
  float v = waves + disc;
  return v < 0 ? 0 : (v > 1 ? 1 : v);
}

static float halton(int index, int base) {
  float f = 1, r = 0;
  while (index > 0) { f /= base; r += f * (index % base); index /= base; }
  return r;
}

typedef struct { double upscaleError, bilinearError, detail; int ok; } Score;

// nan mode: uniform 9x9 patches in the color input (render pixels, centred on x, y) with bad values at or next to the
// centre. A NaN pixel should become the mean of its valid neighbours (as a whole: badNanRed has only R NaN), +Inf the
// largest half float and -Inf 0; badNanByInf's NaN averages in its +Inf neighbour as 65504.
enum { badInf, badNanRed, badNan, badNegInf, badNan2x2, badNanByInf };
typedef struct { int x, y; float value; int kind; } Patch;
static const Patch patches[] = {{48, 48, 40.0f, badInf},    {96, 48, 40.0f, badNanRed}, {144, 48, 0.05f, badNan},
                                {192, 48, 0.3f, badNegInf}, {48, 112, 40.0f, badNan2x2}, {96, 112, 40.0f, badNanByInf},
                                {144, 112, 0.05f, badNan2x2}};
enum { patchCount = sizeof(patches) / sizeof(patches[0]), patchSize = 9 };
enum { halfNan = 0x7e00, halfInf = 0x7c00, halfNegInf = 0xfc00 };
// Bad motion vectors (render pixels) in the moving scene: channel mask 1 = x, 2 = y; 2x2 covers four pixels
typedef struct { int x, y, channels; uint16_t bits; int cluster; } BadVector;
static const BadVector badVectors[] = {{60, 60, 3, halfNan, 0},    {120, 60, 1, halfInf, 0}, {180, 60, 2, halfNegInf, 0},
                                       {60, 150, 3, halfNan, 1},   {120, 150, 1, halfNan, 0}};
enum { badVectorCount = sizeof(badVectors) / sizeof(badVectors[0]) };

static uint16_t halfBits(float f) {
  _Float16 h = (_Float16)f;
  uint16_t bits;
  memcpy(&bits, &h, 2);
  return bits;
}

// Channel c of patch p's pixel (dx, dy) from its centre: the bad value, or (reference) what it should become
static uint16_t patchTexel(const Patch *p, int dx, int dy, int c, int reference) {
  if (c == 3) return halfBits(1.0f);
  const float v = p->value;
  const int centre = dx == 0 && dy == 0;
  switch (p->kind) {
  case badInf: if (centre) return reference ? halfBits(65504.0f) : halfInf; break;
  case badNanRed: if (centre) return reference ? halfBits(v) : (c == 0 ? halfNan : halfBits(0.0f)); break;
  case badNan: if (centre) return reference ? halfBits(v) : halfNan; break;
  case badNegInf: if (centre) return reference ? halfBits(0.0f) : halfNegInf; break;
  case badNan2x2: if (dx >= 0 && dx <= 1 && dy >= 0 && dy <= 1) return reference ? halfBits(v) : halfNan; break;
  case badNanByInf:
    if (centre) return reference ? halfBits((7.0f * v + 65504.0f) / 8.0f) : halfNan;
    if (dx == 1 && dy == 0) return reference ? halfBits(65504.0f) : halfInf;
    break;
  }
  return halfBits(v);
}

// Fills a host-visible staging buffer with what `inject` writes and returns the copy regions (color patches, or
// single motion vectors with the scene's motion in their good channel)
static uint32_t makeInjection(Context *ctx, const float velocity[2], VkBuffer *buffer, VkDeviceMemory *mem,
                              VkBufferImageCopy *regions) {
  static uint16_t data[patchCount * patchSize * patchSize * 4];
  uint32_t count = 0, used = 0;
  if (inject == injectMotion) {
    for (int i = 0; i < badVectorCount; i++)
      for (int k = 0; k < (badVectors[i].cluster ? 4 : 1); k++) {
        const BadVector *b = &badVectors[i];
        for (int c = 0; c < 2; c++)
          data[used + c] = (b->channels & (1 << c)) ? b->bits : halfBits(-velocity[c]);
        regions[count++] = (VkBufferImageCopy){.bufferOffset = used * 2, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                               .imageOffset = {b->x + (k & 1), b->y + (k >> 1), 0}, .imageExtent = {1, 1, 1}};
        used += 2;
      }
  } else {
    for (int i = 0; i < patchCount; i++) {
      regions[count++] = (VkBufferImageCopy){.bufferOffset = used * 2, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                             .imageOffset = {patches[i].x - patchSize / 2, patches[i].y - patchSize / 2, 0},
                                             .imageExtent = {patchSize, patchSize, 1}};
      for (int y = 0; y < patchSize; y++)
        for (int x = 0; x < patchSize; x++)
          for (int c = 0; c < 4; c++)
            data[used++] = patchTexel(&patches[i], x - patchSize / 2, y - patchSize / 2, c, inject == injectColorReference);
    }
  }
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = used * 2, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
  vkCreateBuffer(ctx->dev, &bci, NULL, buffer);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(ctx->dev, *buffer, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = memoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  vkAllocateMemory(ctx->dev, &mai, NULL, mem);
  vkBindBufferMemory(ctx->dev, *buffer, *mem, 0);
  void *map;
  vkMapMemory(ctx->dev, *mem, 0, VK_WHOLE_SIZE, 0, &map);
  memcpy(map, data, used * 2);
  vkUnmapMemory(ctx->dev, *mem);
  return count;
}

// Render size per frame: fixed, or cycling (dynamic resolution) and ending at 192
// dynamic 1: the size changes every 6 frames, then holds 192 for the last 8 frames; dynamic 2: always 192
// (MFX_TEST_SIZE overrides the constant size)
static uint32_t contentSize(int frame, int dynamic) {
  static const uint32_t sizes[] = {256, 224, 192, 232};
  if (!dynamic) return renderSize;
  if (dynamic == 2) return getenv("MFX_TEST_SIZE") ? (uint32_t)atoi(getenv("MFX_TEST_SIZE")) : 192;
  if (dynamic == 3) return 172 + (uint32_t)(frame * 2) % 86; // a new size every frame, within MetalFX's 3x
  return frame >= frames - 8 ? 192 : sizes[(frame / 6) % 4];
}

// Renders frameCount frames of the scene moving by `velocity` scene units per frame and upscales each one, with
// dynamic resolution and sharpening if asked.
static Score runSceneWith(const float velocity[2], int dynamic, float sharpness) {
  uint32_t content = renderSize;
  Score score = {0};
  Context ctx;
  if (!createContext(&ctx)) { printf("FAIL: no device\n"); failures++; return score; }
  VkDevice dev = ctx.dev;
#define LOAD(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name); CHECK(name != NULL)
  LOAD(vkCreateCuModuleNVX);
  LOAD(vkCreateCuFunctionNVX);
  LOAD(vkDestroyCuModuleNVX);
  LOAD(vkDestroyCuFunctionNVX);
  LOAD(vkCmdCuLaunchKernelNVX);
  LOAD(vkGetImageViewHandle64NVX);
  if (!vkCmdCuLaunchKernelNVX || !vkGetImageViewHandle64NVX) return score;

  Image color = makeImage(&ctx, VK_FORMAT_R16G16B16A16_SFLOAT, renderSize,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
  Image motion = makeImage(&ctx, VK_FORMAT_R16G16_SFLOAT, renderSize,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT);
  VkBuffer staging = VK_NULL_HANDLE;
  VkDeviceMemory stagingMem = VK_NULL_HANDLE;
  VkBufferImageCopy injectRegions[patchCount + 4 * badVectorCount];
  const uint32_t injectCount = inject ? makeInjection(&ctx, velocity, &staging, &stagingMem, injectRegions) : 0;
  Image depth = makeImage(&ctx, VK_FORMAT_D32_SFLOAT, renderSize,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
  // MFX_TEST_ATTACHMENT_OUTPUT=1: the output can be a render target too, as a game's upscale target often is; with
  // KK_MFX_DIRECT_OUTPUT=1 MetalFX then writes it directly (unsharpened scenes)
  Image output = makeImage(&ctx, VK_FORMAT_R16G16B16A16_SFLOAT, outputSize,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           (getenv("MFX_TEST_ATTACHMENT_OUTPUT") ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
                           VK_IMAGE_ASPECT_COLOR_BIT);

  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = outputSize * outputSize * 8,
                            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  VkBuffer readback;
  vkCreateBuffer(dev, &bci, NULL, &readback);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, readback, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = memoryType(&ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
  VkDeviceMemory readbackMem;
  vkAllocateMemory(dev, &mai, NULL, &readbackMem);
  vkBindBufferMemory(dev, readback, readbackMem, 0);

  // Scene pipeline
  static uint32_t spv[16384];
  FILE *f = fopen("mfxUpscaleScene.spv", "rb");
  if (!f) { printf("FAIL: mfxUpscaleScene.spv missing\n"); failures++; return score; }
  size_t spvSize = fread(spv, 1, sizeof(spv), f);
  fclose(f);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);
  VkDescriptorSetLayoutBinding bindings[2] = {
    {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
    .layout = layout};
  VkPipeline pipeline;
  CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline) == VK_SUCCESS);
  VkDescriptorPoolSize poolSize = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize};
  VkDescriptorPool dpool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorImageInfo imageInfos[2] = {{VK_NULL_HANDLE, color.view, VK_IMAGE_LAYOUT_GENERAL},
                                         {VK_NULL_HANDLE, motion.view, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet writes[2] = {
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imageInfos[0]},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &imageInfos[1]}};
  vkUpdateDescriptorSets(dev, 2, writes, 0, NULL);

  // The upscaler, through the NVX channel
  VkCuModuleCreateInfoNVX cmci = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, .dataSize = strlen(KK_MFX_MODULE_MAGIC),
                                  .pData = KK_MFX_MODULE_MAGIC};
  VkCuModuleNVX cuModule = VK_NULL_HANDLE;
  CHECK(vkCreateCuModuleNVX(dev, &cmci, NULL, &cuModule) == VK_SUCCESS);
  VkCuFunctionCreateInfoNVX cfci = {VK_STRUCTURE_TYPE_CU_FUNCTION_CREATE_INFO_NVX, .module = cuModule, .pName = KK_MFX_FUNCTION_UPSCALE};
  VkCuFunctionNVX cuFunction = VK_NULL_HANDLE;
  CHECK(vkCreateCuFunctionNVX(dev, &cfci, NULL, &cuFunction) == VK_SUCCESS);
  // A real CUDA binary is refused
  static const unsigned char elf[] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0x33};
  VkCuModuleCreateInfoNVX bad = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, .dataSize = sizeof(elf), .pData = elf};
  VkCuModuleNVX badModule = VK_NULL_HANDLE;
  CHECK(vkCreateCuModuleNVX(dev, &bad, NULL, &badModule) != VK_SUCCESS);

  uint64_t handles[4];
  VkImageView views[4] = {color.view, depth.view, motion.view, output.view};
  for (int i = 0; i < 4; i++) {
    VkImageViewHandleInfoNVX hi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_HANDLE_INFO_NVX, .imageView = views[i],
                                   .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE};
    handles[i] = vkGetImageViewHandle64NVX(dev, &hi);
  }

  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = ctx.pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);

  // The validation layer deep-copies pParams as paramCount pointers, so keep the block in a large zeroed buffer.
  static uint64_t paramStorage[sizeof(struct kk_mfx_upscale_params)];
  struct kk_mfx_upscale_params *params = (struct kk_mfx_upscale_params *)paramStorage;
  const VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                   .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
  float shift[2] = {0, 0};
  for (int frame = 0; frame < frames; frame++) {
    content = contentSize(frame, dynamic);
    struct { float jitter[2], shift[2], velocity[2]; uint32_t size[2]; } push = {
      {halton(frame + 1, 2) - 0.5f, halton(frame + 1, 3) - 0.5f}, {shift[0], shift[1]}, {velocity[0], velocity[1]},
      {content, content}};
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    if (frame == 0) {
      VkImageMemoryBarrier toGeneral[4];
      VkImage images[4] = {color.image, motion.image, depth.image, output.image};
      for (int i = 0; i < 4; i++)
        toGeneral[i] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = images[i],
          .subresourceRange = {i == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 4, toGeneral);
      VkClearDepthStencilValue clearDepth = {0.5f, 0};
      VkImageSubresourceRange depthRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
      vkCmdClearDepthStencilImage(cb, depth.image, VK_IMAGE_LAYOUT_GENERAL, &clearDepth, 1, &depthRange);
    }
    // MFX_TEST_SCRIBBLE=1: the app overwrites the upscaled image after each frame (a game draws its UI into it):
    // the next upscale must not depend on what the output image holds (KK_MFX_DIRECT_OUTPUT hands MetalFX that image)
    if (frame > 0 && getenv("MFX_TEST_SCRIBBLE")) {
      const VkClearColorValue junk = {.float32 = {1000.0f, 1000.0f, 1000.0f, 1000.0f}};
      const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(cb, output.image, VK_IMAGE_LAYOUT_GENERAL, &junk, 1, &all);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cb, renderSize / 8, renderSize / 8, 1);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    if (injectCount) {
      vkCmdCopyBufferToImage(cb, staging, inject == injectMotion ? motion.image : color.image, VK_IMAGE_LAYOUT_GENERAL,
                             injectCount, injectRegions);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    }

    *params = (struct kk_mfx_upscale_params){
      .magic = KK_MFX_PARAMS_MAGIC, .version = KK_MFX_PARAMS_VERSION,
      .color = handles[0], .depth = handles[1], .motion = handles[2], .output = handles[3],
      .render_width = content, .render_height = content, .output_width = outputSize, .output_height = outputSize,
      .jitter_x = push.jitter[0], .jitter_y = push.jitter[1], .mv_scale_x = 1.0f, .mv_scale_y = 1.0f,
      .pre_exposure = 1.0f, .flags = KK_MFX_FLAG_MV_LOW_RES | KK_MFX_FLAG_IS_HDR | (frame == 0 ? KK_MFX_FLAG_RESET : 0),
      .max_render_width = renderSize, .max_render_height = renderSize, .sharpness = sharpness};
    VkCuLaunchInfoNVX li = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, .function = cuFunction, .gridDimX = 1, .gridDimY = 1,
                            .gridDimZ = 1, .blockDimX = 1, .blockDimY = 1, .blockDimZ = 1,
                            .paramCount = sizeof(*params), .pParams = (const void *const *)params};
    vkCmdCuLaunchKernelNVX(cb, &li);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    if (frame == frames - 1) {
      VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {outputSize, outputSize, 1}};
      vkCmdCopyImageToBuffer(cb, output.image, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &region);
    }
    CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    struct timespec b0, b1;
    clock_gettime(CLOCK_MONOTONIC, &b0);
    CHECK(vkQueueSubmit(ctx.queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(ctx.queue) == VK_SUCCESS);
    clock_gettime(CLOCK_MONOTONIC, &b1);
    if (benchOn && frame < 1024) benchMs[frame] = (b1.tv_sec - b0.tv_sec) * 1e3 + (b1.tv_nsec - b0.tv_nsec) / 1e6;
    if (frame == frames - 1 && velocity[0] == 0 && velocity[1] == 0) {
      // Submit the last frame again: Metal command buffers are single-use, so Crispier re-records it from its
      // command queue, which must still hold a valid parameter block (the original is clobbered first). Only for the
      // static scene: repeating a moving frame would apply its motion twice.
      memset(params, 0xcd, sizeof(*params));
      CHECK(vkQueueSubmit(ctx.queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
      CHECK(vkQueueWaitIdle(ctx.queue) == VK_SUCCESS);
    }
    if (frame < frames - 1) {
      shift[0] += velocity[0];
      shift[1] += velocity[1];
    }
  }

  // Compare the final frame with the exact scene at output pixel centres, and with a bilinear upscale of an
  // unjittered render of the same frame. Skip a border wider than the motion.
  _Float16 *pixels;
  vkMapMemory(dev, readbackMem, 0, VK_WHOLE_SIZE, 0, (void **)&pixels);
  // Scene units per render pixel at the final frame's render size
  const float units = 256.0f / content;
  static float lowRes[renderSize][renderSize];
  for (uint32_t y = 0; y < content; y++)
    for (uint32_t x = 0; x < content; x++)
      lowRes[y][x] = pattern((x + 0.5f) * units - shift[0], (y + 0.5f) * units - shift[1]);
  double upscaleSum = 0, bilinearSum = 0, detailSum = 0;
  long count = 0, sentinel = 0;
  // MFX_TEST_MAPSCALE: score against another output -> render pixel mapping (diagnostics)
  const float scale = getenv("MFX_TEST_MAPSCALE") ? (float)atof(getenv("MFX_TEST_MAPSCALE")) : (float)content / outputSize;
  for (int y = 16; y < outputSize - 16; y++)
    for (int x = 16; x < outputSize - 16; x++) {
      float rx = (x + 0.5f) * scale, ry = (y + 0.5f) * scale;
      float want = pattern(rx * units - shift[0], ry * units - shift[1]);
      float got = (float)pixels[(y * outputSize + x) * 4];
      if (got != got) sentinel++;
      // High-frequency detail: absolute Laplacian of the output
      detailSum += fabsf(4.0f * got - (float)pixels[(y * outputSize + x - 1) * 4] - (float)pixels[(y * outputSize + x + 1) * 4] -
                         (float)pixels[((y - 1) * outputSize + x) * 4] - (float)pixels[((y + 1) * outputSize + x) * 4]);
      float fx = rx - 0.5f, fy = ry - 0.5f;
      int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
      float tx = fx - x0, ty = fy - y0;
      float bil = (lowRes[y0][x0] * (1 - tx) + lowRes[y0][x0 + 1] * tx) * (1 - ty) +
                  (lowRes[y0 + 1][x0] * (1 - tx) + lowRes[y0 + 1][x0 + 1] * tx) * ty;
      upscaleSum += fabs(got - want);
      bilinearSum += fabs(bil - want);
      count++;
    }
  memcpy(lastOutput, pixels, sizeof(lastOutput));
  vkUnmapMemory(dev, readbackMem);
  score.detail = detailSum / count;
  score.upscaleError = upscaleSum / count;
  score.bilinearError = bilinearSum / count;
  score.ok = sentinel == 0 && score.upscaleError > 0;

  vkDestroyCuFunctionNVX(dev, cuFunction, NULL);
  vkDestroyCuModuleNVX(dev, cuModule, NULL);
  vkDestroyPipeline(dev, pipeline, NULL);
  vkDestroyPipelineLayout(dev, layout, NULL);
  vkDestroyDescriptorPool(dev, dpool, NULL);
  vkDestroyDescriptorSetLayout(dev, dsl, NULL);
  vkDestroyShaderModule(dev, module, NULL);
  vkDestroyBuffer(dev, readback, NULL);
  vkFreeMemory(dev, readbackMem, NULL);
  vkDestroyBuffer(dev, staging, NULL);
  vkFreeMemory(dev, stagingMem, NULL);
  destroyImage(&ctx, &color);
  destroyImage(&ctx, &motion);
  destroyImage(&ctx, &depth);
  destroyImage(&ctx, &output);
  destroyContext(&ctx);
  return score;
}

static Score runScene(const float velocity[2]) { return runSceneWith(velocity, 0, 0.0f); }

// Smallest R, G or B of `out` over render pixel (x, y) and its neighbours (output pixels 2x-2 .. 2x+3)
static float minAround(const _Float16 *out, int x, int y) {
  float least = INFINITY;
  for (int oy = 2 * y - 2; oy <= 2 * y + 3; oy++)
    for (int ox = 2 * x - 2; ox <= 2 * x + 3; ox++)
      for (int c = 0; c < 3; c++)
        least = fminf(least, (float)out[(oy * outputSize + ox) * 4 + c]);
  return least;
}

// Largest difference between two outputs, relative to the reference where it exceeds 1
static double maxDifference(const _Float16 *out, const _Float16 *reference) {
  double worst = 0;
  for (int i = 0; i < outputSize * outputSize * 4; i++) {
    const double a = out[i], b = reference[i], d = fabs(a - b) / fmax(1.0, fabs(b));
    if (d > worst || d != d) worst = d != d ? INFINITY : d;
  }
  return worst;
}

// Black holes: patches (other than badNegInf, whose -Inf becomes 0) with a dark spot around their bad pixels
static int countHoles(const _Float16 *out, int print) {
  int holes = 0;
  for (int i = 0; i < patchCount; i++) {
    if (patches[i].kind == badNegInf) continue;
    const float least = minAround(out, patches[i].x, patches[i].y);
    const int hole = !(least >= 0.5f * patches[i].value);
    holes += hole;
    if (print) printf("    patch %d (%3d,%3d) value %5.2f: min around %10.4f%s\n", i, patches[i].x, patches[i].y,
                      patches[i].value, least, hole ? "  HOLE" : "");
  }
  return holes;
}

// The input sanitizing pass: NaN/Inf color patches against the same frames with what they should become, then NaN/Inf
// motion vectors in the moving scene against clean ones (uniform motion, so their neighbours give the exact vector)
static int nanMode(void) {
  static _Float16 fixed[outputSize * outputSize * 4], reference[outputSize * outputSize * 4];
  const float still[2] = {0, 0}, moving[2] = {0.75f, 0.5f};
  const char *mode = getenv("KK_MFX_SANITIZE");
  printf("KK_MFX_SANITIZE=%s\n", mode ? mode : "(default)");
  for (int s = 0; s < 2; s++) {
    const float sharpness = s ? 0.275f : 0.0f;
    inject = injectColorReference;
    Score r = runSceneWith(still, 0, sharpness);
    memcpy(reference, lastOutput, sizeof(reference));
    inject = injectColor;
    Score f = runSceneWith(still, 0, sharpness);
    memcpy(fixed, lastOutput, sizeof(fixed));
    const double diff = maxDifference(fixed, reference);
    printf("color NaN/Inf, sharpness %.3f: max difference from the reference frame %.6f, no NaN in output %d\n",
           sharpness, diff, f.ok);
    const int holes = countHoles(fixed, 1);
    CHECK(r.ok && countHoles(reference, 0) == 0);
    CHECK(f.ok && diff < 1e-3 && holes == 0);
  }
  if (!mode) {
    // Control: NaN and Inf as 0 (the old pass) leave holes, so the check above can see them
    setenv("KK_MFX_SANITIZE", "zero", 1);
    inject = injectColor;
    Score z = runSceneWith(still, 0, 0.0f);
    unsetenv("KK_MFX_SANITIZE");
    printf("control, KK_MFX_SANITIZE=zero:\n");
    const int holes = countHoles(lastOutput, 1);
    CHECK(z.ok && holes > 0);
  }
  inject = injectNone;
  Score m0 = runSceneWith(moving, 0, 0.0f);
  memcpy(reference, lastOutput, sizeof(reference));
  inject = injectMotion;
  Score m1 = runSceneWith(moving, 0, 0.0f);
  inject = injectNone;
  const double diff = maxDifference(lastOutput, reference);
  printf("motion NaN/Inf: upscale error %.4f (clean %.4f), max difference from clean %.6f, no NaN in output %d\n",
         m1.upscaleError, m0.upscaleError, diff, m1.ok);
  CHECK(m0.ok && m1.ok && diff < 1e-3);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}

int main(int argc, char **argv) {
  const float still[2] = {0, 0}, moving[2] = {0.75f, 0.5f};
  if (argc > 1 && !strcmp(argv[1], "nan")) return nanMode();
  if (argc > 1 && !strcmp(argv[1], "bench")) {
    // ./mfxUpscaleTest bench [sharpness=0]: the median time of a frame (scene + upscale path) of a moving scene, for
    // comparing KK_MFX_SANITIZE, sharpening, the copy and KK_MFX_DIRECT_OUTPUT (with MFX_TEST_ATTACHMENT_OUTPUT=1)
    const float sharpness = argc > 2 ? (float)atof(argv[2]) : 0.0f;
    benchOn = 1; frames = 160;
    const float moving[2] = {0.5f, 0.25f};
    Score r = runSceneWith(moving, 0, sharpness);
    double t[1024]; int n = 0;
    for (int i = 32; i < frames - 1; i++) t[n++] = benchMs[i];
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && t[j] < t[j - 1]; j--) { double x = t[j]; t[j] = t[j - 1]; t[j - 1] = x; }
    printf("bench %dx%d -> %dx%d sharpness %.2f sanitize %s direct %s attachment-output %s: median %.3f ms, min %.3f ms per frame (ok %d, error %.4f)\n",
           renderSize, renderSize, outputSize, outputSize, sharpness, getenv("KK_MFX_SANITIZE") ? getenv("KK_MFX_SANITIZE") : "default",
           getenv("KK_MFX_DIRECT_OUTPUT") ? getenv("KK_MFX_DIRECT_OUTPUT") : "0", getenv("MFX_TEST_ATTACHMENT_OUTPUT") ? "1" : "0",
           t[n / 2], t[0], r.ok, r.upscaleError);
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "churn")) {
    // The render size changes every frame across ~50 sizes: scaler eviction and delayed release
    frames = 400;
    Score c = runSceneWith(moving, 3, 0.0f);
    printf("churn (400 frames, size changes every frame): upscale %.4f bilinear %.4f, ok %d\n", c.upscaleError,
           c.bilinearError, c.ok);
    CHECK(c.ok);
    printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
  }
  if (argc > 1 && !strcmp(argv[1], "content")) {
    // Constant 192 render size in 256 textures, for each KK_MFX_SIGNS given
    for (int i = 2; i < argc; i++) {
      setenv("KK_MFX_SIGNS", argv[i], 1);
      Score c = runSceneWith(still, 2, 0.0f), cm = runSceneWith(moving, 2, 0.0f);
      printf("constant size, signs %-22s static %.4f moving %.4f (bilinear %.4f)\n", argv[i], c.upscaleError,
             cm.upscaleError, c.bilinearError);
    }
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "dynamic")) {
    // The dynamic-resolution scene with the protocol-v1 behaviour (a new scaler at every size) for comparison
    Score c = runSceneWith(still, 2, 0.0f);
    printf("always 192 in 256 textures: upscale %.4f, bilinear %.4f\n", c.upscaleError, c.bilinearError);
    Score d = runSceneWith(still, 1, 0.0f), dm = runSceneWith(moving, 1, 0.0f);
    printf("size changes, settling at 192: static upscale %.4f bilinear %.4f | moving upscale %.4f bilinear %.4f\n",
           d.upscaleError, d.bilinearError, dm.upscaleError, dm.bilinearError);
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "sweep")) {
    static const char *defaultCombos[] = {"1,1,1,1", "-1,-1,1,1", "1,-1,1,1", "-1,1,1,1",
                                          "1,1,-1,-1", "-1,-1,-1,-1", "1,-1,-1,1", "-1,1,1,-1"};
    const char **combos = argc > 2 ? (const char **)argv + 2 : defaultCombos;
    unsigned comboCount = argc > 2 ? (unsigned)argc - 2 : sizeof(defaultCombos) / sizeof(defaultCombos[0]);
    for (unsigned i = 0; i < comboCount; i++) {
      setenv("KK_MFX_SIGNS", combos[i], 1);
      Score s = runScene(still), m = runScene(moving);
      printf("signs %-12s static: upscale %.4f bilinear %.4f | moving: upscale %.4f bilinear %.4f\n", combos[i],
             s.upscaleError, s.bilinearError, m.upscaleError, m.bilinearError);
    }
    return 0;
  }
  Score s = runScene(still);
  printf("static: upscale error %.4f, bilinear %.4f\n", s.upscaleError, s.bilinearError);
  CHECK(s.ok && s.upscaleError < 0.6 * s.bilinearError);
  Score m = runScene(moving);
  // The same moving scene with the motion vectors ignored, to show they are used and point the right way
  const char *signs = getenv("KK_MFX_SIGNS");
  setenv("KK_MFX_SIGNS", "1,1,0,0", 1);
  Score noMotion = runScene(moving);
  if (signs) setenv("KK_MFX_SIGNS", signs, 1); else unsetenv("KK_MFX_SIGNS");
  printf("moving: upscale error %.4f, bilinear %.4f, motion vectors ignored %.4f\n", m.upscaleError, m.bilinearError,
         noMotion.upscaleError);
  CHECK(m.ok && m.upscaleError < m.bilinearError && m.upscaleError < 0.6 * noMotion.upscaleError);
  // Dynamic resolution: the render size changes every 6 frames inside the same textures, then holds 192
  // (a scaler per size; the one switched to starts over, so no stale history ghosts in motion)
  Score d = runSceneWith(still, 1, 0.0f), dm = runSceneWith(moving, 1, 0.0f);
  printf("dynamic resolution (settles at 192): static %.4f, moving %.4f, bilinear %.4f\n", d.upscaleError,
         dm.upscaleError, d.bilinearError);
  CHECK(d.ok && d.upscaleError < 0.75 * d.bilinearError && dm.ok && dm.upscaleError < dm.bilinearError);
  // Sharpening: crisper (more high-frequency detail) and still close to the scene
  Score sharp = runSceneWith(still, 0, 0.5f);
  printf("sharpening 0.5: detail %.4f vs %.4f unsharpened, error %.4f vs %.4f\n", sharp.detail, s.detail,
         sharp.upscaleError, s.upscaleError);
  CHECK(sharp.ok && sharp.detail > 1.05 * s.detail && sharp.upscaleError < 1.3 * s.upscaleError);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
