// SPDX-License-Identifier: MIT
// wsiQueueBlitTest: a present from one queue must not wait for another queue's work.
//   clang -fobjc-arc -framework QuartzCore -framework Metal -framework Foundation \
//     -I/opt/homebrew/include -L/opt/homebrew/lib -lvulkan -Wl,-rpath,/opt/homebrew/lib wsiQueueBlitTest.m \
//     -o wsiQueueBlitTest
// Streamline's DLSS-G presents from a queue of its own while the game's queue waits (a wait-only submit) for
// Streamline's present thread. Crispier ran every present's swapchain blit on the device's first queue, so those
// presents sat behind the game's wait and the present thread timed out. Here:
// 1. Queue 0/0 gets a wait-only submit on a timeline nothing has signalled yet. A present from queue 0/1 and one
//    from the compute family must still complete (vkWaitForPresentKHR within 2 s) before the host signals it.
//    KK_WSI_BLIT_FIRST_QUEUE=1 (the old behaviour) fails this.
// 2. Queue 0/0 must still be held by that wait until the host signals it (a signal-only submit after the wait
//    must not run early: wait-only submits keep blocking their own queue).
// 3. 120 frames presented from each of 0/0, 0/1 and the compute family, acquiring with a 2 s timeout: the blit is
//    recorded once per queue family, and the copies never submitted must not keep drawables from the layer.
// "leak [frames]" runs only step 3, 3000 frames per queue by default, and fails if the footprint grows 64 MB or more.
// Windowless (drawables are dropped, which still runs the presented handlers). Exits 0 when every check passes.
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#define VK_USE_PLATFORM_METAL_EXT
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <mach/mach.h>
#include <stdlib.h>

static VkInstance instance;
static VkPhysicalDevice pd;
static VkDevice dev;
static int failures;
static PFN_vkWaitForPresentKHR waitForPresent;
// wsiQueueBlitTest leak [frames]: only the frame loops, longer, printing the process footprint
static int frameCount = 120;

static double footprintMB(void) {
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS)
    return 0;
  return info.phys_footprint / 1048576.0;
}

#define CHECK(cond, ...)                                                                                              \
  do {                                                                                                                \
    if (!(cond)) {                                                                                                    \
      printf("FAIL: " __VA_ARGS__);                                                                                   \
      printf("\n");                                                                                                   \
      failures++;                                                                                                     \
    }                                                                                                                 \
  } while (0)

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static VkSemaphore timeline(uint64_t initial) {
  VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = initial};
  VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
  VkSemaphore s;
  vkCreateSemaphore(dev, &sci, NULL, &s);
  return s;
}

static VkSwapchainKHR makeSwapchain(VkSurfaceKHR surface) {
  VkSwapchainCreateInfoKHR sci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
                                  .surface = surface,
                                  .minImageCount = 3,
                                  .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
                                  .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                  .imageExtent = {256, 256},
                                  .imageArrayLayers = 1,
                                  .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                  .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                  .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                  .presentMode = VK_PRESENT_MODE_FIFO_KHR,
                                  .clipped = VK_TRUE};
  VkSwapchainKHR chain = VK_NULL_HANDLE;
  VkResult r = vkCreateSwapchainKHR(dev, &sci, NULL, &chain);
  CHECK(r == VK_SUCCESS, "vkCreateSwapchainKHR %d", r);
  return chain;
}

static VkResult acquire(VkSwapchainKHR chain, uint32_t *index) {
  VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence;
  vkCreateFence(dev, &fci, NULL, &fence);
  VkResult r = vkAcquireNextImageKHR(dev, chain, 2000000000ull, VK_NULL_HANDLE, fence, index);
  if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
    vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull);
  vkDestroyFence(dev, fence, NULL);
  return r;
}

static VkResult present(VkQueue queue, VkSwapchainKHR chain, uint32_t index, uint64_t id) {
  VkPresentIdKHR pid = {VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id};
  VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .pNext = &pid, .swapchainCount = 1,
                         .pSwapchains = &chain, .pImageIndices = &index};
  return vkQueuePresentKHR(queue, &pi);
}

