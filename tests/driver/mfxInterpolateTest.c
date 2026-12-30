// SPDX-License-Identifier: MIT
// mfxInterpolateTest: frame generation through Crispier's MetalFX channel (kk_mfx_interpolate, see
// kk_mfx_channel.h), as the NGX runtime drives it for DLSS-G. A bright square moves 16 px right per frame over six
// frames; color, depth and motion are uploaded each frame and the generated frame must show the square halfway
// between the previous and the current one. Run from this directory.
// MFX_FMT=10: the HDR10 formats DOOM: The Dark Ages hands DLSS-G with HDR on (HUD-less color A2B10G10R10, backbuffer,
// outputs and the UI source A2R10G10B10, UI taken from the backbuffer), instead of RGBA16F everywhere. With MFX_UI_PQ=1
// too, the UI is a separate premultiplied RGBA8 layer (white box, opaque and half covered) passed with UI_SEPARATE and
// KK_MFX_INTERPOLATE_UI_PQ: both outputs must show it at PQ(203 nits), the real one composited by the driver.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kk_mfx_channel.h"
#ifndef KK_MFX_INTERPOLATE_UI_NITS_SHIFT
#define KK_MFX_INTERPOLATE_UI_PQ (1u << 7) /* headers before it */
#endif

enum { W = 512, H = 256, FRAMES = 6 };

static int failures;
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

