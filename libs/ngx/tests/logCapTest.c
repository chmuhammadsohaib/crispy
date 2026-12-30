/* logCapTest: the runtime's log stays small. The callbacks games call every frame (DLSSOptimalSettingsCallback,
 * DLSSGetStatsCallback) log their first calls and then one in 10000; a log that reaches KK_NGX_LOG_MAX_MB becomes
 * <name>.prev.log once, and when the new one fills too, ordinary lines stop.
 * Run: KK_NGX_LOG=<scratch>\logCapTest.log KK_NGX_LOG_MAX_MB=1 crispy.sh run logCapTest.exe <nvngx.dll> <log, unix or
 * Z: path> (no Vulkan device needed). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>
typedef struct ID3D11Resource ID3D11Resource;
typedef struct ID3D12Resource ID3D12Resource;
#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_defs_vk.h"

typedef struct { void **vtable; } Params;
typedef void (*SetUIntFn)(Params *, const char *, unsigned int);
typedef NVSDK_NGX_Result (*GetPtrFn)(Params *, const char *, void **);
typedef NVSDK_NGX_Result (NVSDK_CONV *CallbackFn)(Params *);
enum { slotSetUInt = 4, slotGetPtr = 8 };

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static long long fileSize(const char *path)
{
   WIN32_FILE_ATTRIBUTE_DATA data;
   if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data))
      return -1;
   return ((long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
}

/* Lines of the file that contain text */
static int countLines(const char *path, const char *text)
{
   FILE *file = fopen(path, "r");
   if (!file)
      return -1;
   char line[1024];
   int count = 0;
   while (fgets(line, sizeof(line), file))
      if (strstr(line, text))
         count++;
   fclose(file);
   return count;
}

int main(int argc, char **argv)
{
   if (argc < 3) {
      printf("usage: logCapTest <nvngx.dll> <log path>\n");
      return 2;
   }
   const char *log = argv[2];
   char previous[MAX_PATH];
   snprintf(previous, sizeof(previous), "%.*s.prev.log", (int)strlen(log) - 4, log);
   DeleteFileA(log);
   DeleteFileA(previous);
   HMODULE dll = LoadLibraryA(argv[1]);
   CHECK(dll != NULL);
   if (!dll)
      return 1;
   typedef NVSDK_NGX_Result (NVSDK_CONV *GetParamsFn)(Params **);
   typedef NVSDK_NGX_Result (NVSDK_CONV *RequirementsFn)(VkInstance, VkPhysicalDevice,
                                                         const NVSDK_NGX_FeatureDiscoveryInfo *,
                                                         NVSDK_NGX_FeatureRequirement *);
   GetParamsFn getParams = (GetParamsFn)(void *)GetProcAddress(dll, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
   RequirementsFn requirements = (RequirementsFn)(void *)GetProcAddress(dll, "NVSDK_NGX_VULKAN_GetFeatureRequirements");
   CHECK(getParams && requirements);
   Params *params = NULL;
   CHECK(getParams(&params) == NVSDK_NGX_Result_Success && params);
   void *optimal = NULL, *stats = NULL;
   ((GetPtrFn)params->vtable[slotGetPtr])(params, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &optimal);
   ((GetPtrFn)params->vtable[slotGetPtr])(params, NVSDK_NGX_Parameter_DLSSGetStatsCallback, &stats);
   CHECK(optimal && stats);
   ((SetUIntFn)params->vtable[slotSetUInt])(params, NVSDK_NGX_Parameter_Width, 3456);
   ((SetUIntFn)params->vtable[slotSetUInt])(params, NVSDK_NGX_Parameter_Height, 2234);
   ((SetUIntFn)params->vtable[slotSetUInt])(params, NVSDK_NGX_Parameter_PerfQualityValue, 1);

   /* 1. An hour of per-frame callbacks */
   for (int i = 0; i < 200000; i++) {
      CHECK(((CallbackFn)optimal)(params) == NVSDK_NGX_Result_Success);
      CHECK(((CallbackFn)stats)(params) == NVSDK_NGX_Result_Success);
   }
   const int optimalLines = countLines(log, "DLSSOptimalSettingsCallback");
   const int statsLines = countLines(log, "DLSSGetStatsCallback");
   printf("200000 calls each: %d DLSSOptimalSettingsCallback lines, %d DLSSGetStatsCallback lines, log %lld bytes\n",
          optimalLines, statsLines, fileSize(log));
   CHECK(optimalLines == 16 + 20 && statsLines == 3 + 20);
   CHECK(fileSize(log) < 64 * 1024);
   unsigned int renderWidth = 0;
   typedef NVSDK_NGX_Result (*GetUIntFn)(Params *, const char *, unsigned int *);
   ((GetUIntFn)params->vtable[12])(params, NVSDK_NGX_Parameter_OutWidth, &renderWidth);
   CHECK(renderWidth > 0 && renderWidth < 3456); /* the unlogged calls still answer */

   /* 2. Fill the log twice (KK_NGX_LOG_MAX_MB=1): one rotation, then ordinary lines stop */
   const NVSDK_NGX_FeatureDiscoveryInfo info = {.FeatureID = NVSDK_NGX_Feature_SuperSampling};
   NVSDK_NGX_FeatureRequirement requirement;
   for (int i = 0; i < 60000; i++)
      requirements(NULL, NULL, &info, &requirement);
   const long long size = fileSize(log), previousSize = fileSize(previous);
   printf("after 60000 logged calls: log %lld bytes, %s %lld bytes\n", size, previous, previousSize);
   const long long limit = 1 << 20;
   CHECK(previousSize >= limit && previousSize < limit + 4096);
   CHECK(size >= limit && size < limit + 4096);
   CHECK(countLines(log, "the earlier part is in") == 1);
   CHECK(countLines(log, "reached again") == 1);
   for (int i = 0; i < 1000; i++)
      requirements(NULL, NULL, &info, &requirement);
   CHECK(fileSize(log) == size);
   printf(failures ? "logCapTest: %d FAILED\n" : "logCapTest: PASS\n", failures);
   return failures != 0;
}
