// SPDX-License-Identifier: MIT
// waitAnyTest: vkWaitSemaphores with VK_SEMAPHORE_WAIT_ANY_BIT on several timeline semaphores. One is signalled from
// another thread after 300 ms: the wait must return then, without burning a CPU core meanwhile (the driver sleeps on
// Metal's notifications instead of polling), and a wait nothing signals must time out on time.
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static VkDevice dev;
static VkSemaphore sems[3];

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

static double cpuSeconds(void) {
  struct rusage u;
  getrusage(RUSAGE_SELF, &u);
  return u.ru_utime.tv_sec + u.ru_utime.tv_usec * 1e-6 + u.ru_stime.tv_sec + u.ru_stime.tv_usec * 1e-6;
}

static void *signalLater(void *arg) {
  usleep(300000);
  VkSemaphoreSignalInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = sems[1], .value = 5};
  vkSignalSemaphore(dev, &info);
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
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1,
                            .pQueueCreateInfos = &q};
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;

  for (int i = 0; i < 3; i++) {
    VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    CHECK(vkCreateSemaphore(dev, &sci, NULL, &sems[i]) == VK_SUCCESS);
  }
  const uint64_t values[3] = {5, 5, 5};

  /* Any: one gets signalled later */
  pthread_t thread;
  pthread_create(&thread, NULL, signalLater, NULL);
  double t0 = now(), c0 = cpuSeconds();
  VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .flags = VK_SEMAPHORE_WAIT_ANY_BIT,
                              .semaphoreCount = 3, .pSemaphores = sems, .pValues = values};
  VkResult result = vkWaitSemaphores(dev, &wait, 5000000000ull);
  double wall = now() - t0, cpu = cpuSeconds() - c0;
  pthread_join(thread, NULL);
  printf("wait any: result %d after %.3f s, %.3f s of CPU\n", result, wall, cpu);
  CHECK(result == VK_SUCCESS);
  CHECK(wall > 0.25 && wall < 1.0);
  CHECK(cpu < 0.3 * wall);

  /* Any, nothing signals: times out after about 200 ms */
  const VkSemaphore others[2] = {sems[0], sems[2]};
  wait.semaphoreCount = 2;
  wait.pSemaphores = others;
  t0 = now();
  result = vkWaitSemaphores(dev, &wait, 200000000ull);
  wall = now() - t0;
  printf("wait any, never signalled: result %d after %.3f s\n", result, wall);
  CHECK(result == VK_TIMEOUT);
  CHECK(wall > 0.15 && wall < 1.0);

  /* Already signalled: returns at once */
  wait.semaphoreCount = 3;
  wait.pSemaphores = sems;
  CHECK(vkWaitSemaphores(dev, &wait, 0) == VK_SUCCESS);

  for (int i = 0; i < 3; i++) vkDestroySemaphore(dev, sems[i], NULL);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s: %d failures\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