static Image makeImage(Context *ctx, VkFormat format, uint32_t width, uint32_t height, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
  Image img = {0};
  VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                           .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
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

typedef struct { VkBuffer buffer; VkDeviceMemory mem; void *map; } HostBuffer;

static HostBuffer hostBuffer(Context *ctx, VkDeviceSize size, VkBufferUsageFlags usage) {
  HostBuffer b = {0};
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
  vkCreateBuffer(ctx->dev, &bci, NULL, &b.buffer);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(ctx->dev, b.buffer, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
    .memoryTypeIndex = memoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  vkAllocateMemory(ctx->dev, &mai, NULL, &b.mem);
  vkBindBufferMemory(ctx->dev, b.buffer, b.mem, 0);
  vkMapMemory(ctx->dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map);
  return b;
}

static void upload(VkCommandBuffer cb, HostBuffer *src, Image *dst, VkImageAspectFlags aspect) {
  VkImageMemoryBarrier toDst = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = dst->image,
    .subresourceRange = {aspect, 0, 1, 0, 1}};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
  VkBufferImageCopy region = {.imageSubresource = {aspect, 0, 0, 1}, .imageExtent = {W, H, 1}};
  vkCmdCopyBufferToImage(cb, src->buffer, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

static uint16_t half(float f) {
  __fp16 h = (__fp16)f;
  uint16_t bits;
  memcpy(&bits, &h, 2);
  return bits;
}

static int hdr10;
// One 0..1 grey value into / out of a texel of the test's color format
static void putGrey(void *base, int i, float v, int bgr) {
  if (!hdr10) {
    uint16_t *p = (uint16_t *)base + i * 4;
    p[0] = p[1] = p[2] = half(v);
    p[3] = half(1.0f);
    return;
  }
  uint32_t q = (uint32_t)(v * 1023.0f + 0.5f);
  (void)bgr;
  ((uint32_t *)base)[i] = q | q << 10 | q << 20 | 3u << 30;
}
static float getRed(const void *base, int i) {
  if (!hdr10) return ((const __fp16 *)base)[i * 4];
  // A2R10G10B10: red in bits 20..29
  return ((((const uint32_t *)base)[i] >> 20) & 1023) / 1023.0f;
}

int main(void) {
  hdr10 = getenv("MFX_FMT") && atoi(getenv("MFX_FMT")) == 10;
  const int uiPq = hdr10 && getenv("MFX_UI_PQ") && atoi(getenv("MFX_UI_PQ"));
  const VkFormat colorFormat = hdr10 ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT;
  const VkFormat outFormat = hdr10 ? VK_FORMAT_A2R10G10B10_UNORM_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT;
  const int texel = hdr10 ? 4 : 8;
  Context ctx;
  if (!createContext(&ctx)) { printf("FAIL: no device\n"); return 1; }
  VkDevice dev = ctx.dev;
#define LOAD(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name); CHECK(name != NULL)
  LOAD(vkCreateCuModuleNVX);
  LOAD(vkCreateCuFunctionNVX);
  LOAD(vkCmdCuLaunchKernelNVX);
  LOAD(vkGetImageViewHandle64NVX);
  if (!vkCmdCuLaunchKernelNVX || !vkGetImageViewHandle64NVX) return 1;

  const VkImageUsageFlags in = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  Image color = makeImage(&ctx, colorFormat, W, H, in | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
  Image depth = makeImage(&ctx, VK_FORMAT_D32_SFLOAT, W, H, in, VK_IMAGE_ASPECT_DEPTH_BIT);
  Image motion = makeImage(&ctx, VK_FORMAT_R16G16_SFLOAT, W, H, in, VK_IMAGE_ASPECT_COLOR_BIT);
  Image output = makeImage(&ctx, outFormat, W, H,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
  Image real = makeImage(&ctx, outFormat, W, H,
                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
  // MFX_FMT=10: the UI source is the backbuffer (same picture, the output's format), as crispier-ngx passes it
  Image uiImage = makeImage(&ctx, uiPq ? VK_FORMAT_R8G8B8A8_UNORM : outFormat, W, H, in, VK_IMAGE_ASPECT_COLOR_BIT);
  HostBuffer uiData = hostBuffer(&ctx, W * H * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  HostBuffer realReadback = hostBuffer(&ctx, W * H * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  HostBuffer colorData = hostBuffer(&ctx, W * H * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  HostBuffer depthData = hostBuffer(&ctx, W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  HostBuffer motionData = hostBuffer(&ctx, W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  HostBuffer readback = hostBuffer(&ctx, W * H * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
  for (int i = 0; i < W * H; i++) ((float *)depthData.map)[i] = 0.5f;

  VkCuModuleCreateInfoNVX cmci = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, .dataSize = strlen(KK_MFX_MODULE_MAGIC),
                                  .pData = KK_MFX_MODULE_MAGIC};
  VkCuModuleNVX cuModule = VK_NULL_HANDLE;
  CHECK(vkCreateCuModuleNVX(dev, &cmci, NULL, &cuModule) == VK_SUCCESS);
  VkCuFunctionCreateInfoNVX cfci = {VK_STRUCTURE_TYPE_CU_FUNCTION_CREATE_INFO_NVX, .module = cuModule,
                                    .pName = KK_MFX_FUNCTION_INTERPOLATE};
  VkCuFunctionNVX cuFunction = VK_NULL_HANDLE;
  CHECK(vkCreateCuFunctionNVX(dev, &cfci, NULL, &cuFunction) == VK_SUCCESS);
  Image *images[6] = {&color, &depth, &motion, &output, &real, &uiImage};
  uint64_t handles[6];
  for (int i = 0; i < 6; i++) {
    VkImageViewHandleInfoNVX hi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_HANDLE_INFO_NVX, .imageView = images[i]->view,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE};
    handles[i] = vkGetImageViewHandle64NVX(dev, &hi);
  }

  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = ctx.pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);
  int halfwayFrames = 0;
  for (int f = 1; f <= FRAMES; f++) {
    int prevX = 120 + 16 * (f - 1), curX = 120 + 16 * f;
    uint16_t *c = colorData.map, *m = motionData.map;
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        int inSquare = x >= curX && x < curX + 64 && y >= 96 && y < 160;
        putGrey(c, y * W + x, inSquare ? 1.0f : 0.1f, 0);
        if (uiPq) {
          // premultiplied RGBA8: an opaque white box at 400..415 x 32..47, a half-covered one at 440..455
          const int box = y >= 32 && y < 48 && x >= 400 && x < 416, half = y >= 32 && y < 48 && x >= 440 && x < 456;
          const uint8_t a = box ? 255 : half ? 128 : 0;
          ((uint32_t *)uiData.map)[y * W + x] = (uint32_t)a | (uint32_t)a << 8 | (uint32_t)a << 16 | (uint32_t)a << 24;
        } else {
          putGrey(uiData.map, y * W + x, inSquare ? 1.0f : 0.1f, 1);
        }
        // Current position to previous position, in pixels
        m[(y * W + x) * 2] = half(inSquare ? -16.0f : 0.0f);
        m[(y * W + x) * 2 + 1] = half(0.0f);
      }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    upload(cb, &colorData, &color, VK_IMAGE_ASPECT_COLOR_BIT);
    upload(cb, &depthData, &depth, VK_IMAGE_ASPECT_DEPTH_BIT);
    upload(cb, &motionData, &motion, VK_IMAGE_ASPECT_COLOR_BIT);
    if (hdr10) upload(cb, &uiData, &uiImage, VK_IMAGE_ASPECT_COLOR_BIT);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    struct kk_mfx_interpolate_params params = {
      .magic = KK_MFX_INTERPOLATE_MAGIC, .version = KK_MFX_INTERPOLATE_VERSION,
      .color = handles[0], .depth = handles[1], .motion = handles[2], .output = handles[3], .output_real = handles[4],
      .ui = hdr10 ? handles[5] : 0,
      .flags = uiPq ? KK_MFX_INTERPOLATE_UI_SEPARATE | KK_MFX_INTERPOLATE_UI_PQ : 0,
      .width = W, .height = H, .input_width = W, .input_height = H,
      .mv_scale_x = 1, .mv_scale_y = 1, .delta_time = 1.0f / 60, .near_plane = 0.1f, .far_plane = 1000,
      .fov = 1.0472f, .aspect_ratio = (float)W / H,
    };
    VkCuLaunchInfoNVX li = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, .function = cuFunction, .gridDimX = 1, .gridDimY = 1,
                            .gridDimZ = 1, .blockDimX = 1, .blockDimY = 1, .blockDimZ = 1,
                            .paramCount = sizeof(params), .pParams = (const void *const *)&params};
    vkCmdCuLaunchKernelNVX(cb, &li);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    vkCmdCopyImageToBuffer(cb, output.image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &region);
    vkCmdCopyImageToBuffer(cb, real.image, VK_IMAGE_LAYOUT_GENERAL, realReadback.buffer, 1, &region);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(ctx.queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(ctx.queue) == VK_SUCCESS);

    int first = -1, last = -1;
    for (int x = 0; x < W; x++)
      if (getRed(readback.map, 128 * W + x) > 0.55f) { if (first < 0) first = x; last = x; }
    int halfway = (prevX + curX) / 2;
    printf("frame %d: generated square at x %d..%d (previous %d, current %d, halfway %d)\n", f, first, last, prevX, curX, halfway);
    if (f >= 3 && abs(first - halfway) <= 2 && abs(last - (halfway + 63)) <= 2) halfwayFrames++;
    // The real-frame output holds this frame's color
    printf("   generated grey %.3f/%.3f, real %.3f/%.3f (square/background)\n", getRed(readback.map, 128 * W + halfway + 8),
           getRed(readback.map, 128 * W + 20), getRed(realReadback.map, 128 * W + curX), getRed(realReadback.map, 128 * W + 20));
    CHECK(getRed(realReadback.map, 128 * W + curX) > 0.9f && getRed(realReadback.map, 128 * W + curX - 1) < 0.2f);
    if (uiPq) {
      // PQ(203 / 10000) = 0.581; half covered: 0.1 * 0.5 + 0.581 * 0.5
      const float rb = getRed(realReadback.map, 40 * W + 408), gb = getRed(readback.map, 40 * W + 408);
      const float rh = getRed(realReadback.map, 40 * W + 448), gh = getRed(readback.map, 40 * W + 448);
      printf("   UI box real %.3f generated %.3f, half box real %.3f generated %.3f (want 0.581 / 0.341)\n", rb, gb, rh, gh);
      CHECK(rb > 0.56f && rb < 0.60f && gb > 0.54f && gb < 0.62f);
      CHECK(rh > 0.31f && rh < 0.37f);
    }
  }
  CHECK(halfwayFrames == FRAMES - 2);
  (void)texel;
  for (int i = 0; i < 6; i++) destroyImage(&ctx, images[i]);
  destroyContext(&ctx);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
