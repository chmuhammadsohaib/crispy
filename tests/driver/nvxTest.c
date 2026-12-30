// SPDX-License-Identifier: MIT
// nvxTest: VK_NVX_binary_import and VK_NVX_image_view_handle (the MetalFX channel's object rules): all eight entry
// points resolve and work, and the driver logs "[kk] nvx:" lines on stderr. "absent" checks that another driver
// doesn't have them.
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

int main(int argc, char **argv) {
  int expectAbsent = argc > 1 && !strcmp(argv[1], "absent");
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(pd, &props);
  printf("device \"%s\" vendor 0x%04x\n", props.deviceName, props.vendorID);

  static VkExtensionProperties exts[1024];
  uint32_t n = 1024;
  vkEnumerateDeviceExtensionProperties(pd, NULL, &n, exts);
  const char *wanted[] = {VK_NVX_BINARY_IMPORT_EXTENSION_NAME, VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME};
  int listed = 0;
  for (int w = 0; w < 2; w++)
    for (uint32_t i = 0; i < n; i++)
      if (!strcmp(exts[i].extensionName, wanted[w])) {
        printf("  listed %s spec %u\n", wanted[w], exts[i].specVersion);
        listed++;
      }
  if (expectAbsent) {
    CHECK(listed == 0);
    vkDestroyInstance(instance, NULL);
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
  }
  CHECK(listed == 2);
  // NGX finds its adapter through the device LUID.
  VkPhysicalDeviceIDProperties idProps = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 props2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &idProps};
  vkGetPhysicalDeviceProperties2(pd, &props2);
  CHECK(idProps.deviceLUIDValid && idProps.deviceNodeMask == 1);

  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                            .enabledExtensionCount = 2, .ppEnabledExtensionNames = wanted};
  VkDevice dev;
  VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
  CHECK(r == VK_SUCCESS);
  if (r) return 1;

#define LOAD(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name); CHECK(name != NULL)
  LOAD(vkCreateCuModuleNVX);
  LOAD(vkCreateCuFunctionNVX);
  LOAD(vkDestroyCuModuleNVX);
  LOAD(vkDestroyCuFunctionNVX);
  LOAD(vkCmdCuLaunchKernelNVX);
  LOAD(vkGetImageViewHandleNVX);
  LOAD(vkGetImageViewHandle64NVX);
  LOAD(vkGetImageViewAddressNVX);
  if (failures) return 1;

  // Module and function.
  // CUDA binaries are refused; only the MetalFX upscaler module (kk_mfx_channel.h) is accepted.
  static const unsigned char blob[] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0x33, 0, 0, 0, 0, 0, 0, 0, 0, 0xaa, 0xbb};
  VkCuModuleCreateInfoNVX cudaInfo = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, .dataSize = sizeof(blob), .pData = blob};
  VkCuModuleNVX cudaModule = VK_NULL_HANDLE;
  CHECK(vkCreateCuModuleNVX(dev, &cudaInfo, NULL, &cudaModule) == VK_ERROR_INITIALIZATION_FAILED);
  VkCuModuleCreateInfoNVX mci = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, .dataSize = 10, .pData = "KKMETALFX1"};
  VkCuModuleNVX module = VK_NULL_HANDLE;
  CHECK(vkCreateCuModuleNVX(dev, &mci, NULL, &module) == VK_SUCCESS && module);
  VkCuFunctionCreateInfoNVX unknown = {VK_STRUCTURE_TYPE_CU_FUNCTION_CREATE_INFO_NVX, .module = module, .pName = "probeKernel"};
  VkCuFunctionNVX unknownFunction = VK_NULL_HANDLE;
  CHECK(vkCreateCuFunctionNVX(dev, &unknown, NULL, &unknownFunction) == VK_ERROR_INITIALIZATION_FAILED);
  VkCuFunctionCreateInfoNVX fci = {VK_STRUCTURE_TYPE_CU_FUNCTION_CREATE_INFO_NVX, .module = module, .pName = "kk_mfx_upscale"};
  VkCuFunctionNVX function = VK_NULL_HANDLE;
  CHECK(vkCreateCuFunctionNVX(dev, &fci, NULL, &function) == VK_SUCCESS && function);

  // An image and a view to look up.
  VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {640, 360, 1}, .mipLevels = 1,
                            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
  VkImage image;
  CHECK(vkCreateImage(dev, &imci, NULL, &image) == VK_SUCCESS);
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev, image, &req);
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  uint32_t type = 0;
  while (!(req.memoryTypeBits & (1u << type))) type++;
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
  VkDeviceMemory mem;
  CHECK(vkAllocateMemory(dev, &mai, NULL, &mem) == VK_SUCCESS);
  vkBindImageMemory(dev, image, mem, 0);
  VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = imci.format,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  VkImageView view;
  CHECK(vkCreateImageView(dev, &ivci, NULL, &view) == VK_SUCCESS);

  VkImageViewHandleInfoNVX hi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_HANDLE_INFO_NVX, .imageView = view,
                                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
  uint32_t handle32 = vkGetImageViewHandleNVX(dev, &hi);
  uint64_t handle64 = vkGetImageViewHandle64NVX(dev, &hi);
  printf("  view handles: 0x%x, 0x%llx\n", handle32, (unsigned long long)handle64);
  CHECK(handle32 != 0 && handle64 != 0 && (uint32_t)handle64 == handle32);
  VkImageViewAddressPropertiesNVX addr = {VK_STRUCTURE_TYPE_IMAGE_VIEW_ADDRESS_PROPERTIES_NVX};
  CHECK(vkGetImageViewAddressNVX(dev, view, &addr) == VK_SUCCESS);

  // A launch without a parameter block is ignored (logged); mfxUpscaleTest covers real upscales.
  VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  VkCommandPool pool;
  vkCreateCommandPool(dev, &pci, NULL, &pool);
  VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
  VkCommandBuffer cb;
  vkAllocateCommandBuffers(dev, &cbai, &cb);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cb, &bi);
  uint64_t paramHandle = handle64;
  const void *params[] = {&paramHandle};
  VkCuLaunchInfoNVX li = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, .function = function, .gridDimX = 40, .gridDimY = 23,
                          .gridDimZ = 1, .blockDimX = 16, .blockDimY = 16, .blockDimZ = 1, .paramCount = 1,
                          .pParams = params};
  vkCmdCuLaunchKernelNVX(cb, &li);
  CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS);
  VkQueue queue;
  vkGetDeviceQueue(dev, 0, 0, &queue);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
  CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);

  vkDestroyCommandPool(dev, pool, NULL);
  vkDestroyImageView(dev, view, NULL);
  vkDestroyImage(dev, image, NULL);
  vkFreeMemory(dev, mem, NULL);
  vkDestroyCuFunctionNVX(dev, function, NULL);
  vkDestroyCuModuleNVX(dev, module, NULL);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
