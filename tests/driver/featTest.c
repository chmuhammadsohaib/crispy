// SPDX-License-Identifier: MIT
// featTest: enables every feature vkGetPhysicalDeviceFeatures reports and creates a device.
#include <vulkan/vulkan.h>
#include <stdio.h>
int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  VkPhysicalDeviceFeatures f;
  vkGetPhysicalDeviceFeatures(pd, &f);
  printf("reported: geometryShader %u depthBounds %u sparseResidency16Samples %u shaderFloat64 %u\n",
         f.geometryShader, f.depthBounds, f.sparseResidency16Samples, f.shaderFloat64);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .pEnabledFeatures = &f};
  VkDevice dev;
  VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
  printf("vkCreateDevice with all reported features enabled: %d\n", r);
  if (r == VK_SUCCESS) vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return r ? 1 : 0;
}
