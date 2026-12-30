// SPDX-License-Identifier: MIT
// swapchainChurnTest: recreates a 3456x2234 swapchain (oldSwapchain chained, as games do on resize) many times,
// acquiring and presenting one image each time, and reports process footprint and Metal allocations.
#define VK_USE_PLATFORM_METAL_EXT
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#include <vulkan/vulkan.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>

static double footprintMB(void) {
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
  return info.phys_footprint / 1048576.0;
}

int main(int argc, char **argv) {
  int rounds = argc > 1 ? atoi(argv[1]) : 200;
  @autoreleasepool {
    const char *iext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = iext};
    VkInstance instance;
    if (vkCreateInstance(&ici, NULL, &instance)) { printf("FAIL: instance\n"); return 2; }
    uint32_t count = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(instance, &count, &pd);
    float prio = 1;
    const char *dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .enabledExtensionCount = 1, .ppEnabledExtensionNames = dext};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL: device\n"); return 2; }
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.drawableSize = CGSizeMake(3456, 2234);
    VkMetalSurfaceCreateInfoEXT sci = {VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT, .pLayer = layer};
    VkSurfaceKHR surface;
    PFN_vkCreateMetalSurfaceEXT createSurface = (PFN_vkCreateMetalSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT");
    if (createSurface(instance, &sci, NULL, &surface)) { printf("FAIL: surface\n"); return 2; }
    VkSemaphoreCreateInfo semi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore acquired;
    vkCreateSemaphore(dev, &semi, NULL, &acquired);
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &cpi, NULL, &pool);
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
    double start = footprintMB();
    uint64_t metalStart = mtl.currentAllocatedSize;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    for (int r = 0; r < rounds; r++) {
      @autoreleasepool {
        VkSwapchainCreateInfoKHR swci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = 3,
          .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
          .imageExtent = {3456, 2234}, .imageArrayLayers = 1,
          .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
          .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
          .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE, .oldSwapchain = swapchain};
        VkSwapchainKHR next;
        VkResult res = vkCreateSwapchainKHR(dev, &swci, NULL, &next);
        if (res) { printf("FAIL: swapchain %d (%d)\n", r, res); return 1; }
        if (swapchain) vkDestroySwapchainKHR(dev, swapchain, NULL);
        swapchain = next;
        uint32_t index = 0;
        res = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cb, &bi);
        vkEndCommandBuffer(cb);
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired,
                           .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &cb};
        vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index};
        vkQueuePresentKHR(queue, &pi);
        vkQueueWaitIdle(queue);
        if ((r + 1) % 50 == 0)
          printf("%4d swapchains: footprint %.0f MB, Metal %.0f MB\n", r + 1, footprintMB(), (mtl.currentAllocatedSize) / 1048576.0);
      }
    }
    printf("start %.0f MB (Metal %.0f MB), end %.0f MB (Metal %.0f MB)\n", start, metalStart / 1048576.0, footprintMB(),
           mtl.currentAllocatedSize / 1048576.0);
    vkDestroySwapchainKHR(dev, swapchain, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(instance, NULL);
  }
  return 0;
}
