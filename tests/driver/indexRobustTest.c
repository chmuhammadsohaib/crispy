// SPDX-License-Identifier: MIT
// indexRobustTest: out-of-bounds 16-bit index reads with robustBufferAccess2 (KK_WORKAROUND_13, FB23291220).
// vkd3d-proton binds D3D12 index buffer views with vkCmdBindIndexBuffer2KHR at their exact SizeInBytes and
// BufferLocation, so a 16-bit view can have a size or an address that is 2 mod 4. Metal 4's index bounds check
// was wrong there (KK_WORKAROUND_13 unrolls every such indirect draw). This draws one point per index, each
// counted by its vertex index in a fragment shader atomic, for bindings (offset, size) with every alignment
// mod 4, through direct, indirect (2 draws, 2 instances) and indirect-count draws, partly or fully out of
// bounds. The index buffer holds 0x8000 + position everywhere, so an index read past the bound size shows up
// as a count at 0x8000+; robustness2 says it must read 0 (a count at index 0). Every count is checked.
// The driver default (KK_INDEX_ROBUSTNESS=fast) fails the 20 out-of-bounds indirect cases past an end 2 mod 4 by
// design (they read the neighbour index); KK_EXACT=1 or KK_INDEX_ROBUSTNESS=end must pass all 120.
// Run with and without MESA_KK_DISABLE_WORKAROUNDS=13 (and MTL_DEBUG_LAYER=1). KK_ICB_DRAWS=1 sends the
// indirect-count draws through the GPU-built draw path when they don't need an unroll.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define VKCHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL line %d: %s -> %d\n", __LINE__, #x, r_); exit(1); } } while (0)

static VkDevice dev;
static VkPhysicalDevice pd;
static VkQueue queue;
static int failures, messages;

static VKAPI_ATTR VkBool32 VKAPI_CALL onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT types,
                                                const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
  if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) { printf("VALIDATION: %s\n", data->pMessage); messages++; }
  return VK_FALSE;
}

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return 0;
}
static VkBuffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map) {
  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
  VkBuffer b; VKCHECK(vkCreateBuffer(dev, &bci, NULL, &b));
  VkMemoryRequirements r; vkGetBufferMemoryRequirements(dev, b, &r);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size,
                              .memoryTypeIndex = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  VkDeviceMemory m; VKCHECK(vkAllocateMemory(dev, &mai, NULL, &m)); VKCHECK(vkBindBufferMemory(dev, b, m, 0));
  VKCHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map));
  return b;
}
static VkShaderModule shader(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) { printf("FAIL: %s missing\n", path); exit(1); }
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  uint32_t *code = malloc(n); fread(code, 1, n, f); fclose(f);
  VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = code};
  VkShaderModule m; VKCHECK(vkCreateShaderModule(dev, &ci, NULL, &m)); free(code); return m;
}

