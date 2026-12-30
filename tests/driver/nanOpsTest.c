// SPDX-License-Identifier: MIT
// nanOpsTest: which NaN-prone operations give NaN on this driver where IEEE (and NVIDIA/AMD practice) give a number.
// Each case runs one operation class from DOOM: The Dark Ages' material resolve shader (e2dc9bf7, whose store 17 is an
// octahedral encode of a half3 normal) on inputs around its failure point: zero, -0, float and half denormals, the half
// range limits, Inf. The CPU references are IEEE with half denormals kept (what NVIDIA and AMD do for float16) and the
// same with float32 denormals flushed (allowed: this driver reports no float32 denormal preserve). A case FAILs when the
// GPU gives NaN and neither reference does, or when a half-precision result is flushed to 0 / blown up where the
// reference keeps a finite non-zero half; cases the spec leaves undefined (sqrt/log/rsqrt of negatives, pow(x<0)) are
// listed but never fail. Prints one line per op class: cases, metal-only NaN, flush/denormal differences.
//   shader: glslangValidator -V --target-env vulkan1.2 nanOpsTest.comp -o nanOpsTest.comp.spv
//   -v: print every differing case
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t op, a, b, c; } Case;
enum { NOPS = 23 };
static const char *opName[NOPS] = {
  "h*h", "sqrt(h)", "h3/sqrt(dot) game", "h3/(sqrt+1e-4)", "normalize(h3)", "store17 h3norm+oct",
  "normalize(v3)", "x*rsqrt(x)", "sqrt(x)", "x/y", "h/h", "pow(x,y)", "pow(h,h)", "rsqrt(x)", "f->h->f", "x*y",
  "log2(x)", "rsqrt(h)", "length(v3)", "oct(v3)", "v3/sqrt(dot)", "h*h2", "tangent decode"};

static uint32_t memType(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}

