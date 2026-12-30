// SPDX-License-Identifier: MIT
// extTest: KK_REPORT_EXTENSIONS lists extra device extensions; enabling one still creates the device.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <string.h>
int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  static VkExtensionProperties props[1024];
  uint32_t n = 1024;
  vkEnumerateDeviceExtensionProperties(pd, NULL, &n, props);
  printf("%u device extensions\n", n);
  const char *watch[] = {"VK_NV_mesh_shader", "VK_FAKE_made_up", "VK_KHR_swapchain"};
  for (int w = 0; w < 3; w++)
    for (uint32_t i = 0; i < n; i++)
      if (!strcmp(props[i].extensionName, watch[w])) printf("  listed %s spec %u\n", watch[w], props[i].specVersion);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  const char *exts[] = {"VK_NV_mesh_shader", "VK_KHR_swapchain"};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = 2, .ppEnabledExtensionNames = exts};
  VkDevice dev;
  VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
  printf("vkCreateDevice enabling VK_NV_mesh_shader + VK_KHR_swapchain: %d\n", r);
  if (!r) {
    printf("  vkCreateSwapchainKHR %s, vkCmdDrawMeshTasksNV %s\n",
           vkGetDeviceProcAddr(dev, "vkCreateSwapchainKHR") ? "resolves" : "NULL",
           vkGetDeviceProcAddr(dev, "vkCmdDrawMeshTasksNV") ? "resolves" : "NULL");
    vkDestroyDevice(dev, NULL);
  }
  vkDestroyInstance(instance, NULL);
  return r ? 1 : 0;
}
