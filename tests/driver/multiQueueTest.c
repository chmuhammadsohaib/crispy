// SPDX-License-Identifier: MIT
// multiQueueTest: with KK_QUEUE_COUNT=2 the queue family has two queues; work on queue 1 signals a timeline
// semaphore that queue 0 waits on, so queue 0's copy sees queue 1's fill. Unset, the driver's default 2 applies;
// KK_QUEUE_COUNT=1 leaves one queue.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  uint32_t familyCount = 1;
  VkQueueFamilyProperties family;
  vkGetPhysicalDeviceQueueFamilyProperties(pd, &familyCount, &family);
  const char *env = getenv("KK_QUEUE_COUNT");
  uint32_t expected = env ? (uint32_t)atoi(env) : 2;
  printf("queue family 0: %u queue(s), expected %u\n", family.queueCount, expected);
  CHECK(family.queueCount == expected);
  if (family.queueCount < 2) {
    printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
  }

  float prios[2] = {1, 1};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE};
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 2, .pQueuePriorities = prios};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
  VkDevice dev;
  CHECK(vkCreateDevice(pd, &dci, NULL, &dev) == VK_SUCCESS);
  VkQueue queues[2];
  vkGetDeviceQueue(dev, 0, 0, &queues[0]);
  vkGetDeviceQueue(dev, 0, 1, &queues[1]);
  CHECK(queues[0] && queues[1] && queues[0] != queues[1]);

  VkBuffer buffers[2];
  VkDeviceMemory mems[2];
  uint32_t *maps[2];
  for (int i = 0; i < 2; i++) {
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 1 << 20,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    vkCreateBuffer(dev, &bci, NULL, &buffers[i]);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buffers[i], &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t type = 0;
    while (!(req.memoryTypeBits & (1u << type)) || !(mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) type++;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    vkAllocateMemory(dev, &mai, NULL, &mems[i]);
    vkBindBufferMemory(dev, buffers[i], mems[i], 0);
    vkMapMemory(dev, mems[i], 0, VK_WHOLE_SIZE, 0, (void **)&maps[i]);
    maps[i][0] = maps[i][(1 << 18) - 1] = 0;
  }
  VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
  VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
  VkSemaphore sem;
  vkCreateSemaphore(dev, &sci, NULL, &sem);
  VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool pool;
  vkCreateCommandPool(dev, &cpi, NULL, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
  VkCommandBuffer cbs[2];
  vkAllocateCommandBuffers(dev, &cbai, cbs);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cbs[1], &bi);
  vkCmdFillBuffer(cbs[1], buffers[0], 0, VK_WHOLE_SIZE, 0x5eed1234);
  vkEndCommandBuffer(cbs[1]);
  vkBeginCommandBuffer(cbs[0], &bi);
  VkBufferCopy copy = {0, 0, 1 << 20};
  vkCmdCopyBuffer(cbs[0], buffers[0], buffers[1], 1, &copy);
  vkEndCommandBuffer(cbs[0]);

  // Queue 0 is submitted first and waits for queue 1's signal
  uint64_t one = 1;
  VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  VkTimelineSemaphoreSubmitInfo waitValues = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &one};
  VkSubmitInfo waitSubmit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &waitValues, .waitSemaphoreCount = 1, .pWaitSemaphores = &sem,
                             .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &cbs[0]};
  CHECK(vkQueueSubmit(queues[0], 1, &waitSubmit, VK_NULL_HANDLE) == VK_SUCCESS);
  VkTimelineSemaphoreSubmitInfo signalValues = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &one};
  VkSubmitInfo signalSubmit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &signalValues, .commandBufferCount = 1, .pCommandBuffers = &cbs[1],
                               .signalSemaphoreCount = 1, .pSignalSemaphores = &sem};
  CHECK(vkQueueSubmit(queues[1], 1, &signalSubmit, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queues[0]) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queues[1]) == VK_SUCCESS);
  printf("copy on queue 0 after queue 1's fill: 0x%x .. 0x%x\n", maps[1][0], maps[1][(1 << 18) - 1]);
  CHECK(maps[1][0] == 0x5eed1234 && maps[1][(1 << 18) - 1] == 0x5eed1234);
  vkDestroySemaphore(dev, sem, NULL);
  vkDestroyCommandPool(dev, pool, NULL);
  for (int i = 0; i < 2; i++) { vkDestroyBuffer(dev, buffers[i], NULL); vkFreeMemory(dev, mems[i], NULL); }
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures != 0;
}