static VkBuffer newBuffer(VkDevice dev, VkPhysicalDevice pd, VkDeviceSize size, VkDeviceMemory *mem, void **map) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
  VkBuffer buf;
  vkCreateBuffer(dev, &bci, NULL, &buf);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(dev, buf, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                              .memoryTypeIndex = memType(pd, req.memoryTypeBits,
                                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  vkAllocateMemory(dev, &mai, NULL, mem);
  vkBindBufferMemory(dev, buf, *mem, 0);
  vkMapMemory(dev, *mem, 0, VK_WHOLE_SIZE, 0, map);
  return buf;
}

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// The reference: _Float16 arithmetic on the CPU keeps half denormals (FZ16 off); ftz32 flushes float32 denormals
static bool ftz32;
static float fl(float x) { return (ftz32 && x != 0 && fabsf(x) < 0x1p-126f) ? copysignf(0.0f, x) : x; }
typedef _Float16 h16;
static h16 H(float x) { return (h16)fl(x); }
static h16 hsqrt(h16 x) { return (h16)sqrtf((float)x); }

static void octEncode(float x, float y, float z, float *o) {
  float d = fl(fl(fabsf(x) + fabsf(y)) + fabsf(z));
  float px = fl(x / d), py = fl(y / d), pz = fl(z / d);
  if (pz >= 0) { o[0] = px; o[1] = py; return; }
  o[0] = px >= 0 ? 1 - fabsf(py) : -(1 - fabsf(py));
  o[1] = py >= 0 ? 1 - fabsf(px) : -(1 - fabsf(px));
}

// Reference result of one case; *undef: the spec leaves the result undefined (never a failure)
static void reference(const Case *k, float *o, bool *undef) {
  const float a = fl(bitsf(k->a)), b = fl(bitsf(k->b)), c = fl(bitsf(k->c));
  o[0] = o[1] = o[2] = o[3] = 0;
  *undef = false;
  switch (k->op) {
  case 0: { h16 h = H(a); o[0] = (float)(h16)(h * h); break; }
  case 1: { h16 h = H(a); o[0] = (float)hsqrt(h); *undef = h < 0; break; }
  case 2: case 3: case 5: {
    h16 x = H(a), y = H(b), z = H(c);
    h16 l = hsqrt((h16)((h16)(z * z) + (h16)((h16)(y * y) + (h16)(x * x))));
    if (k->op == 3) l = (h16)(l + (h16)9.9957e-05f);
    float n[3] = {(float)(h16)(x / l), (float)(h16)(y / l), (float)(h16)(z / l)};
    if (k->op == 5) octEncode(n[0], n[1], n[2], o);
    else { o[0] = n[0]; o[1] = n[1]; o[2] = n[2]; }
    break; }
  case 4: {
    h16 x = H(a), y = H(b), z = H(c);
    h16 l = hsqrt((h16)((h16)(x * x) + (h16)((h16)(y * y) + (h16)(z * z))));
    o[0] = (float)(h16)(x / l); o[1] = (float)(h16)(y / l); o[2] = (float)(h16)(z / l);
    break; }
  case 6: case 20: {
    float l = sqrtf(fl(fl(c * c) + fl(fl(b * b) + fl(a * a))));
    o[0] = fl(a / l); o[1] = fl(b / l); o[2] = fl(c / l);
    break; }
  case 7: o[0] = fl(a * fl(1 / sqrtf(a))); *undef = a <= 0; break;
  case 8: o[0] = sqrtf(a); *undef = a < 0; break;
  // division is only specified for a divisor in [2^-126, 2^126] (half: its normal range)
  case 9: o[0] = fl(a / b); *undef = !(fabsf(b) >= 0x1p-126f && fabsf(b) <= 0x1p126f); break;
  case 10: o[0] = (float)(h16)(H(a) / H(b)); *undef = !(fabsf((float)H(b)) >= 0x1p-14f && fabsf((float)H(b)) <= 65504.0f); break;
  case 11: o[0] = fl(powf(a, b)); *undef = a < 0 || (a == 0 && b <= 0); break;
  case 12: { h16 x = H(a), y = H(b); o[0] = (float)(h16)powf((float)x, (float)y); *undef = x < 0 || (x == 0 && y <= 0); break; }
  case 13: o[0] = fl(1 / sqrtf(a)); *undef = a <= 0; break;
  case 14: o[0] = (float)H(a); break;
  case 15: o[0] = fl(a * b); break;
  case 16: o[0] = log2f(a); *undef = a < 0; break;
  case 17: { h16 h = H(a); o[0] = (float)(h16)(1.0f / sqrtf((float)h)); *undef = h <= 0; break; }
  case 18: o[0] = sqrtf(fl(fl(a * a) + fl(b * b) + fl(c * c))); break;
  case 19: octEncode(a, b, c, o); break;
  case 21: { h16 x = H(a), y = H(b); o[0] = (float)(h16)(x * y); break; }
  case 22: { volatile float x = a / 65535.0f * 2.0f - 1.0f, y = b / 65535.0f * 2.0f - 1.0f, xx = x * x, yy = y * y;
    o[0] = 1.0f - (xx + yy); o[1] = sqrtf(o[0]); *undef = o[0] < 0; break; }
  }
}

static bool anyNan(const float *v) { return isnan(v[0]) || isnan(v[1]) || isnan(v[2]) || isnan(v[3]); }
static bool halfOp(uint32_t op) { return op <= 5 || op == 10 || op == 12 || op == 14 || op == 17 || op == 21; }

int main(int argc, char **argv) {
  const bool verbose = argc > 1 && !strcmp(argv[1], "-v");
  static const float V[] = {0.0f, -0.0f, 1e-40f, -1e-40f, 1e-30f, 1e-8f, 6e-8f, 1e-6f, 1e-5f, 3e-5f, 6.1e-5f, 1e-4f,
                            2e-4f, 5e-4f, 1e-3f, 3e-3f, 7.8e-3f, 1e-2f, 0.1f, 1.0f, -1.0f, 255.0f, 256.0f, 300.0f,
                            65504.0f, 70000.0f, 1e20f, 1.7e38f, 3e38f, INFINITY, -INFINITY, -1e-7f, -1e-3f};
  enum { NV = sizeof(V) / sizeof(V[0]) };
  static Case cases[40000];
  int n = 0;
  for (uint32_t op = 0; op < NOPS; op++) {
    const bool tri = op == 2 || op == 3 || op == 4 || op == 5 || op == 6 || op == 18 || op == 19 || op == 20;
    const bool bin = op == 9 || op == 10 || op == 11 || op == 12 || op == 15 || op == 21;
    for (int i = 0; i < NV; i++) {
      if (tri) {
        const float v = V[i];
        const float t[][3] = {{v, v, v}, {v, 0, 0}, {0, v, 0}, {0, 0, v}, {v, -v, 0.5f * v}, {v, 0.5f * v, -0.25f * v},
                              {-v, 0, -v}, {v, 1e-3f, 0}, {v, -1e-4f, 2e-4f}};
        for (int j = 0; j < 9; j++) cases[n++] = (Case){op, fbits(t[j][0]), fbits(t[j][1]), fbits(t[j][2])};
      } else if (bin) {
        for (int j = 0; j < NV; j++) cases[n++] = (Case){op, fbits(V[i]), fbits(V[j]), 0};
      } else {
        cases[n++] = (Case){op, fbits(V[i]), 0, 0};
      }
    }
  }
  // op 22: 16-bit quantized unit tangents in the plane (x^2 + y^2 = 1 before rounding), the frames that decode to
  // sqrt(1 - (x^2 + y^2)) of a value a rounding step either side of 0
  const int sweep0 = n;
  for (int j = 0; j < 16384; j++) {
    const double th = j * (2 * M_PI / 16384);
    const float u = (float)lround((cos(th) + 1) / 2 * 65535), v = (float)lround((sin(th) + 1) / 2 * 65535);
    cases[n++] = (Case){22, fbits(u), fbits(v), 0};
  }
  const int sweep1 = n;
  const int N = (n + 63) & ~63;
  for (int i = n; i < N; i++) cases[i] = (Case){99, 0, 0, 0};

  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .shaderFloat16 = VK_TRUE};
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1,
                            .pQueueCreateInfos = &q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL: device\n"); return 2; }
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);

  VkDeviceMemory inMem, outMem;
  Case *in;
  float *out;
  VkBuffer inBuf = newBuffer(dev, pd, N * sizeof(Case), &inMem, (void **)&in);
  VkBuffer outBuf = newBuffer(dev, pd, N * 16, &outMem, (void **)&out);
  memcpy(in, cases, N * sizeof(Case));
  memset(out, 0xff, N * 16);

  VkDescriptorSetLayoutBinding bindings[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                              {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2,
                                           .pBindings = bindings};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &dsl};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  static uint32_t spv[65536];
  FILE *f = fopen("nanOpsTest.comp.spv", "rb");
  if (!f) { printf("FAIL: nanOpsTest.comp.spv missing\n"); return 1; }
  const size_t spvSize = fread(spv, 1, sizeof(spv), f);
  fclose(f);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);
  VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
              .module = module, .pName = "main"},
    .layout = layout};
  VkPipeline pipeline;
  if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline)) { printf("FAIL: pipeline\n"); return 1; }
  VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
                                     .pPoolSizes = &ps};
  VkDescriptorPool dpool;
  vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool,
                                      .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set;
  vkAllocateDescriptorSets(dev, &dsai, &set);
  VkDescriptorBufferInfo dbi[2] = {{inBuf, 0, VK_WHOLE_SIZE}, {outBuf, 0, VK_WHOLE_SIZE}};
  VkWriteDescriptorSet w[2] = {
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[0]},
    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[1]}};
  vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool cmdPool;
  vkCreateCommandPool(dev, &cpi, NULL, &cmdPool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmdPool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cb, &bi);
  vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdDispatch(cb, N / 64, 1, 1);
  vkEndCommandBuffer(cb);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
  vkQueueWaitIdle(queue);

  int total[NOPS] = {0}, metalNan[NOPS] = {0}, undefNan[NOPS] = {0}, flush[NOPS] = {0}, refNanAll[NOPS] = {0};
  int fails = 0;
  for (int i = 0; i < n; i++) {
    const Case *k = &cases[i];
    float r[4], rf[4], *g = &out[i * 4];
    bool undef, undef2;
    ftz32 = false; reference(k, r, &undef);
    ftz32 = true; reference(k, rf, &undef2);
    total[k->op]++;
    const bool gN = anyNan(g), rN = anyNan(r), fN = anyNan(rf);
    if (rN && fN) refNanAll[k->op]++;
    bool bad = false;
    const char *why = "";
    if (gN && !rN && !fN) {
      if (undef) { undefNan[k->op]++; why = "NaN (undefined input)"; }
      else { metalNan[k->op]++; bad = true; why = "METAL-ONLY NaN"; }
    } else if (halfOp(k->op) && !gN) {
      // half denormal handling: the reference keeps a finite non-zero component, the GPU makes it 0 or Inf
      for (int c = 0; c < 3; c++)
        if (isfinite(r[c]) && r[c] != 0 && fabsf(r[c]) < 1e-3f && (g[c] == 0 || isinf(g[c])) && !undef) {
          flush[k->op]++; bad = true; why = "half denormal flushed"; break;
        }
    }
    fails += bad;
    if ((bad || (verbose && *why)) && (verbose || metalNan[k->op] + flush[k->op] <= 4))
      printf("  op %2u %-20s in (%g, %g, %g): gpu (%g, %g, %g) ref (%g, %g, %g) ftz32-ref (%g, %g, %g)  %s\n", k->op,
             opName[k->op], bitsf(k->a), bitsf(k->b), bitsf(k->c), g[0], g[1], g[2], r[0], r[1], r[2], rf[0], rf[1],
             rf[2], why);
  }
  // decode sweep: negative arguments (NaN without a clamp) on the GPU, in IEEE (true divide, no fma) and in the
  // usual vendor lowering (multiply by the reciprocal, fma)
  int gNeg = 0, gNan = 0, iNeg = 0, vNeg = 0;
  for (int i = sweep0; i < sweep1; i++) {
    const float u = bitsf(cases[i].a), v = bitsf(cases[i].b);
    volatile float x = u / 65535.0f * 2.0f - 1.0f, y = v / 65535.0f * 2.0f - 1.0f, xx = x * x, yy = y * y;
    iNeg += 1.0f - (xx + yy) < 0;
    const float r = 1.0f / 65535.0f, xm = u * r * 2.0f - 1.0f, ym = v * r * 2.0f - 1.0f;
    vNeg += 1.0f - fmaf(xm, xm, ym * ym) < 0;
    gNeg += out[i * 4] < 0;
    gNan += isnan(out[i * 4 + 1]);
  }
  printf("tangent decode sweep (%d in-plane frames): negative 1-(x^2+y^2): GPU %d, IEEE %d, rcp+fma %d; GPU sqrt NaN %d\n",
         sweep1 - sweep0, gNeg, iNeg, vNeg, gNan);
  printf("%-22s %6s %10s %10s %10s %10s\n", "op", "cases", "metalNaN", "flushHalf", "undefNaN", "NaN-all");
  for (int op = 0; op < NOPS; op++)
    printf("%2d %-19s %6d %10d %10d %10d %10d\n", op, opName[op], total[op], metalNan[op], flush[op], undefNan[op],
           refNanAll[op]);
  printf("%s: %d cases, %d differ from IEEE/NVIDIA-style results\n", fails ? "FAIL" : "PASS", n, fails);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return fails ? 1 : 0;
}
