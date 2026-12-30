// SPDX-License-Identifier: MIT
// mfxFgGhostTest synth [outdir] | dump <dumpdir> [outdir] [--ui] | bench [n [k]]
//
// Frame generation ghosting at disocclusions, through Crispier's NVX channel and MetalFX's frame interpolator,
// with Forza Horizon 6's DLSS-G layout: 3456x2234 RGB10A2 colour (HUD-less), 1728x1117 D32S8 reversed depth and RG16F
// motion as clip-space deltas (scale 864, -558.5).
//
// synth: a static textured "car" (with bright exhaust bars along its lower edge, ~10% nearer than the road, like Forza Horizon 6)
//   over a road that scrolls 300 x 40 output pixels per frame. The exact halfway frame is known, so the generated frame
//   is scored against it: the disocclusion band (the road just below the car, which came out from under it) against
//   the rest, and how many band pixels look more like the car fetched half a motion away (the ghost) than like the
//   truth.
// dump: the three consecutive evaluations crispier-ngx dumped in Forza Horizon 6 (kk-dump-e<n>-<image>-<w>x<h>-vk<fmt>.raw) are fed in
//   order, the first three times over (MetalFX passes the current frame through for two frames after a reset); the
//   second and third give the scored generated frames. No truth here, so the disocclusion band (road whose halfway
//   position, followed back half its motion, lands on near-static nearer geometry) is scored by whether each pixel is
//   closer to that ghost source (previous frame there) or to the current frame along the pixel's own motion. Also the
//   old metric: mean |generated - current real| over the bottom 130 rows against the rest. --ui passes the backbuffer
//   as the composited UI, as crispier-ngx does in Forza Horizon 6.
//
// bench: the synthetic scene's inputs uploaded once, then n (default 200) interpolations alone, one submit each: the
//   mean wall time per interpolation (compare runs with and without the driver switches for their cost); bench n k
//   records k interpolations per submit (GPU throughput, without the per-submit idle time).
// Generated frames go to outdir as gen-<frame>.raw (A2B10G10R10, 3456x2234).
// Run natively (VK_DRIVER_FILES=<Crispier ICD>); driver switches (KK_MFX_FG_DISOCC, KK_MFX_FG_DILATE)
// come from the environment.
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "kk_mfx_channel.h"

#define OW 3456u
#define OH 2234u
#define IW 1728u
#define IH 1117u
static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

typedef struct { VkImage image; VkDeviceMemory mem; VkImageView view; uint32_t w, h; } Image;
typedef struct { VkBuffer buffer; VkDeviceMemory mem; void *map; } HostBuffer;
static VkPhysicalDevice pd;
static VkDevice dev;

static uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags) return i;
  return 0;
}

static Image makeImage(VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
  Image img = {.w = w, .h = h};
  VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                           .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                           .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
  CHECK(vkCreateImage(dev, &ici, NULL, &img.image) == VK_SUCCESS);
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev, img.image, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = memoryType(req.memoryTypeBits, 0)};
  vkAllocateMemory(dev, &mai, NULL, &img.mem);
  vkBindImageMemory(dev, img.image, img.mem, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img.image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                .subresourceRange = {aspect, 0, 1, 0, 1}};
  CHECK(vkCreateImageView(dev, &ivci, NULL, &img.view) == VK_SUCCESS);
  return img;
}

static HostBuffer hostBuffer(VkDeviceSize size) {
  HostBuffer b = {0};
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  vkCreateBuffer(dev, &bci, NULL, &b.buffer);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, b.buffer, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
    .memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  vkAllocateMemory(dev, &mai, NULL, &b.mem);
  vkBindBufferMemory(dev, b.buffer, b.mem, 0);
  vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map);
  return b;
}

