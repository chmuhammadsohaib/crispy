// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <string.h>
#include <windows.h>

/* minimal Vulkan declarations, loaded from vulkan-1.dll at run time */
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef struct { unsigned sType; const void *pNext; const char *app; unsigned appVer; const char *engine;
                 unsigned engineVer; unsigned api; } VkApplicationInfo;
typedef struct { unsigned sType; const void *pNext; unsigned flags; const VkApplicationInfo *app; unsigned layers;
                 const char *const *layerNames; unsigned exts; const char *const *extNames; } VkInstanceCreateInfo;
typedef struct { unsigned api, driver, vendor, device, type; char name[256]; unsigned char uuid[16];
                 char rest[1024]; } VkPhysicalDeviceProperties;
typedef struct { char name[256]; unsigned spec; } VkExtensionProperties;
typedef void *(__stdcall *GetProc)(VkInstance, const char *);

int main(void)
{
   static const char *wanted[] = { "VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_ray_tracing_pipeline",
                                   "VK_NVX_binary_import", "VK_NVX_image_view_handle", "VK_KHR_swapchain" };
   HMODULE vk = LoadLibraryA( "vulkan-1.dll" );
   if (!vk) { printf( "no vulkan-1.dll\n" ); return 1; }
   GetProc gipa = (GetProc)GetProcAddress( vk, "vkGetInstanceProcAddr" );
   int (__stdcall *create)(const VkInstanceCreateInfo *, const void *, VkInstance *) = gipa( NULL, "vkCreateInstance" );
   VkApplicationInfo app = { 0, NULL, "vkprobe", 1, "vkprobe", 1, (1u << 22) | (3u << 12) };
   VkInstanceCreateInfo ci = { 1, NULL, 0, &app };
   VkInstance inst;
   int res = create( &ci, NULL, &inst );
   if (res) { printf( "vkCreateInstance failed: %d\n", res ); return 1; }
   int (__stdcall *enumDevs)(VkInstance, unsigned *, VkPhysicalDevice *) = gipa( inst, "vkEnumeratePhysicalDevices" );
   void (__stdcall *props)(VkPhysicalDevice, VkPhysicalDeviceProperties *) = gipa( inst, "vkGetPhysicalDeviceProperties" );
   int (__stdcall *enumExts)(VkPhysicalDevice, const char *, unsigned *, VkExtensionProperties *) =
      gipa( inst, "vkEnumerateDeviceExtensionProperties" );
   VkPhysicalDevice devs[4];
   unsigned n = 4, i, j, k, count;
   enumDevs( inst, &n, devs );
   printf( "%u-bit: %u device(s)\n", (unsigned)sizeof(void *) * 8, n );
   for (i = 0; i < n; i++)
   {
      static VkPhysicalDeviceProperties p;
      static VkExtensionProperties ext[512];
      props( devs[i], &p );
      count = 512;
      enumExts( devs[i], NULL, &count, ext );
      printf( "  %s (vendor 0x%x, api %u.%u), %u extensions:", p.name, p.vendor, p.api >> 22, (p.api >> 12) & 0x3ff, count );
      for (j = 0; j < sizeof(wanted) / sizeof(*wanted); j++)
      {
         for (k = 0; k < count && strcmp( ext[k].name, wanted[j] ); k++);
         printf( " %s%s", k < count ? "+" : "-", wanted[j] + 3 );
      }
      printf( "\n" );
   }
   return 0;
}