#define IB_SIZE 4096u
#define COUNTS 65536u
enum kind { DIRECT, INDIRECT, INDIRECT_COUNT };
static const char *kindName[] = {"direct", "indirect", "indirect-count"};

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  const char *iext[] = {VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME, VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
  const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
  bool validation = !getenv("NO_VALIDATION");
  uint32_t layerCount = 0; vkEnumerateInstanceLayerProperties(&layerCount, NULL);
  VkLayerProperties lp[64]; if (layerCount > 64) layerCount = 64; vkEnumerateInstanceLayerProperties(&layerCount, lp);
  bool haveLayer = false;
  for (uint32_t i = 0; i < layerCount; i++) haveLayer |= !strcmp(lp[i].layerName, layers[0]);
  validation &= haveLayer;
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                              .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR, .enabledExtensionCount = 2,
                              .ppEnabledExtensionNames = iext, .enabledLayerCount = validation ? 1 : 0, .ppEnabledLayerNames = layers};
  VkInstance inst; VKCHECK(vkCreateInstance(&ici, NULL, &inst));
  PFN_vkCreateDebugUtilsMessengerEXT createMessenger = (void *)vkGetInstanceProcAddr(inst, "vkCreateDebugUtilsMessengerEXT");
  VkDebugUtilsMessengerCreateInfoEXT dci = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
    .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
    .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, .pfnUserCallback = onMessage};
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  if (createMessenger) createMessenger(inst, &dci, NULL, &messenger);
  printf("validation layer: %s\n", validation ? "on" : "off");

  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd); CHECK(n == 1);

  VkPhysicalDeviceRobustness2FeaturesEXT rob2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, .robustBufferAccess2 = VK_TRUE};
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &rob2, .dynamicRendering = VK_TRUE};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13, .drawIndirectCount = VK_TRUE};
  VkPhysicalDeviceMaintenance5FeaturesKHR m5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, .pNext = &f12, .maintenance5 = VK_TRUE};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &m5,
    .features = {.robustBufferAccess = VK_TRUE, .fragmentStoresAndAtomics = VK_TRUE, .multiDrawIndirect = VK_TRUE, .largePoints = VK_FALSE}};
  const char *dext[] = {VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_EXTENSION_NAME};
  float prio = 1;
  VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci2 = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                             .enabledExtensionCount = 2, .ppEnabledExtensionNames = dext};
  VKCHECK(vkCreateDevice(pd, &dci2, NULL, &dev));
  vkGetDeviceQueue(dev, 0, 0, &queue);
  PFN_vkCmdBindIndexBuffer2KHR bindIndexBuffer2 = (void *)vkGetDeviceProcAddr(dev, "vkCmdBindIndexBuffer2KHR");
  CHECK(bindIndexBuffer2);

  // Index buffer: 0x8000 + position (in 16-bit units) everywhere, so any read shows where it came from
  uint16_t *ib; VkBuffer ibuf = buffer(IB_SIZE, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, (void **)&ib);
  for (uint32_t i = 0; i < IB_SIZE / 2; i++) ib[i] = (uint16_t)(0x8000u + i);
  uint32_t *counts; VkBuffer cbuf = buffer(COUNTS * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&counts);
  VkDrawIndexedIndirectCommand *ind; VkBuffer indbuf = buffer(4096, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&ind);

  // Colour target (1x1), unused except as the pass's attachment
  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
  VkImage img; VKCHECK(vkCreateImage(dev, &imci, NULL, &img));
  VkMemoryRequirements ir; vkGetImageMemoryRequirements(dev, img, &ir);
  VkMemoryAllocateInfo imai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = ir.size,
                               .memoryTypeIndex = memType(ir.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
  // (host visible: under MTL_DEBUG_LAYER=1 the driver's private DEVICE_LOCAL type asserts in kk_alloc_bo's
  // [MTLBuffer contents] on a private heap)
  VkDeviceMemory imem; VKCHECK(vkAllocateMemory(dev, &imai, NULL, &imem)); VKCHECK(vkBindImageMemory(dev, img, imem, 0));
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  VkImageView view; VKCHECK(vkCreateImageView(dev, &ivci, NULL, &view));

  VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
  VkDescriptorSetLayout dsl; VKCHECK(vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl));
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
  VkPipelineLayout layout; VKCHECK(vkCreatePipelineLayout(dev, &plci, NULL, &layout));
  VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
  VkDescriptorPool dp; VKCHECK(vkCreateDescriptorPool(dev, &dpci, NULL, &dp));
  VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl};
  VkDescriptorSet set; VKCHECK(vkAllocateDescriptorSets(dev, &dsai, &set));
  VkDescriptorBufferInfo dbi = {cbuf, 0, VK_WHOLE_SIZE};
  VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
                            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
  vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);

  VkPipelineShaderStageCreateInfo st[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader("indexRobustTest.vert.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader("indexRobustTest.frag.spv"), .pName = "main"}};
  VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
  VkViewport vp = {0, 0, 1, 1, 0, 1}; VkRect2D sc = {{0, 0}, {1, 1}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
  VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
  VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo prci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
  VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &prci, .stageCount = 2, .pStages = st,
    .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
    .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = layout};
  VkPipeline pipe; VKCHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
  VkCommandPool pool; VKCHECK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1};
  VkCommandBuffer cmd; VKCHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd));
  VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence; VKCHECK(vkCreateFence(dev, &fci, NULL, &fence));

  // Bindings (byte offset, byte size): every combination of address and size mod 4
  static const struct { uint32_t offset, size; } binds[] = {
    {0, 16}, {0, 14}, {2, 16}, {2, 14}, {6, 10}, {4, 2}, {2, 2}, {1024, 34}, {1026, 30}, {0, 4094},
  };
  uint32_t *expect = calloc(COUNTS, 4);
  int cases = 0;
  for (uint32_t bi = 0; bi < sizeof(binds) / sizeof(binds[0]); bi++) {
    const uint32_t off = binds[bi].offset, size = binds[bi].size, els = size / 2, base = 0x8000u + off / 2;
    // Draws (firstIndex, indexCount, instanceCount): all in bounds, the end crossing the bound, fully out of
    // bounds, and one that ends exactly at the bound
    const VkDrawIndexedIndirectCommand draws[][3] = {
      {{els + 3, 1, 0, 0, 0}},
      {{4, 1, els > 0 ? els - 1 : 0, 0, 0}, {2, 2, els, 0, 0}},
      {{els, 1, 0, 0, 0}, {3, 1, els + 5, 0, 0}, {1, 3, els > 0 ? els - 1 : 0, 0, 0}},
      {{els, 2, 0, 0, 0}},
    };
    const uint32_t drawCounts[] = {1, 2, 3, 1};
    for (int kind = DIRECT; kind <= INDIRECT_COUNT; kind++) {
      for (uint32_t di = 0; di < 4; di++) {
        const uint32_t dc = drawCounts[di];
        memset(expect, 0, COUNTS * 4);
        for (uint32_t d = 0; d < dc; d++) {
          const VkDrawIndexedIndirectCommand *c = &draws[di][d];
          for (uint32_t i = c->firstIndex; i < c->firstIndex + c->indexCount; i++)
            expect[i < els ? base + i : 0] += c->instanceCount;
        }
        memcpy(ind, draws[di], sizeof(draws[di]));
        ((uint32_t *)ind)[256] = dc; // the count for indirect-count, at byte 1024

        VKCHECK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VKCHECK(vkBeginCommandBuffer(cmd, &cbbi));
        vkCmdFillBuffer(cmd, cbuf, 0, VK_WHOLE_SIZE, 0);
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        VkImageMemoryBarrier imb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = img,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &imb);
        VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
          .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {1, 1}}, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &att};
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
        bindIndexBuffer2(cmd, ibuf, off, size, VK_INDEX_TYPE_UINT16);
        if (kind == DIRECT) {
          for (uint32_t d = 0; d < dc; d++) {
            const VkDrawIndexedIndirectCommand *c = &draws[di][d];
            vkCmdDrawIndexed(cmd, c->indexCount, c->instanceCount, c->firstIndex, 0, 0);
          }
        } else if (kind == INDIRECT) {
          vkCmdDrawIndexedIndirect(cmd, indbuf, 0, dc, sizeof(VkDrawIndexedIndirectCommand));
        } else {
          vkCmdDrawIndexedIndirectCount(cmd, indbuf, 0, indbuf, 1024, dc + 1, sizeof(VkDrawIndexedIndirectCommand));
        }
        vkCmdEndRendering(cmd);
        VkMemoryBarrier hb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
        VKCHECK(vkEndCommandBuffer(cmd));
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
        VKCHECK(vkQueueSubmit(queue, 1, &si, fence));
        VKCHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull));
        VKCHECK(vkResetFences(dev, 1, &fence));

        int bad = 0;
        for (uint32_t i = 0; i < COUNTS; i++) {
          if (counts[i] != expect[i]) {
            if (bad < 4)
              printf("  bind off %u size %u %s draw set %u: index 0x%x count %u, expected %u%s\n", off, size, kindName[kind], di,
                     i, counts[i], expect[i], i >= 0x8000u && expect[i] == 0 ? " (read past the bound size)" : "");
            bad++;
          }
        }
        if (bad) { printf("FAIL bind off %u size %u %s draw set %u: %d wrong counts\n", off, size, kindName[kind], di, bad); failures++; }
        cases++;
      }
    }
  }
  vkDeviceWaitIdle(dev);
  printf("%d cases, %d failed, %d validation messages\n", cases, failures, messages);
  printf(failures || messages ? "FAIL\n" : "PASS\n");
  return failures || messages ? 1 : 0;
}
