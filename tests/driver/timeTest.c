// SPDX-License-Identifier: MIT
// timeTest: GPU timestamps and calibrated timestamps against the host clock. Games turn these into frame times
// (timestampPeriod ns per tick), so a second of real time has to come out as a second.
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)
static int failures;
static double nowMs(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                              .flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR};
  const char *iext[] = {"VK_KHR_portability_enumeration"};
  ici.enabledExtensionCount = 1; ici.ppEnabledExtensionNames = iext;
  VkInstance inst; if (vkCreateInstance(&ici, NULL, &inst)) { printf("FAIL: instance\n"); return 1; }
  uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
  VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
  printf("timestampPeriod %.4f ns\n", props.limits.timestampPeriod);
  float prio = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  const char *dext[] = {"VK_KHR_calibrated_timestamps"};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                            .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext};
  VkDevice dev; if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL: device\n"); return 1; }
  VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
  VkQueryPoolCreateInfo qpci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
  VkQueryPool pool; vkCreateQueryPool(dev, &qpci, NULL, &pool);
  VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool cp; vkCreateCommandPool(dev, &cpci, NULL, &cp);
  VkCommandBuffer cb[2]; VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .commandBufferCount = 2};
  vkAllocateCommandBuffers(dev, &cbai, cb);
  for (int i = 0; i < 2; i++) {
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb[i], &bi);
    if (i == 0) vkCmdResetQueryPool(cb[i], pool, 0, 2);
    vkCmdWriteTimestamp(cb[i], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, i);
    vkEndCommandBuffer(cb[i]);
  }
  PFN_vkGetCalibratedTimestampsKHR cal = (PFN_vkGetCalibratedTimestampsKHR)vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR");
  VkCalibratedTimestampInfoKHR info[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR},
                                          {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR}};
  uint64_t c0[2], c1[2], dev0, dev1;
  CHECK(cal(dev, 2, info, c0, &dev0) == VK_SUCCESS);
  double h0 = nowMs();
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb[0]};
  vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE); vkQueueWaitIdle(q);
  usleep(1000000);
  si.pCommandBuffers = &cb[1]; vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE); vkQueueWaitIdle(q);
  double h1 = nowMs();
  CHECK(cal(dev, 2, info, c1, &dev1) == VK_SUCCESS);
  uint64_t ts[2]; vkGetQueryPoolResults(dev, pool, 0, 2, sizeof(ts), ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
  double host = h1 - h0, gpu = (ts[1] - ts[0]) * props.limits.timestampPeriod / 1e6;
  double calDev = (c1[0] - c0[0]) * props.limits.timestampPeriod / 1e6, calHost = (c1[1] - c0[1]) / 1e6;
  printf("host %.1f ms, GPU timestamps %.1f ms, calibrated device %.1f ms vs host %.1f ms\n", host, gpu, calDev, calHost);
  CHECK(gpu > host * 0.9 && gpu < host * 1.1);
  CHECK(calDev > calHost * 0.95 && calDev < calHost * 1.05);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
