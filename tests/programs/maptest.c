// SPDX-License-Identifier: MIT
/* maptest: host-visible Vulkan memory mapped and read back from a Windows program, at several sizes. Each buffer is
 * written by the CPU, then filled by the GPU (vkCmdFillBuffer) and read back through the same mapping. Under the
 * native arm64 Wine, winevulkan places the mapping in Wine's address space (VK_EXT_map_memory_placed). */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#define VK_NO_PROTOTYPES
#include "vulkan/vulkan.h"

#define FN(name) static PFN_##name name;
FN(vkCreateInstance) FN(vkEnumeratePhysicalDevices) FN(vkCreateDevice) FN(vkGetDeviceQueue)
FN(vkGetPhysicalDeviceMemoryProperties) FN(vkCreateBuffer) FN(vkGetBufferMemoryRequirements) FN(vkAllocateMemory)
FN(vkBindBufferMemory) FN(vkMapMemory) FN(vkUnmapMemory) FN(vkCreateCommandPool) FN(vkAllocateCommandBuffers)
FN(vkBeginCommandBuffer) FN(vkCmdFillBuffer) FN(vkEndCommandBuffer) FN(vkQueueSubmit) FN(vkQueueWaitIdle)
FN(vkDestroyBuffer) FN(vkFreeMemory) FN(vkResetCommandBuffer)

int main(void)
{
   HMODULE lib = LoadLibraryA("vulkan-1.dll");
   PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr");
   vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   if (vkCreateInstance(&ici, NULL, &instance)) return 2;
#define LOAD(name) name = (PFN_##name)gipa(instance, #name);
   LOAD(vkEnumeratePhysicalDevices) LOAD(vkCreateDevice) LOAD(vkGetDeviceQueue) LOAD(vkGetPhysicalDeviceMemoryProperties)
   LOAD(vkCreateBuffer) LOAD(vkGetBufferMemoryRequirements) LOAD(vkAllocateMemory) LOAD(vkBindBufferMemory)
   LOAD(vkMapMemory) LOAD(vkUnmapMemory) LOAD(vkCreateCommandPool) LOAD(vkAllocateCommandBuffers)
   LOAD(vkBeginCommandBuffer) LOAD(vkCmdFillBuffer) LOAD(vkEndCommandBuffer) LOAD(vkQueueSubmit) LOAD(vkQueueWaitIdle)
   LOAD(vkDestroyBuffer) LOAD(vkFreeMemory) LOAD(vkResetCommandBuffer)

   uint32_t count = 1;
   VkPhysicalDevice pd;
   vkEnumeratePhysicalDevices(instance, &count, &pd);
   float prio = 1;
   VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
   VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
   VkDevice dev;
   if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
   VkQueue queue;
   vkGetDeviceQueue(dev, 0, 0, &queue);
   VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool pool;
   vkCreateCommandPool(dev, &cpi, NULL, &pool);
   VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cmd;
   vkAllocateCommandBuffers(dev, &cai, &cmd);
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);

   static const VkDeviceSize sizes[] = {4096, 65536, 2 * 1024 * 1024, 2 * 1024 * 1024 + 12340, 8 * 1024 * 1024};
   int failures = 0;
   for (unsigned s = 0; s < sizeof(sizes) / sizeof(*sizes); s++) {
      VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizes[s],
                                .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      VkBuffer buffer;
      vkCreateBuffer(dev, &bci, NULL, &buffer);
      VkMemoryRequirements req;
      vkGetBufferMemoryRequirements(dev, buffer, &req);
      uint32_t type = 0;
      while (!(req.memoryTypeBits & (1u << type)) ||
             !(mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
         type++;
      VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                  .memoryTypeIndex = type};
      VkDeviceMemory mem;
      vkAllocateMemory(dev, &mai, NULL, &mem);
      vkBindBufferMemory(dev, buffer, mem, 0);
      uint32_t *map = NULL;
      VkResult r = vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&map);
      printf("size %8llu (memory %8llu): map %d at %p", (unsigned long long)sizes[s], (unsigned long long)req.size, r,
             (void *)map);
      fflush(stdout);
      memset(map, 0x11, sizes[s]);
      printf(", CPU write ok");
      fflush(stdout);
      vkResetCommandBuffer(cmd, 0);
      VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      vkBeginCommandBuffer(cmd, &begin);
      vkCmdFillBuffer(cmd, buffer, 0, VK_WHOLE_SIZE, 0xabcd1234u);
      vkEndCommandBuffer(cmd);
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
      vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
      vkQueueWaitIdle(queue);
      unsigned bad = 0;
      for (VkDeviceSize i = 0; i < sizes[s] / 4; i++)
         bad += map[i] != 0xabcd1234u;
      printf(", GPU fill read back: %u wrong\n", bad);
      failures += bad != 0;
      vkUnmapMemory(dev, mem);
      vkDestroyBuffer(dev, buffer, NULL);
      vkFreeMemory(dev, mem, NULL);
   }
   printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
   return failures ? 1 : 0;
}