// Test 1 and 2: presents from other queues while queue 0/0 waits on a timeline nobody has signalled
static void testBlockedFirstQueue(VkSurfaceKHR surface, VkQueue first, VkQueue other, VkQueue compute,
                                  const char *other_name) {
  VkSwapchainKHR chain = makeSwapchain(surface);
  if (!chain)
    return;
  VkSemaphore gate = timeline(0), after = timeline(0);

  // Wait-only submit on the first queue, then a signal-only one behind it
  uint64_t one = 1;
  VkTimelineSemaphoreSubmitInfo wait_values = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                               .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &one};
  VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  VkSubmitInfo wait_only = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &wait_values, .waitSemaphoreCount = 1,
                            .pWaitSemaphores = &gate, .pWaitDstStageMask = &stage};
  CHECK(vkQueueSubmit(first, 1, &wait_only, VK_NULL_HANDLE) == VK_SUCCESS, "wait-only submit");
  VkTimelineSemaphoreSubmitInfo signal_values = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                                 .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &one};
  VkSubmitInfo signal_only = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &signal_values, .signalSemaphoreCount = 1,
                              .pSignalSemaphores = &after};
  CHECK(vkQueueSubmit(first, 1, &signal_only, VK_NULL_HANDLE) == VK_SUCCESS, "signal-only submit");

  VkQueue queues[] = {other, compute};
  const char *names[] = {other_name, "compute family"};
  uint64_t id = 1;
  for (int q = 0; q < 2; q++) {
    if (!queues[q])
      continue;
    uint32_t index;
    VkResult r = acquire(chain, &index);
    CHECK(r == VK_SUCCESS, "acquire for the %s present: %d", names[q], r);
    if (r != VK_SUCCESS)
      continue;
    r = present(queues[q], chain, index, id);
    CHECK(r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR, "present from the %s: %d", names[q], r);
    const double t0 = now();
    r = waitForPresent(dev, chain, id, 2000000000ull);
    printf("present from the %s while queue 0/0 waits: %s after %.1f ms\n", names[q],
           r == VK_SUCCESS ? "done" : "NOT done", (now() - t0) * 1e3);
    CHECK(r == VK_SUCCESS, "present from the %s waited for queue 0/0 (vkWaitForPresentKHR %d)", names[q], r);
    id++;
  }

  // Queue 0/0 must still be held by its wait
  uint64_t value = 0;
  vkGetSemaphoreCounterValue(dev, after, &value);
  CHECK(value == 0, "the signal behind queue 0/0's wait-only submit ran before the wait was satisfied");
  printf("queue 0/0 still held by its wait-only submit: %s\n", value == 0 ? "yes" : "NO");

  VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = gate, .value = 1};
  vkSignalSemaphore(dev, &si);
  VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &after,
                            .pValues = &one};
  CHECK(vkWaitSemaphores(dev, &wi, 2000000000ull) == VK_SUCCESS, "queue 0/0 didn't resume after the host signal");

  vkDeviceWaitIdle(dev);
  vkDestroySwapchainKHR(dev, chain, NULL);
  vkDestroySemaphore(dev, gate, NULL);
  vkDestroySemaphore(dev, after, NULL);
}

// Test 3: many frames from each queue; the never-submitted blit copies mustn't hold drawables
static void testFrames(VkSurfaceKHR surface, VkQueue queue, const char *name) {
  if (!queue)
    return;
  VkSwapchainKHR chain = makeSwapchain(surface);
  if (!chain)
    return;
  const double t0 = now();
  int done = 0;
  double worst = 0;
  double mb0 = footprintMB();
  for (uint64_t frame = 1; frame <= (uint64_t)frameCount; frame++) {
    uint32_t index;
    const double a = now();
    VkResult r = acquire(chain, &index);
    const double took = now() - a;
    if (took > worst)
      worst = took;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
      CHECK(false, "%s frame %llu: acquire %d after %.0f ms", name, (unsigned long long)frame, r, took * 1e3);
      break;
    }
    r = present(queue, chain, index, frame);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
      CHECK(false, "%s frame %llu: present %d", name, (unsigned long long)frame, r);
      break;
    }
    done++;
    // Measured from after the first 100 frames: the first swapchain's one-time allocations aren't growth
    if (frame == 100)
      mb0 = footprintMB();
    if (frameCount > 120 && frame % (frameCount / 4) == 0)
      printf("  %s frame %llu: footprint %.0f MB\n", name, (unsigned long long)frame, footprintMB());
  }
  const double grew = footprintMB() - mb0;
  printf("%s: footprint grew %.0f MB over frames 100-%d\n", name, grew, done);
  CHECK(frameCount <= 120 || grew < 64, "%s: footprint grew %.0f MB", name, grew);
  CHECK(worst < 0.5, "%s: an acquire took %.0f ms (drawables held back?)", name, worst * 1e3);
  printf("%s: %d frames in %.2f s, slowest acquire %.1f ms\n", name, done, now() - t0, worst * 1e3);
  vkDeviceWaitIdle(dev);
  vkDestroySwapchainKHR(dev, chain, NULL);
}