static void upload(VkCommandBuffer cb, HostBuffer *src, Image *dst, VkImageAspectFlags aspect) {
  VkImageMemoryBarrier toDst = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = dst->image,
    .subresourceRange = {aspect, 0, 1, 0, 1}};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
  VkBufferImageCopy region = {.imageSubresource = {aspect, 0, 0, 1}, .imageExtent = {dst->w, dst->h, 1}};
  vkCmdCopyBufferToImage(cb, src->buffer, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

static uint16_t half(float f) { __fp16 h = (__fp16)f; uint16_t b; memcpy(&b, &h, 2); return b; }
static float unhalf(uint16_t b) { __fp16 h; memcpy(&h, &b, 2); return (float)h; }
static uint32_t pack(float r, float g, float b) {
  uint32_t R = (uint32_t)lrintf(fminf(fmaxf(r, 0), 1) * 1023), G = (uint32_t)lrintf(fminf(fmaxf(g, 0), 1) * 1023),
           B = (uint32_t)lrintf(fminf(fmaxf(b, 0), 1) * 1023);
  return R | (G << 10) | (B << 20) | (3u << 30);
}
/* Mean of the three channels' absolute differences, 0..1 */
static float pdiff(uint32_t a, uint32_t b) {
  float s = 0;
  for (int c = 0; c < 3; c++) s += fabsf((float)((a >> (10 * c)) & 1023) - (float)((b >> (10 * c)) & 1023));
  return s / (3 * 1023.0f);
}
static uint32_t at(const uint32_t *img, float x, float y) {
  int ix = (int)floorf(x), iy = (int)floorf(y);
  ix = ix < 0 ? 0 : ix >= (int)OW ? (int)OW - 1 : ix;
  iy = iy < 0 ? 0 : iy >= (int)OH ? (int)OH - 1 : iy;
  return img[(size_t)iy * OW + ix];
}

/* --- the synthetic scene, in output pixels --- */
static const float SX = 40.0f, SY = 300.0f; /* road scroll per frame: content moves right and down */
static const float CAR_X0 = 0.30f * OW, CAR_X1 = 0.70f * OW, CAR_Y0 = 0.45f * OH, CAR_Y1 = 0.86f * OH;
static int inCar(float x, float y) { return x >= CAR_X0 && x < CAR_X1 && y >= CAR_Y0 && y < CAR_Y1; }
static uint32_t road(float x, float y) {
  float v = 0.35f + 0.12f * sinf(x * 0.031f) * cosf(y * 0.027f) + 0.08f * sinf((x - y) * 0.011f);
  /* lane dashes: sharp edges a ghost would smear */
  if (fmodf(fabsf(y), 260.0f) < 120.0f && fabsf(fmodf(fabsf(x), 700.0f) - 350.0f) < 18.0f) v = 0.9f;
  return pack(v * 0.9f, v, v * 1.05f);
}
static uint32_t car(float x, float y) {
  float u = (x - CAR_X0) / (CAR_X1 - CAR_X0), w = (y - CAR_Y0) / (CAR_Y1 - CAR_Y0);
  float v = 0.08f + 0.04f * sinf(u * 40.0f);
  /* bright exhausts and bumper bars near the lower edge */
  if (w > 0.80f && w < 0.86f) v = 0.75f;
  if (w > 0.90f && w < 0.97f && (fmodf(u * 8.0f, 1.0f) < 0.35f)) v = 0.95f;
  return pack(v * 1.2f, v * 0.5f, v * 0.3f);
}
/* What the screen shows at time ft (frames; fractional for the truth) */
static uint32_t scene(float x, float y, float ft) {
  return inCar(x, y) ? car(x, y) : road(x - ft * SX, y - ft * SY);
}

typedef struct {
  double bandErr, restErr, bandGhost, occlErr;
  long bandN;
} SynthScore;

static SynthScore scoreSynth(const uint32_t *gen, float ft) {
  SynthScore s = {0};
  double restSum = 0, occlSum = 0;
  long restN = 0, occlN = 0, ghosts = 0;
  for (uint32_t y = 8; y < OH - 8; y += 2)
    for (uint32_t x = 8; x < OW - 8; x += 2) {
      const uint32_t g = gen[(size_t)y * OW + x];
      const uint32_t truth = scene(x, y, ft);
      const float d = pdiff(g, truth);
      const int band = !inCar(x, y) && x >= CAR_X0 && x < CAR_X1 && y >= CAR_Y1 && y < CAR_Y1 + SY * 0.5f;
      const int occl = !inCar(x, y) && x >= CAR_X0 && x < CAR_X1 && y < CAR_Y0 && y >= CAR_Y0 - SY * 0.5f;
      const int edge = y < SY * 0.5f + 8 || x < SX * 0.5f + 8;
      if (band) {
        s.bandErr += d;
        s.bandN++;
        /* the ghost: the previous frame half a motion back along the road's motion, where the car was */
        const float gx = x - 0.5f * SX, gy = y - 0.5f * SY;
        if (inCar(gx, gy) && pdiff(g, car(gx, gy)) < d) ghosts++;
      } else if (occl) {
        occlSum += d;
        occlN++;
      } else if (!edge) {
        restSum += d;
        restN++;
      }
    }
  s.bandErr /= s.bandN ? s.bandN : 1;
  s.restErr = restSum / (restN ? restN : 1);
  s.occlErr = occlSum / (occlN ? occlN : 1);
  s.bandGhost = (double)ghosts / (s.bandN ? s.bandN : 1);
  return s;
}

/* --- the Forza Horizon 6 dump --- */
static int readRaw(const char *dir, int e, const char *name, uint32_t w, uint32_t h, int fmt, void *dst, size_t size) {
  char path[1024];
  snprintf(path, sizeof(path), "%s/kk-dump-e%d-%s-%ux%u-vk%d.raw", dir, e, name, w, h, fmt);
  FILE *f = fopen(path, "rb");
  if (!f) { printf("can't open %s\n", path); return 0; }
  size_t got = fread(dst, 1, size, f);
  fclose(f);
  if (got != size) { printf("%s: %zu of %zu bytes\n", path, got, size); return 0; }
  return 1;
}

typedef struct { double bandGhost, bandErrGood, bandErrGhost, bottomErr, restErr; long bandN; } DumpScore;

/* mv: the current frame's motion in render pixels (current -> previous), interleaved */
static DumpScore scoreDump(const uint32_t *gen, const uint32_t *cur, const uint32_t *prev, const float *mv,
                           const float *depth) {
  DumpScore s = {0};
  long ghosts = 0, restN = 0, bottomN = 0;
  for (uint32_t y = 0; y < OH; y += 2)
    for (uint32_t x = 0; x < OW; x += 2) {
      const uint32_t g = gen[(size_t)y * OW + x];
      const float d = pdiff(g, cur[(size_t)y * OW + x]);
      if (y >= OH - 130) { s.bottomErr += d; bottomN++; }
      else { s.restErr += d; restN++; }
      /* The disocclusion band: fast surface here whose position half a motion back (in the previous frame) is
       * near-static nearer geometry */
      const uint32_t rx = x / 2, ry = y / 2;
      const float mx = mv[((size_t)ry * IW + rx) * 2], my = mv[((size_t)ry * IW + rx) * 2 + 1];
      if (hypotf(mx, my) < 40.0f) continue;
      const int px = (int)floorf(rx + 0.5f + 0.5f * mx), py = (int)floorf(ry + 0.5f + 0.5f * my);
      if (px < 0 || py < 0 || px >= (int)IW || py >= (int)IH) continue;
      const float pmx = mv[((size_t)py * IW + px) * 2], pmy = mv[((size_t)py * IW + px) * 2 + 1];
      if (hypotf(pmx, pmy) > 10.0f || depth[(size_t)py * IW + px] <= depth[(size_t)ry * IW + rx] * 1.02f) continue;
      const uint32_t ghost = at(prev, x + 0.5f * 2 * mx, y + 0.5f * 2 * my);
      const uint32_t good = at(cur, x - 0.5f * 2 * mx, y - 0.5f * 2 * my);
      const float dg = pdiff(g, ghost), dc = pdiff(g, good);
      s.bandErrGood += dc;
      s.bandErrGhost += dg;
      if (dg < dc) ghosts++;
      s.bandN++;
    }
  if (s.bandN) { s.bandErrGood /= s.bandN; s.bandErrGhost /= s.bandN; s.bandGhost = (double)ghosts / s.bandN; }
  s.bottomErr /= bottomN ? bottomN : 1;
  s.restErr /= restN ? restN : 1;
  return s;
}

int main(int argc, char **argv) {
  if (argc < 2 || (strcmp(argv[1], "synth") && strcmp(argv[1], "dump") && strcmp(argv[1], "bench")) ||
      (!strcmp(argv[1], "dump") && argc < 3)) {
    printf("usage: %s synth [outdir] | dump <dumpdir> [outdir] [--ui] | bench [n [k]]\n", argv[0]);
    return 2;
  }
  const int bench = !strcmp(argv[1], "bench");
  const int benchCount = bench && argc >= 3 ? atoi(argv[2]) : 200;
  const int benchBatch = bench && argc >= 4 ? atoi(argv[3]) : 1;
  const int synth = bench || !strcmp(argv[1], "synth");
  const char *dumpDir = synth ? NULL : argv[2];
  const char *outDir = NULL;
  int withUi = 0;
  for (int i = synth ? 2 : 3; i < argc && !bench; i++) {
    if (!strcmp(argv[i], "--ui")) withUi = 1;
    else outDir = argv[i];
  }

  VkInstance instance;
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  if (vkCreateInstance(&instanceInfo, NULL, &instance)) { printf("FAIL: no instance\n"); return 1; }
  uint32_t count = 1;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  const char *exts[] = {VK_NVX_BINARY_IMPORT_EXTENSION_NAME, VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = 2, .ppEnabledExtensionNames = exts};
  if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL: no device\n"); return 1; }
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);
  VkCommandPool pool;
  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                 .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  vkCreateCommandPool(dev, &cpi, NULL, &pool);
#define LOAD(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name); CHECK(name != NULL)
  LOAD(vkCreateCuModuleNVX);
  LOAD(vkCreateCuFunctionNVX);
  LOAD(vkCmdCuLaunchKernelNVX);
  LOAD(vkGetImageViewHandle64NVX);
  if (!vkCmdCuLaunchKernelNVX || !vkGetImageViewHandle64NVX) return 1;

  const VkImageUsageFlags in = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  const VkImageUsageFlags out = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  const VkFormat colorFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
  Image color = makeImage(colorFormat, OW, OH, in | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
  Image ui = makeImage(colorFormat, OW, OH, in | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
  Image depth = makeImage(VK_FORMAT_D32_SFLOAT_S8_UINT, IW, IH, in, VK_IMAGE_ASPECT_DEPTH_BIT);
  Image motion = makeImage(VK_FORMAT_R16G16_SFLOAT, IW, IH, in, VK_IMAGE_ASPECT_COLOR_BIT);
  Image output = makeImage(colorFormat, OW, OH, out, VK_IMAGE_ASPECT_COLOR_BIT);
  const size_t colorSize = (size_t)OW * OH * 4, inputSize = (size_t)IW * IH * 4;
  HostBuffer colorData = hostBuffer(colorSize), uiData = hostBuffer(colorSize), depthData = hostBuffer(inputSize),
             motionData = hostBuffer(inputSize), readback = hostBuffer(colorSize);
  uint32_t *prevColor = malloc(colorSize), *gen = malloc(colorSize);
  float *mvPixels = malloc((size_t)IW * IH * 8);

  VkCuModuleCreateInfoNVX cmci = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, .dataSize = strlen(KK_MFX_MODULE_MAGIC),
                                  .pData = KK_MFX_MODULE_MAGIC};
  VkCuModuleNVX cuModule = VK_NULL_HANDLE;
  CHECK(vkCreateCuModuleNVX(dev, &cmci, NULL, &cuModule) == VK_SUCCESS);
  VkCuFunctionCreateInfoNVX cfci = {VK_STRUCTURE_TYPE_CU_FUNCTION_CREATE_INFO_NVX, .module = cuModule,
                                    .pName = KK_MFX_FUNCTION_INTERPOLATE};
  VkCuFunctionNVX cuFunction = VK_NULL_HANDLE;
  CHECK(vkCreateCuFunctionNVX(dev, &cfci, NULL, &cuFunction) == VK_SUCCESS);
  Image *images[5] = {&color, &depth, &motion, &output, &ui};
  uint64_t handles[5];
  for (int i = 0; i < 5; i++) {
    VkImageViewHandleInfoNVX hi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_HANDLE_INFO_NVX, .imageView = images[i]->view,
                                   .descriptorType = i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE};
    handles[i] = vkGetImageViewHandle64NVX(dev, &hi);
  }
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);

  /* The dump: e2555 three times first, as MetalFX shows the current frame for the two frames after a reset */
  static const int dumpOrder[] = {0, 0, 0, 1, 2};
  const int frames = bench ? 3 : synth ? 6 : 5;
  double sums[5] = {0};
  int measured = 0;
  const int dumpBase = 2555;
  for (int f = 0; f < frames; f++) {
    uint32_t *c = colorData.map;
    uint16_t *m = motionData.map;
    float *d = depthData.map;
    memcpy(prevColor, c, colorSize);
    if (synth) {
      for (uint32_t y = 0; y < OH; y++)
        for (uint32_t x = 0; x < OW; x++) c[(size_t)y * OW + x] = scene(x, y, (float)f);
      /* road: was (SX, SY) output pixels up-left of here a frame ago; the car is still */
      const float rmx = -SX / 2 / (IW / 2.0f), rmy = -SY / 2 / -(IH / 2.0f);
      for (uint32_t y = 0; y < IH; y++)
        for (uint32_t x = 0; x < IW; x++) {
          const size_t i = (size_t)y * IW + x;
          const int carPixel = inCar(x * 2 + 1, y * 2 + 1);
          m[i * 2] = half(carPixel || !f ? 0.0f : rmx);
          m[i * 2 + 1] = half(carPixel || !f ? 0.0f : rmy);
          d[i] = carPixel ? 0.036f : 0.031f + 0.002f * y / IH;
        }
    } else {
      const int e = dumpBase + dumpOrder[f];
      if (!readRaw(dumpDir, e, "HUDLess", OW, OH, 64, c, colorSize) ||
          !readRaw(dumpDir, e, "Backbuffer", OW, OH, 64, uiData.map, colorSize) ||
          !readRaw(dumpDir, e, "MVecs", IW, IH, 83, m, inputSize) ||
          !readRaw(dumpDir, e, "Depth", IW, IH, 130, d, inputSize))
        return 1;
    }
    for (size_t i = 0; i < (size_t)IW * IH; i++) {
      mvPixels[i * 2] = unhalf(m[i * 2]) * (IW / 2.0f);
      mvPixels[i * 2 + 1] = unhalf(m[i * 2 + 1]) * -(IH / 2.0f);
    }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    upload(cb, &colorData, &color, VK_IMAGE_ASPECT_COLOR_BIT);
    upload(cb, &uiData, &ui, VK_IMAGE_ASPECT_COLOR_BIT);
    upload(cb, &depthData, &depth, VK_IMAGE_ASPECT_DEPTH_BIT);
    upload(cb, &motionData, &motion, VK_IMAGE_ASPECT_COLOR_BIT);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    struct kk_mfx_interpolate_params params = {
      .magic = KK_MFX_INTERPOLATE_MAGIC, .version = KK_MFX_INTERPOLATE_VERSION,
      .color = handles[0], .depth = handles[1], .motion = handles[2], .output = handles[3],
      .ui = (!synth && withUi) ? handles[4] : 0,
      .width = OW, .height = OH, .input_width = IW, .input_height = IH,
      .mv_scale_x = IW / 2.0f, .mv_scale_y = -(IH / 2.0f),
      .delta_time = 1.0f / 30, .near_plane = 0.2f, .far_plane = 50000, .fov = 0.770f, .aspect_ratio = 1.547f,
      .flags = KK_MFX_INTERPOLATE_DEPTH_INVERTED | (f == 0 ? KK_MFX_INTERPOLATE_RESET : 0),
    };
    VkCuLaunchInfoNVX li = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, .function = cuFunction, .gridDimX = 1, .gridDimY = 1,
                            .gridDimZ = 1, .blockDimX = 1, .blockDimY = 1, .blockDimZ = 1,
                            .paramCount = sizeof(params), .pParams = (const void *const *)&params};
    vkCmdCuLaunchKernelNVX(cb, &li);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {OW, OH, 1}};
    vkCmdCopyImageToBuffer(cb, output.image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &region);
    vkEndCommandBuffer(cb);
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);
    memcpy(gen, readback.map, colorSize);
    if (bench && f == frames - 1) {
      /* The same launch again and again, without uploads or readback */
      VkCommandBuffer lcb;
      vkAllocateCommandBuffers(dev, &cbai, &lcb);
      vkBeginCommandBuffer(lcb, &bi);
      params.flags = KK_MFX_INTERPOLATE_DEPTH_INVERTED;
      for (int b = 0; b < (benchBatch > 0 ? benchBatch : 1); b++) vkCmdCuLaunchKernelNVX(lcb, &li);
      vkEndCommandBuffer(lcb);
      VkSubmitInfo s2 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &lcb};
      struct timespec t0, t1;
      for (int warm = 0; warm < 10; warm++) { vkQueueSubmit(queue, 1, &s2, VK_NULL_HANDLE); vkQueueWaitIdle(queue); }
      clock_gettime(CLOCK_MONOTONIC, &t0);
      for (int i = 0; i < benchCount; i++) { vkQueueSubmit(queue, 1, &s2, VK_NULL_HANDLE); vkQueueWaitIdle(queue); }
      clock_gettime(CLOCK_MONOTONIC, &t1);
      const int per = benchBatch > 0 ? benchBatch : 1;
      printf("bench: %.3f ms per interpolation (%d, %d per submit, submit + wait each)\n",
             ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / benchCount / per,
             benchCount * per, per);
      break;
    }
    if (f == 0 || (!synth && f < 3)) continue;
    const int label = synth ? f : dumpBase + dumpOrder[f];
    if (outDir) {
      char path[1024];
      snprintf(path, sizeof(path), "%s/gen-%d.raw", outDir, label);
      FILE *fo = fopen(path, "wb");
      if (fo) { fwrite(gen, 1, colorSize, fo); fclose(fo); }
    }
    if (synth) {
      if (f < 2) continue; /* history warming up */
      SynthScore s = scoreSynth(gen, f - 0.5f);
      printf("frame %d: band err %.4f (ghost %.1f%% of %ld px)  rest err %.4f  occlusion-side err %.4f\n", label,
             s.bandErr, 100 * s.bandGhost, s.bandN, s.restErr, s.occlErr);
      sums[0] += s.bandErr; sums[1] += s.bandGhost; sums[2] += s.restErr; sums[3] += s.occlErr;
    } else {
      DumpScore s = scoreDump(gen, colorData.map, prevColor, mvPixels, d);
      printf("e%d: band %ld px, ghost %.1f%%, err vs current-along-motion %.4f, vs ghost source %.4f | bottom-130 vs "
             "real %.4f, rest %.4f\n", label, s.bandN, 100 * s.bandGhost, s.bandErrGood, s.bandErrGhost, s.bottomErr,
             s.restErr);
      sums[0] += s.bandErrGood; sums[1] += s.bandGhost; sums[2] += s.restErr; sums[3] += s.bottomErr;
    }
    measured++;
  }
  if (measured) {
    if (synth)
      printf("MEAN synth: band err %.4f ghost %.1f%% rest err %.4f occlusion-side err %.4f\n", sums[0] / measured,
             100 * sums[1] / measured, sums[2] / measured, sums[3] / measured);
    else
      printf("MEAN dump: band err vs current-along-motion %.4f ghost %.1f%% bottom-130 %.4f rest %.4f\n",
             sums[0] / measured, 100 * sums[1] / measured, sums[3] / measured, sums[2] / measured);
  }
  vkDestroyCommandPool(dev, pool, NULL);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "DONE", failures);
  return failures ? 1 : 0;
}
