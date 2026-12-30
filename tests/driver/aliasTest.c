// SPDX-License-Identifier: MIT
// aliasTest: do KHR aliases of promoted device functions resolve when their extension is enabled?
#include <vulkan/vulkan.h>
#include <stdio.h>
int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  const char *exts[] = {"VK_KHR_maintenance4", "VK_KHR_buffer_device_address", "VK_KHR_dynamic_rendering",
                        "VK_KHR_create_renderpass2", "VK_KHR_depth_stencil_resolve", "VK_KHR_synchronization2"};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = 6, .ppEnabledExtensionNames = exts};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 3;
  const char *names[] = {"vkGetDeviceImageSparseMemoryRequirementsKHR", "vkGetDeviceImageMemoryRequirementsKHR",
                         "vkGetDeviceBufferMemoryRequirementsKHR", "vkGetBufferDeviceAddressKHR",
                         "vkCmdBeginRenderingKHR", "vkCreateRenderPass2KHR", "vkCmdPipelineBarrier2KHR",
                         "vkQueueSubmit2KHR"};
  int missing = 0;
  for (int i = 0; i < 8; i++) {
    void *p = (void *)vkGetDeviceProcAddr(dev, names[i]);
    printf("  %-46s %p\n", names[i], p);
    missing += !p;
  }
  printf("%d missing\n", missing);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return missing != 0;
}
