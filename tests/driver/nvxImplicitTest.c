// SPDX-License-Identifier: MIT
// nvxImplicitTest: a device created without VK_NVX_binary_import / VK_NVX_image_view_handle still
// resolves their commands (Streamline games don't request them, and the NGX runtime needs them).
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
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
  const char *names[] = {"vkCreateCuModuleNVX", "vkCreateCuFunctionNVX", "vkCmdCuLaunchKernelNVX",
                         "vkGetImageViewHandle64NVX"};
  int failures = 0;
  for (int i = 0; i < 4; i++) {
    PFN_vkVoidFunction fn = vkGetDeviceProcAddr(dev, names[i]);
    printf("%-28s %s\n", names[i], fn ? "resolved" : "MISSING");
    failures += !fn;
  }
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures != 0;
}