int main(int argc, char **argv) {
  const bool leak = argc > 1 && !strcmp(argv[1], "leak");
  if (leak)
    frameCount = argc > 2 ? atoi(argv[2]) : 3000;
  @autoreleasepool {
    const char *iext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = iext};
    if (vkCreateInstance(&ici, NULL, &instance)) { printf("FAIL: instance\n"); return 2; }
    uint32_t count = 1;
    vkEnumeratePhysicalDevices(instance, &count, &pd);

    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &family_count, NULL);
    VkQueueFamilyProperties families[8];
    if (family_count > 8)
      family_count = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &family_count, families);
    int compute_family = -1;
    for (uint32_t i = 1; i < family_count; i++) {
      if (!(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (families[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        compute_family = i;
        break;
      }
    }
    const uint32_t main_queues = families[0].queueCount >= 2 ? 2 : 1;
    printf("queue families %u, main family queues %u (using %u), compute family %d\n", family_count,
           families[0].queueCount, main_queues, compute_family);

    float prio[2] = {1, 1};
    VkDeviceQueueCreateInfo qci[2] = {
      {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = main_queues,
       .pQueuePriorities = prio},
      {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = compute_family, .queueCount = 1,
       .pQueuePriorities = prio},
    };
    const char *dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PRESENT_ID_EXTENSION_NAME,
                          VK_KHR_PRESENT_WAIT_EXTENSION_NAME};
    VkPhysicalDevicePresentWaitFeaturesKHR wait_features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,
                                                            .presentWait = VK_TRUE};
    VkPhysicalDevicePresentIdFeaturesKHR id_features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
                                                        .pNext = &wait_features, .presentId = VK_TRUE};
    VkPhysicalDeviceVulkan12Features v12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = &id_features, .timelineSemaphore = VK_TRUE};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &v12,
                              .queueCreateInfoCount = compute_family >= 0 ? 2 : 1, .pQueueCreateInfos = qci,
                              .enabledExtensionCount = 3, .ppEnabledExtensionNames = dext};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL: device\n"); return 2; }
    waitForPresent = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(dev, "vkWaitForPresentKHR");

    VkQueue first, other = VK_NULL_HANDLE, compute = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &first);
    if (main_queues > 1)
      vkGetDeviceQueue(dev, 0, 1, &other);
    if (compute_family >= 0)
      vkGetDeviceQueue(dev, compute_family, 0, &compute);

    PFN_vkCreateMetalSurfaceEXT createSurface =
      (PFN_vkCreateMetalSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT");
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.drawableSize = CGSizeMake(256, 256);
    VkMetalSurfaceCreateInfoEXT sci = {VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, .pLayer = layer};
    VkSurfaceKHR surface;
    if (createSurface(instance, &sci, NULL, &surface)) { printf("FAIL: surface\n"); return 2; }

    if (!leak)
      testBlockedFirstQueue(surface, first, other, compute, "main family queue 1");
    testFrames(surface, first, "queue 0/0");
    testFrames(surface, other, "queue 0/1");
    testFrames(surface, compute, "compute queue");

    vkDestroySurfaceKHR(instance, surface, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(instance, NULL);
  }
  printf(failures ? "FAILED: %d check(s)\n" : "PASS\n", failures);
  return failures ? 1 : 0;
}
