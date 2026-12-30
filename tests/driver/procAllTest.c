// SPDX-License-Identifier: MIT
// procAllTest: every device command of core Vulkan 1.0-1.4 and of every advertised device extension must
// resolve through vkGetDeviceProcAddr on a device that enables all of them (with all instance extensions).
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <string.h>
#include "gen/procList.h"
int main(void) {
  static VkExtensionProperties iext[256], dext[1024];
  uint32_t in = 256, dn = 1024;
  vkEnumerateInstanceExtensionProperties(NULL, &in, iext);
  const char *iNames[256];
  for (uint32_t i = 0; i < in; i++) iNames[i] = iext[i].extensionName;
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_4};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                              .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR,
                              .enabledExtensionCount = in, .ppEnabledExtensionNames = iNames};
  VkInstance instance;
  VkResult r = vkCreateInstance(&ici, NULL, &instance);
  if (r) { printf("FAIL: vkCreateInstance %d\n", r); return 2; }
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  vkEnumerateDeviceExtensionProperties(pd, NULL, &dn, dext);
  const char *dNames[1024];
  for (uint32_t i = 0; i < dn; i++) dNames[i] = dext[i].extensionName;
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = dn, .ppEnabledExtensionNames = dNames};
  VkDevice dev;
  r = vkCreateDevice(pd, &dci, NULL, &dev);
  if (r) { printf("FAIL: vkCreateDevice with all %u extensions: %d\n", dn, r); return 3; }
  int checked = 0, missing = 0;
  for (unsigned i = 0; i < sizeof(procList) / sizeof(procList[0]); i++) {
    const char *owner = procList[i].owner;
    int wanted = !strncmp(owner, "core:", 5);
    for (uint32_t e = 0; e < dn && !wanted; e++) wanted = !strcmp(dNames[e], owner);
    if (!wanted) continue;
    checked++;
    if (!vkGetDeviceProcAddr(dev, procList[i].command)) {
      printf("  missing %s (%s)\n", procList[i].command, owner);
      missing++;
    }
  }
  printf("%s: %u device extensions enabled, %d commands checked, %d missing\n", missing ? "FAIL" : "PASS", dn,
         checked, missing);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return missing != 0;
}
