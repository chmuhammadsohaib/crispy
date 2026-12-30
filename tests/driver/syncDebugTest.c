// SPDX-License-Identifier: MIT
// syncDebugTest: KK_SYNC_DEBUG=1 must report a stalled infinite wait (here a timeline semaphore signalled from the
// host after 6 s) and still return VK_SUCCESS once it's signalled.
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static VkDevice dev;
static VkSemaphore sem;

static void *signaller(void *arg) {
  (void)arg;
  sleep(6);
  VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = sem, .value = 1};
  vkSignalSemaphore(dev, &si);
  return NULL;
}

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE};
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
  VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
  VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
  vkCreateSemaphore(dev, &sci, NULL, &sem);
  pthread_t thread;
  pthread_create(&thread, NULL, signaller, NULL);
  uint64_t value = 1;
  VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &sem, .pValues = &value};
  VkResult r = vkWaitSemaphores(dev, &wi, UINT64_MAX);
  pthread_join(thread, NULL);
  printf("%s: wait returned %d\n", r == VK_SUCCESS ? "PASS" : "FAIL", r);
  vkDestroySemaphore(dev, sem, NULL);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  return r != VK_SUCCESS;
}
