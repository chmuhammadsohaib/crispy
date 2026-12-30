// SPDX-License-Identifier: MIT
// cmdAllocShareTest [rounds=400] [tiny=48] [passes=3000]: recording into a command pool while earlier command buffers
// of the same pool are still executing must not break Metal's command allocator accounting.
//   clang -O2 -I/opt/homebrew/include cmdAllocShareTest.c -L/opt/homebrew/lib -lvulkan -Wl,-rpath,/opt/homebrew/lib \
//     -o cmdAllocShareTest
// Red Dead Redemption 2 (Vulkan) aborted about once in four runs with
//   Assertion failed: (_allocatedSize == 0), function -[IOGPUMetalDeviceShmemPool dealloc]
// Cause (tests/metal/allocShareRaceTest.m shows it on Metal alone): a Metal 4 command buffer that grows while it is
// encoded adds to its allocator's storage count without the lock that a completing command buffer of the same
// allocator holds when it subtracts; an update is lost and the allocator asserts when it is released.
// Each round: a new pool; <tiny> small command buffers are recorded and submitted one by one without waiting; at once
// a large one (<passes> render passes and fills) is recorded in the same pool and submitted; wait; destroy the pool.
// The driver releases the pool's allocators a little later (and the rest at vkDestroyDevice): an abort = FAIL.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
int main(int argc, char **argv) {
  int rounds = argc > 1 ? atoi(argv[1]) : 400, tiny = argc > 2 ? atoi(argv[2]) : 48, passes = argc > 3 ? atoi(argv[3]) : 3000;
  VkInstance inst; VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai};
  CHECK(vkCreateInstance(&ici, NULL, &inst) == VK_SUCCESS);
  uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd); CHECK(n == 1);
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
  VkDevice dev; CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);

  VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 1 << 20, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  VkBuffer buf; CHECK(vkCreateBuffer(dev, &bci, NULL, &buf) == VK_SUCCESS);
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, buf, &mr);
  uint32_t type = 0; while (!(mr.memoryTypeBits & (1u << type))) type++;
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = type};
  VkDeviceMemory bmem; CHECK(vkAllocateMemory(dev, &mai, NULL, &bmem) == VK_SUCCESS);
  CHECK(vkBindBufferMemory(dev, buf, bmem, 0) == VK_SUCCESS);

  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
    .extent = {64, 64, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
  VkImage img; CHECK(vkCreateImage(dev, &imci, NULL, &img) == VK_SUCCESS);
  vkGetImageMemoryRequirements(dev, img, &mr);
  type = 0; while (!(mr.memoryTypeBits & (1u << type))) type++;
  mai.allocationSize = mr.size; mai.memoryTypeIndex = type;
  VkDeviceMemory imem; CHECK(vkAllocateMemory(dev, &mai, NULL, &imem) == VK_SUCCESS);
  CHECK(vkBindImageMemory(dev, img, imem, 0) == VK_SUCCESS);
  VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  VkImageView view; CHECK(vkCreateImageView(dev, &vci, NULL, &view) == VK_SUCCESS);
  VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
  VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {64, 64}}, .layerCount = 1,
    .colorAttachmentCount = 1, .pColorAttachments = &att};

  VkCommandBuffer *cbs = calloc(tiny + 1, sizeof(*cbs));
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  for (int r = 0; r < rounds; r++) {
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool; CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = (uint32_t)tiny + 1};
    CHECK(vkAllocateCommandBuffers(dev, &cai, cbs) == VK_SUCCESS);
    for (int k = 0; k < tiny; k++) {
      CHECK(vkBeginCommandBuffer(cbs[k], &bi) == VK_SUCCESS);
      vkCmdFillBuffer(cbs[k], buf, (VkDeviceSize)(k % 256) * 4096, 4096, (uint32_t)k);
      CHECK(vkEndCommandBuffer(cbs[k]) == VK_SUCCESS);
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cbs[k]};
      CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    }
    VkCommandBuffer big = cbs[tiny];
    CHECK(vkBeginCommandBuffer(big, &bi) == VK_SUCCESS);
    for (int i = 0; i < passes; i++) {
      vkCmdBeginRendering(big, &ri);
      vkCmdEndRendering(big);
      vkCmdFillBuffer(big, buf, (VkDeviceSize)(i % 256) * 4096, 4096, (uint32_t)i);
    }
    CHECK(vkEndCommandBuffer(big) == VK_SUCCESS);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &big};
    CHECK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(vkQueueWaitIdle(q) == VK_SUCCESS);
    vkDestroyCommandPool(dev, pool, NULL);
    if (r % 50 == 0) { printf("round %d of %d\n", r, rounds); fflush(stdout); }
  }
  vkDeviceWaitIdle(dev);
  vkDestroyImageView(dev, view, NULL); vkDestroyImage(dev, img, NULL); vkFreeMemory(dev, imem, NULL);
  vkDestroyBuffer(dev, buf, NULL); vkFreeMemory(dev, bmem, NULL);
  vkDestroyDevice(dev, NULL); vkDestroyInstance(inst, NULL);
  printf("PASS: %d rounds\n", rounds);
  return 0;
}
