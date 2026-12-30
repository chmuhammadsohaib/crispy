// SPDX-License-Identifier: MIT
// procTest: what vkGetDeviceProcAddr returns for the image sparse requirement queries, per app apiVersion.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
  uint32_t api = argc > 1 ? VK_MAKE_API_VERSION(0, 1, atoi(argv[1]), 0) : VK_API_VERSION_1_3;
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = api};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  const char *ext = "VK_KHR_maintenance4";
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = argc > 2, .ppEnabledExtensionNames = &ext};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 3;
  const char *names[] = {"vkGetDeviceImageSparseMemoryRequirements", "vkGetDeviceImageSparseMemoryRequirementsKHR",
                         "vkGetDeviceImageMemoryRequirements", "vkGetImageSparseMemoryRequirements2",
                         "vkGetImageSparseMemoryRequirements"};
  for (int i = 0; i < 5; i++)
    printf("  %-46s device %p instance %p\n", names[i], (void *)vkGetDeviceProcAddr(dev, names[i]),
           (void *)vkGetInstanceProcAddr(instance, names[i]));
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return 0;
}
