// SPDX-License-Identifier: MIT
// computeFamilyTest: with KK_COMPUTE_QUEUES=n[,m] there are compute and transfer only queue families after the main
// one, with n (and m) queues. Work on the last family's queue signals a timeline semaphore that the main queue waits
// on, so the main queue's copy sees the compute family's fill. Unset, the driver's default 2,1 applies;
// KK_COMPUTE_QUEUES=0 leaves one family.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static uint32_t hostMemoryType(VkPhysicalDevice pd, uint32_t bits) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return i;
  return 0;
}

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  VkQueueFamilyProperties families[4];
  uint32_t familyCount = 4;
  vkGetPhysicalDeviceQueueFamilyProperties(pd, &familyCount, families);
  const char *env = getenv("KK_COMPUTE_QUEUES");
  uint32_t counts[2] = {0, 0}, computeFamilies = 0;
  for (const char *p = env ? env : "2,1"; *p && computeFamilies < 2;) {
    char *end;
    long n = strtol(p, &end, 10);
    if (n <= 0) break;
    counts[computeFamilies++] = (uint32_t)n;
    p = *end == ',' ? end + 1 : end + strlen(end);
  }
  const uint32_t last = computeFamilies; /* the family the fill runs on */
  const uint32_t expected = computeFamilies ? counts[computeFamilies - 1] : 0;
  printf("%u queue families; family %u: %u queue(s), flags 0x%x, expected %u\n", familyCount, last,
         familyCount > last ? families[last].queueCount : 0, familyCount > last ? families[last].queueFlags : 0, expected);
  CHECK(familyCount == 1 + computeFamilies);
  if (!expected) {
    printf("%s\n", failures ? "FAIL" : "PASS (one family)");
    return failures != 0;
  }
  for (uint32_t i = 0; i < computeFamilies; i++) {
    CHECK(families[1 + i].queueCount == counts[i]);
    CHECK(families[1 + i].queueFlags == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT));
  }
  CHECK(families[0].queueFlags & VK_QUEUE_GRAPHICS_BIT);

  // The compute family first, as some engines list it: queues of both families must work either way
  float prios[4] = {1, 1, 1, 1};
  VkDeviceQueueCreateInfo q[2] = {
      {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = last, .queueCount = expected, .pQueuePriorities = prios},
      {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = prios}};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 2, .pQueueCreateInfos = q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL: vkCreateDevice\n"); return 1; }
  VkQueue mainQueue, computeQueue;
  vkGetDeviceQueue(dev, 0, 0, &mainQueue);
  vkGetDeviceQueue(dev, last, expected - 1, &computeQueue);
  CHECK(mainQueue && computeQueue && mainQueue != computeQueue);

  const VkDeviceSize size = 1 << 20;
  VkBuffer buffers[2];
  VkDeviceMemory memories[2];
  for (int i = 0; i < 2; i++) {
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .sharingMode = VK_SHARING_MODE_CONCURRENT, .queueFamilyIndexCount = 2,
                              .pQueueFamilyIndices = (uint32_t[]){0, last}};
    vkCreateBuffer(dev, &bci, NULL, &buffers[i]);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buffers[i], &req);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                .memoryTypeIndex = hostMemoryType(pd, req.memoryTypeBits)};
    vkAllocateMemory(dev, &mai, NULL, &memories[i]);
    vkBindBufferMemory(dev, buffers[i], memories[i], 0);
  }
  VkCommandPool pools[2];
  VkCommandBuffer cbs[2];
  for (uint32_t i = 0; i < 2; i++) {
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = i ? last : 0};
    vkCreateCommandPool(dev, &cpi, NULL, &pools[i]);
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pools[i],
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    vkAllocateCommandBuffers(dev, &cbai, &cbs[i]);
  }
  VkSemaphoreTypeCreateInfo sti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
  VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &sti};
  VkSemaphore timeline;
  vkCreateSemaphore(dev, &sci, NULL, &timeline);

  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cbs[1], &bi);
  vkCmdFillBuffer(cbs[1], buffers[0], 0, size, 0x5eedf00du);
  vkEndCommandBuffer(cbs[1]);
  vkBeginCommandBuffer(cbs[0], &bi);
  VkBufferCopy region = {0, 0, size};
  vkCmdCopyBuffer(cbs[0], buffers[0], buffers[1], 1, &region);
  vkEndCommandBuffer(cbs[0]);

  // Main queue first, waiting on the compute family's signal: the wait must hold the copy back
  const uint64_t one = 1;
  VkTimelineSemaphoreSubmitInfo waitInfo = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1,
                                            .pWaitSemaphoreValues = &one};
  VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  VkSubmitInfo copySubmit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &waitInfo, .waitSemaphoreCount = 1,
                             .pWaitSemaphores = &timeline, .pWaitDstStageMask = &stage, .commandBufferCount = 1,
                             .pCommandBuffers = &cbs[0]};
  CHECK(vkQueueSubmit(mainQueue, 1, &copySubmit, VK_NULL_HANDLE) == VK_SUCCESS);
  VkTimelineSemaphoreSubmitInfo signalInfo = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1,
                                              .pSignalSemaphoreValues = &one};
  VkSubmitInfo fillSubmit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &signalInfo, .commandBufferCount = 1,
                             .pCommandBuffers = &cbs[1], .signalSemaphoreCount = 1, .pSignalSemaphores = &timeline};
  CHECK(vkQueueSubmit(computeQueue, 1, &fillSubmit, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkDeviceWaitIdle(dev) == VK_SUCCESS);

  uint32_t *data;
  vkMapMemory(dev, memories[1], 0, size, 0, (void **)&data);
  uint32_t wrong = 0;
  for (VkDeviceSize i = 0; i < size / 4; i++) wrong += data[i] != 0x5eedf00du;
  printf("copy after the compute family's fill: %u of %llu words wrong\n", wrong, (unsigned long long)(size / 4));
  CHECK(wrong == 0);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s\n", failures ? "FAIL" : "PASS");
  return failures != 0;
}
