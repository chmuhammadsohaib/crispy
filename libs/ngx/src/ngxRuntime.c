/*
 * crispier-ngx: the NGX core runtime (nvngx.dll) for Crispier, Vulkan side.
 *
 * DLSS Super Resolution requests become MetalFX temporal upscales: CreateFeature sets up Crispier's upscaler
 * (VK_NVX_binary_import, kk_mfx_channel.h) and every EvaluateFeature records one vkCmdCuLaunchKernelNVX into the
 * game's command buffer. No NVIDIA code is loaded.
 *
 * Log: %KK_NGX_LOG%, default C:\users\Public\crispier-ngx.log (appended). KK_NGX_TRACE=1 also logs every parameter
 * the game sets or reads.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

typedef struct ID3D11Resource ID3D11Resource;
typedef struct ID3D12Resource ID3D12Resource;
#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_defs_vk.h"

#include "kk_mfx_channel.h"
#include "paramNames.h"

#define NGX_EXPORT __declspec(dllexport)

/* The game's Vulkan device and the Crispier NVX functions (see initVulkan) */
static struct {
   CRITICAL_SECTION lock;
   VkInstance instance;
   VkPhysicalDevice physicalDevice;
   VkDevice device;
   BOOL ready; /* the device has the NVX functions */
   PFN_vkCreateCuModuleNVX createCuModule;
   PFN_vkCreateCuFunctionNVX createCuFunction;
   PFN_vkDestroyCuModuleNVX destroyCuModule;
   PFN_vkDestroyCuFunctionNVX destroyCuFunction;
   PFN_vkCmdCuLaunchKernelNVX cmdCuLaunchKernel;
   PFN_vkGetImageViewHandle64NVX getImageViewHandle64;
   PFN_vkCmdCopyImage cmdCopyImage; /* DLSS-G's real-frame output */
   PFN_vkCmdPipelineBarrier cmdPipelineBarrier;
   VkCuModuleNVX module;
   VkCuFunctionNVX function;            /* KK_MFX_FUNCTION_UPSCALE */
   VkCuFunctionNVX interpolateFunction; /* KK_MFX_FUNCTION_INTERPOLATE, for frame generation */
} vk;

/* ------------------------------------------------------------------------------------------------------------ */
/* Logging */

static CRITICAL_SECTION logLock;
static FILE *logFile;
static ULONGLONG startTicks;
/* The log's size limit, KK_NGX_LOG_MAX_MB (default 4): a log that reaches it becomes <name>.prev.log (replacing an
 * older one) and a new log starts, once per process; when that one fills too, only the switch and control-file lines
 * are still written (logKeep), up to as much again. */
static char logPath[MAX_PATH];
static long long logSize, logLimit;
static BOOL logRotated, logFull;

/* With the log lock held, or before any other thread logs */
static void rotateLog(void)
{
   char previous[MAX_PATH + 16];
   const size_t length = strlen(logPath);
   const BOOL dotLog = length > 4 && _stricmp(logPath + length - 4, ".log") == 0;
   snprintf(previous, sizeof(previous), "%.*s.prev.log", (int)(dotLog ? length - 4 : length), logPath);
   if (logFile)
      fclose(logFile);
   /* Another process that has the log open keeps the move from happening: the log then just starts over */
   MoveFileExA(logPath, previous, MOVEFILE_REPLACE_EXISTING);
   logFile = fopen(logPath, "w");
   logSize = 0;
   if (logFile)
      logSize += fprintf(logFile, "[%8.3f t%05lu] log: size limit %lld MB reached, the earlier part is in %s\n",
                         (GetTickCount64() - startTicks) / 1000.0, GetCurrentThreadId(), logLimit >> 20, previous);
}

static void logArgs(BOOL keep, const char *format, va_list args)
{
   EnterCriticalSection(&logLock);
   if (logFile && (!logFull || (keep && logSize < 2 * logLimit))) {
      int written = fprintf(logFile, "[%8.3f t%05lu] ", (GetTickCount64() - startTicks) / 1000.0,
                            GetCurrentThreadId());
      const int text = vfprintf(logFile, format, args);
      fputc('\n', logFile);
      fflush(logFile);
      /* The file is in text mode: the newline is two bytes */
      logSize += (written > 0 ? written : 0) + (text > 0 ? text : 0) + 2;
      if (!logFull && logSize >= logLimit) {
         if (!logRotated) {
            logRotated = TRUE;
            rotateLog();
         } else {
            logFull = TRUE;
            logSize += fprintf(logFile, "[%8.3f t%05lu] log: size limit %lld MB reached again: from here only switch "
                               "and control-file lines\n", (GetTickCount64() - startTicks) / 1000.0,
                               GetCurrentThreadId(), logLimit >> 20);
            fflush(logFile);
         }
      }
   }
   LeaveCriticalSection(&logLock);
}

static void logLine(const char *format, ...)
{
   va_list args;
   va_start(args, format);
   logArgs(FALSE, format, args);
   va_end(args);
}

/* Switch and control-file lines: written even when the log is full */
static void logKeep(const char *format, ...)
{
   va_list args;
   va_start(args, format);
   logArgs(TRUE, format, args);
   va_end(args);
}

/* A line a game can cause every frame: TRUE for its first `first` occurrences and then for every 10000th */
static BOOL logRepeat(LONG *counter, LONG first, LONG *occurrence)
{
   *occurrence = InterlockedIncrement(counter);
   return *occurrence <= first || *occurrence % 10000 == 0;
}

static void openLog(void)
{
   DWORD length = GetEnvironmentVariableA("KK_NGX_LOG", logPath, sizeof(logPath));
   if (length == 0 || length >= sizeof(logPath))
      strcpy(logPath, "C:\\users\\Public\\crispier-ngx.log");
   char limit[16];
   const int megabytes = GetEnvironmentVariableA("KK_NGX_LOG_MAX_MB", limit, sizeof(limit)) ? atoi(limit) : 0;
   logLimit = (long long)(megabytes > 0 && megabytes <= 1024 ? megabytes : 4) << 20;
   logFile = fopen(logPath, "a");
   if (logFile) {
      _fseeki64(logFile, 0, SEEK_END);
      logSize = _ftelli64(logFile);
      /* Earlier sessions filled it: start this one in a new log (the process may still rotate once) */
      if (logSize >= logLimit)
         rotateLog();
   }
}

/* Encoded keys ("#\x01") become their names; anything else is returned as is. */
static const char *keyName(const char *key)
{
   if (!key)
      return "(null)";
   if (key[0] == '#')
      for (size_t i = 0; i < sizeof(paramNames) / sizeof(paramNames[0]); i++)
         if (strcmp(key, paramNames[i].encodedKey) == 0)
            return paramNames[i].name;
   return key;
}

/* Printable form of a key that isn't in the table, e.g. "#\x7f". */
static const char *printableKey(const char *key, char *buffer, size_t bufferSize)
{
   const char *name = keyName(key);
   if (name != key)
      return name;
   size_t used = 0;
   for (const unsigned char *c = (const unsigned char *)key; *c && used + 5 < bufferSize; c++)
      used += snprintf(buffer + used, bufferSize - used, (*c >= 0x20 && *c < 0x7f) ? "%c" : "\\x%02x", *c);
   buffer[used] = 0;
   return buffer;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Switches: KK_NGX_* environment variables, which a control file can override while the game runs.
 *
 * The control file (%KK_NGX_CTL%, default C:\users\Public\crispier-ngx.ctl) is read at most once a second, from frame
 * generation evaluations. Each line is key=value, the key with or without its KK_NGX_ prefix, in any case; '#' starts
 * a comment. A switch the file doesn't name has its environment value (or default); deleting the file goes back to
 * those. Every change is logged once. */

enum Switch {
   SW_FG_DT,      /* raw | smooth | fixed:<ms> | 0: the frame interval MetalFX gets (see frameInterval) */
   SW_FG_JITTER,  /* pass | 0 | out: DLSSG.JitterOffset as given (render pixels), none, or scaled to output pixels */
   SW_FG_REAL,    /* copy | driver | off: how DLSS-G's real frame (OutputReal) is written (see evaluateFrameGeneration) */
   SW_HUDLESS,    /* 1 | 0: interpolate the HUD-less color (the UI from the backbuffer), or the backbuffer */
   SW_UI_IMAGE,   /* 0 | 1: the game's separate UI image instead of the backbuffer's */
   SW_FG_MV,      /* game | <x>,<y>: multiplies DLSSG.MvecScale ("-1,-1" turns the vectors around, "0,0" drops them) */
   SW_FG_DEPTH,   /* game | auto | inverted | normal: the depth convention: DLSSG.DepthInverted, the projection's, forced */
   SW_DUMP_NOW,   /* any new value but 0 dumps the frame generation images now (control file only) */
   SW_DUMP_COUNT, /* consecutive evaluations a dump copies, 1..DUMP_MAX_FRAMES */
   SW_COUNT
};

static const struct {
   const char *name;
   const char *fallback;
} switchInfo[SW_COUNT] = {
   {"KK_NGX_FG_DT", "raw"}, {"KK_NGX_FG_JITTER", "pass"}, {"KK_NGX_FG_REAL", "copy"}, {"KK_NGX_HUDLESS", "1"},
   {"KK_NGX_UI_IMAGE", "0"}, {"KK_NGX_FG_MV", "game"},     {"KK_NGX_FG_DEPTH", "game"},  {"KK_NGX_DUMP_NOW", "0"},
   {"KK_NGX_DUMP_COUNT", "3"},
};

#define SWITCH_SIZE 48
static struct {
   BOOL loaded;
   char env[SW_COUNT][SWITCH_SIZE];   /* the environment's value, or the default */
   char value[SW_COUNT][SWITCH_SIZE]; /* in effect */
   char path[MAX_PATH];
   ULONGLONG lastRead;
   BOOL fileSeen;
} sw;

static void trimInPlace(char *text)
{
   char *start = text;
   while (*start == ' ' || *start == '\t')
      start++;
   size_t length = strlen(start);
   while (length && (start[length - 1] == ' ' || start[length - 1] == '\t' || start[length - 1] == '\r' ||
                     start[length - 1] == '\n'))
      length--;
   memmove(text, start, length);
   text[length] = 0;
}

static int switchIndex(const char *key)
{
   const char *bare = _strnicmp(key, "KK_NGX_", 7) == 0 ? key + 7 : key;
   for (int i = 0; i < SW_COUNT; i++)
      if (_stricmp(bare, switchInfo[i].name + 7) == 0)
         return i;
   return -1;
}

static void loadSwitchDefaults(void)
{
   for (int i = 0; i < SW_COUNT; i++) {
      char value[SWITCH_SIZE];
      DWORD length = GetEnvironmentVariableA(switchInfo[i].name, value, sizeof(value));
      snprintf(sw.env[i], SWITCH_SIZE, "%s", length && length < sizeof(value) ? value : switchInfo[i].fallback);
      trimInPlace(sw.env[i]);
      memcpy(sw.value[i], sw.env[i], SWITCH_SIZE);
   }
   DWORD length = GetEnvironmentVariableA("KK_NGX_CTL", sw.path, sizeof(sw.path));
   if (length == 0 || length >= sizeof(sw.path))
      strcpy(sw.path, "C:\\users\\Public\\crispier-ngx.ctl");
   sw.loaded = TRUE;
   logKeep("switches: FG_DT=%s FG_JITTER=%s FG_REAL=%s HUDLESS=%s UI_IMAGE=%s FG_MV=%s FG_DEPTH=%s DUMP_COUNT=%s; "
           "control file %s", sw.value[SW_FG_DT], sw.value[SW_FG_JITTER], sw.value[SW_FG_REAL], sw.value[SW_HUDLESS],
           sw.value[SW_UI_IMAGE], sw.value[SW_FG_MV], sw.value[SW_FG_DEPTH], sw.value[SW_DUMP_COUNT], sw.path);
}

/* Re-reads the control file, at most once a second */
static void refreshSwitches(void)
{
   if (!sw.loaded)
      loadSwitchDefaults();
   const ULONGLONG now = GetTickCount64();
   if (sw.lastRead && now - sw.lastRead < 1000)
      return;
   sw.lastRead = now;
   char wanted[SW_COUNT][SWITCH_SIZE];
   memcpy(wanted, sw.env, sizeof(wanted));
   FILE *file = fopen(sw.path, "r");
   if (file) {
      char line[256];
      while (fgets(line, sizeof(line), file)) {
         char *hash = strchr(line, '#');
         if (hash)
            *hash = 0;
         char *equals = strchr(line, '=');
         if (!equals)
            continue;
         *equals = 0;
         char *value = equals + 1;
         trimInPlace(line);
         trimInPlace(value);
         const int index = switchIndex(line);
         if (index >= 0)
            snprintf(wanted[index], SWITCH_SIZE, "%s", value);
         else if (!sw.fileSeen)
            logKeep("control: unknown key \"%s\" in %s", line, sw.path);
      }
      fclose(file);
      if (!sw.fileSeen)
         logKeep("control: reading %s", sw.path);
      sw.fileSeen = TRUE;
   } else if (sw.fileSeen) {
      logKeep("control: %s is gone, back to the environment's switches", sw.path);
      sw.fileSeen = FALSE;
   }
   for (int i = 0; i < SW_COUNT; i++)
      if (strcmp(wanted[i], sw.value[i]) != 0) {
         logKeep("control: %s = %s (was %s)", switchInfo[i].name, wanted[i], sw.value[i]);
         memcpy(sw.value[i], wanted[i], SWITCH_SIZE);
      }
}

static const char *switchValue(enum Switch which)
{
   if (!sw.loaded)
      loadSwitchDefaults();
   return sw.value[which];
}

static BOOL switchIs(enum Switch which, const char *value)
{
   return _stricmp(switchValue(which), value) == 0;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Parameter object, laid out like an MSVC object of the SDK's NVSDK_NGX_Parameter class */

enum ValueType { typeNone, typeULL, typeFloat, typeDouble, typeUInt, typeInt, typeD3D11, typeD3D12, typeVoidPtr };
static const char *typeNames[] = { "none", "ull", "float", "double", "uint", "int", "d3d11", "d3d12", "ptr" };

typedef struct {
   char name[96];
   enum ValueType type;
   union {
      unsigned long long ull;
      float f;
      double d;
      unsigned int ui;
      int i;
      void *ptr;
   } value;
} ParamEntry;

#define MAX_PARAMS 256
#define PARAM_INDEX_SIZE 512 /* power of two, twice MAX_PARAMS */

struct NVSDK_NGX_Parameter {
   const void *const *vtable;
   unsigned int id;
   BOOL logAccess;
   int entryCount;
   ParamEntry entries[MAX_PARAMS];
   /* Open-addressing index of entries by name hash: entry number + 1, 0 for empty. Games set and get about 30
    * parameters per evaluation, each a string search over all entries before. */
   unsigned short index[PARAM_INDEX_SIZE];
};

static LONG nextParamId;
static BOOL traceParams; /* KK_NGX_TRACE=1 */

static unsigned nameHash(const char *name)
{
   unsigned hash = 2166136261u; /* FNV-1a */
   for (const unsigned char *c = (const unsigned char *)name; *c; c++)
      hash = (hash ^ *c) * 16777619u;
   return hash;
}

static ParamEntry *findEntry(NVSDK_NGX_Parameter *params, const char *name, BOOL create)
{
   /* Names are stored truncated to the entry's size, so look them up the same way */
   char key[sizeof(params->entries[0].name)];
   snprintf(key, sizeof(key), "%s", name);
   unsigned slot = nameHash(key) & (PARAM_INDEX_SIZE - 1);
   for (;; slot = (slot + 1) & (PARAM_INDEX_SIZE - 1)) {
      const unsigned short entryNumber = params->index[slot];
      if (!entryNumber)
         break;
      if (strcmp(params->entries[entryNumber - 1].name, key) == 0)
         return &params->entries[entryNumber - 1];
   }
   if (!create || params->entryCount == MAX_PARAMS)
      return NULL;
   ParamEntry *entry = &params->entries[params->entryCount++];
   memset(entry, 0, sizeof(*entry));
   memcpy(entry->name, key, sizeof(key));
   params->index[slot] = (unsigned short)params->entryCount;
   return entry;
}

static void formatValue(const ParamEntry *entry, char *buffer, size_t bufferSize)
{
   switch (entry->type) {
   case typeULL: snprintf(buffer, bufferSize, "%llu (0x%llx)", entry->value.ull, entry->value.ull); break;
   case typeFloat: snprintf(buffer, bufferSize, "%g", entry->value.f); break;
   case typeDouble: snprintf(buffer, bufferSize, "%g", entry->value.d); break;
   case typeUInt: snprintf(buffer, bufferSize, "%u", entry->value.ui); break;
   case typeInt: snprintf(buffer, bufferSize, "%d", entry->value.i); break;
   default: snprintf(buffer, bufferSize, "%p", entry->value.ptr); break;
   }
}

/* Store a value under the key's name. slot is the vtable slot the game used, logged to confirm the layout. */
static void setValue(NVSDK_NGX_Parameter *params, int slot, const char *key, enum ValueType type, const void *value)
{
   char keyBuffer[128];
   const char *name = printableKey(key, keyBuffer, sizeof(keyBuffer));
   ParamEntry *entry = findEntry(params, name, TRUE);
   if (!entry) {
      logLine("param %u: full, dropped %s", params->id, name);
      return;
   }
   entry->type = type;
   switch (type) {
   case typeULL: entry->value.ull = *(const unsigned long long *)value; break;
   case typeFloat: entry->value.f = *(const float *)value; break;
   case typeDouble: entry->value.d = *(const double *)value; break;
   case typeUInt: entry->value.ui = *(const unsigned int *)value; break;
   case typeInt: entry->value.i = *(const int *)value; break;
   default: entry->value.ptr = *(void *const *)value; break;
   }
   if (params->logAccess) {
      char valueBuffer[64];
      formatValue(entry, valueBuffer, sizeof(valueBuffer));
      logLine("param %u: Set[%d] %s = %s %s", params->id, slot, name, typeNames[type], valueBuffer);
   }
}

/* Read a value, converting between numeric types the way the SDK's own store does. */
static NVSDK_NGX_Result getValue(NVSDK_NGX_Parameter *params, int slot, const char *key, enum ValueType type,
                                 void *out)
{
   char keyBuffer[128];
   const char *name = printableKey(key, keyBuffer, sizeof(keyBuffer));
   ParamEntry *entry = findEntry(params, name, FALSE);
   if (!entry || !out) {
      if (params->logAccess)
         logLine("param %u: Get[%d] %s as %s -> missing", params->id, slot, name, typeNames[type]);
      return NVSDK_NGX_Result_Fail;
   }
   double number = 0;
   switch (entry->type) {
   case typeULL: number = (double)entry->value.ull; break;
   case typeFloat: number = entry->value.f; break;
   case typeDouble: number = entry->value.d; break;
   case typeUInt: number = entry->value.ui; break;
   case typeInt: number = entry->value.i; break;
   default: break;
   }
   BOOL pointerType = type == typeVoidPtr || type == typeD3D11 || type == typeD3D12;
   BOOL pointerEntry = entry->type == typeVoidPtr || entry->type == typeD3D11 || entry->type == typeD3D12;
   if (pointerType != pointerEntry) {
      static LONG mismatches;
      LONG mismatch;
      if (logRepeat(&mismatches, 16, &mismatch))
         logLine("param %u: Get[%d] %s as %s -> stored as %s (mismatch %ld)", params->id, slot, name, typeNames[type],
                 typeNames[entry->type], (long)mismatch);
      return NVSDK_NGX_Result_Fail;
   }
   switch (type) {
   case typeULL: *(unsigned long long *)out = entry->type == typeULL ? entry->value.ull : (unsigned long long)number; break;
   case typeFloat: *(float *)out = (float)number; break;
   case typeDouble: *(double *)out = number; break;
   case typeUInt: *(unsigned int *)out = (unsigned int)number; break;
   case typeInt: *(int *)out = (int)number; break;
   default: *(void **)out = entry->value.ptr; break;
   }
   if (params->logAccess) {
      char valueBuffer[64];
      formatValue(entry, valueBuffer, sizeof(valueBuffer));
      logLine("param %u: Get[%d] %s as %s -> %s", params->id, slot, name, typeNames[type], valueBuffer);
   }
   return NVSDK_NGX_Result_Success;
}

/* vtable functions. MSVC groups overloads and reverses them, so slot 0 is Set(void *), 7 is Set(unsigned long long),
 * 8 is Get(void **), 15 is Get(unsigned long long *) and 16 is Reset (checked with clang --target=x86_64-pc-windows-msvc). */
static void setVoidPtrSlot(NVSDK_NGX_Parameter *p, const char *k, void *v) { setValue(p, 0, k, typeVoidPtr, &v); }
static void setD3D12Slot(NVSDK_NGX_Parameter *p, const char *k, ID3D12Resource *v) { setValue(p, 1, k, typeD3D12, &v); }
static void setD3D11Slot(NVSDK_NGX_Parameter *p, const char *k, ID3D11Resource *v) { setValue(p, 2, k, typeD3D11, &v); }
static void setIntSlot(NVSDK_NGX_Parameter *p, const char *k, int v) { setValue(p, 3, k, typeInt, &v); }
static void setUIntSlot(NVSDK_NGX_Parameter *p, const char *k, unsigned int v) { setValue(p, 4, k, typeUInt, &v); }
static void setDoubleSlot(NVSDK_NGX_Parameter *p, const char *k, double v) { setValue(p, 5, k, typeDouble, &v); }
static void setFloatSlot(NVSDK_NGX_Parameter *p, const char *k, float v) { setValue(p, 6, k, typeFloat, &v); }
static void setULLSlot(NVSDK_NGX_Parameter *p, const char *k, unsigned long long v) { setValue(p, 7, k, typeULL, &v); }
static NVSDK_NGX_Result getVoidPtrSlot(NVSDK_NGX_Parameter *p, const char *k, void **v) { return getValue(p, 8, k, typeVoidPtr, v); }
static NVSDK_NGX_Result getD3D12Slot(NVSDK_NGX_Parameter *p, const char *k, ID3D12Resource **v) { return getValue(p, 9, k, typeD3D12, v); }
static NVSDK_NGX_Result getD3D11Slot(NVSDK_NGX_Parameter *p, const char *k, ID3D11Resource **v) { return getValue(p, 10, k, typeD3D11, v); }
static NVSDK_NGX_Result getIntSlot(NVSDK_NGX_Parameter *p, const char *k, int *v) { return getValue(p, 11, k, typeInt, v); }
static NVSDK_NGX_Result getUIntSlot(NVSDK_NGX_Parameter *p, const char *k, unsigned int *v) { return getValue(p, 12, k, typeUInt, v); }
static NVSDK_NGX_Result getDoubleSlot(NVSDK_NGX_Parameter *p, const char *k, double *v) { return getValue(p, 13, k, typeDouble, v); }
static NVSDK_NGX_Result getFloatSlot(NVSDK_NGX_Parameter *p, const char *k, float *v) { return getValue(p, 14, k, typeFloat, v); }
static NVSDK_NGX_Result getULLSlot(NVSDK_NGX_Parameter *p, const char *k, unsigned long long *v) { return getValue(p, 15, k, typeULL, v); }
static void resetSlot(NVSDK_NGX_Parameter *p)
{
   logLine("param %u: Reset[16] (%d entries dropped)", p->id, p->entryCount);
   p->entryCount = 0;
   memset(p->index, 0, sizeof(p->index));
}

static const void *const paramVtable[] = {
   (const void *)setVoidPtrSlot, (const void *)setD3D12Slot, (const void *)setD3D11Slot, (const void *)setIntSlot,
   (const void *)setUIntSlot,    (const void *)setDoubleSlot, (const void *)setFloatSlot, (const void *)setULLSlot,
   (const void *)getVoidPtrSlot, (const void *)getD3D12Slot, (const void *)getD3D11Slot, (const void *)getIntSlot,
   (const void *)getUIntSlot,    (const void *)getDoubleSlot, (const void *)getFloatSlot, (const void *)getULLSlot,
   (const void *)resetSlot,
};

/* ------------------------------------------------------------------------------------------------------------ */
/* DLSS answers */

static float renderScaleFor(unsigned int quality)
{
   switch (quality) {
   case NVSDK_NGX_PerfQuality_Value_MaxPerf: return 0.5f;
   case NVSDK_NGX_PerfQuality_Value_Balanced: return 0.58f;
   case NVSDK_NGX_PerfQuality_Value_MaxQuality: return 0.667f;
   case NVSDK_NGX_PerfQuality_Value_UltraPerformance: return 0.333f;
   case NVSDK_NGX_PerfQuality_Value_UltraQuality: return 0.77f;
   case NVSDK_NGX_PerfQuality_Value_DLAA: return 1.0f;
   default: return 0.667f;
   }
}

static NVSDK_NGX_Result NVSDK_CONV optimalSettingsCallback(NVSDK_NGX_Parameter *params)
{
   unsigned int width = 0, height = 0, quality = NVSDK_NGX_PerfQuality_Value_MaxQuality;
   getValue(params, -1, NVSDK_NGX_Parameter_Width, typeUInt, &width);
   getValue(params, -1, NVSDK_NGX_Parameter_Height, typeUInt, &height);
   getValue(params, -1, NVSDK_NGX_Parameter_PerfQualityValue, typeUInt, &quality);
   float scale = renderScaleFor(quality);
   /* MetalFX upscales at most 3x per axis (and aborts beyond), so never go below output / 3, rounded up */
   unsigned int minWidth = (width + 2) / 3, minHeight = (height + 2) / 3;
   unsigned int outWidth = (unsigned int)(width * scale + 0.5f), outHeight = (unsigned int)(height * scale + 0.5f);
   if (outWidth < minWidth)
      outWidth = minWidth;
   if (outHeight < minHeight)
      outHeight = minHeight;
   float sharpness = 0.0f;
   setValue(params, -1, NVSDK_NGX_Parameter_OutWidth, typeUInt, &outWidth);
   setValue(params, -1, NVSDK_NGX_Parameter_OutHeight, typeUInt, &outHeight);
   setValue(params, -1, NVSDK_NGX_Parameter_Sharpness, typeFloat, &sharpness);
   setValue(params, -1, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, typeUInt, &width);
   setValue(params, -1, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, typeUInt, &height);
   setValue(params, -1, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, typeUInt, &minWidth);
   setValue(params, -1, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, typeUInt, &minHeight);
   static LONG calls;
   LONG call;
   if (logRepeat(&calls, 16, &call))
      logLine("DLSSOptimalSettingsCallback: %ux%u quality %u -> render %ux%u (call %ld)", width, height, quality,
              outWidth, outHeight, (long)call);
   return NVSDK_NGX_Result_Success;
}

static NVSDK_NGX_Result NVSDK_CONV statsCallback(NVSDK_NGX_Parameter *params)
{
   unsigned long long sizeInBytes = 0;
   setValue(params, -1, NVSDK_NGX_Parameter_SizeInBytes, typeULL, &sizeInBytes);
   static LONG calls;
   LONG call;
   if (logRepeat(&calls, 3, &call))
      logLine("DLSSGetStatsCallback (call %ld)", (long)call);
   return NVSDK_NGX_Result_Success;
}

static BOOL frameGenerationEnabled(void);

/* Fill a parameter object with "DLSS SR is available, no driver update needed", and the same for frame generation
 * when it's turned on: Streamline's DLSS-G reads FrameGeneration.* (FrameInterpolation.* in older SDKs) from the
 * capability parameters and won't run without them. */
static void populateCapabilities(NVSDK_NGX_Parameter *params)
{
   BOOL logAccess = params->logAccess;
   params->logAccess = FALSE;
   int zero = 0, available = vk.ready ? 1 : 0;
   unsigned int driverMajor = 0, driverMinor = 0;
   void *optimal = (void *)optimalSettingsCallback, *stats = (void *)statsCallback;
   setValue(params, -1, NVSDK_NGX_Parameter_SuperSampling_Available, typeInt, &available);
   setValue(params, -1, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, typeInt, &zero);
   setValue(params, -1, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, typeUInt, &driverMajor);
   setValue(params, -1, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, typeUInt, &driverMinor);
   setValue(params, -1, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, typeInt, &available);
   setValue(params, -1, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, typeVoidPtr, &optimal);
   setValue(params, -1, NVSDK_NGX_Parameter_DLSSGetStatsCallback, typeVoidPtr, &stats);
   if (frameGenerationEnabled()) {
      static const char *const prefixes[] = {"FrameGeneration", "FrameInterpolation"};
      char name[64];
      for (int i = 0; i < 2; i++) {
         snprintf(name, sizeof(name), "%s.Available", prefixes[i]);
         setValue(params, -1, name, typeInt, &available);
         snprintf(name, sizeof(name), "%s.FeatureInitResult", prefixes[i]);
         setValue(params, -1, name, typeInt, &available);
         snprintf(name, sizeof(name), "%s.NeedsUpdatedDriver", prefixes[i]);
         setValue(params, -1, name, typeInt, &zero);
         snprintf(name, sizeof(name), "%s.MinDriverVersionMajor", prefixes[i]);
         setValue(params, -1, name, typeUInt, &driverMajor);
         snprintf(name, sizeof(name), "%s.MinDriverVersionMinor", prefixes[i]);
         setValue(params, -1, name, typeUInt, &driverMinor);
      }
   }
   params->logAccess = logAccess;
}

static NVSDK_NGX_Parameter *newParams(const char *reason)
{
   NVSDK_NGX_Parameter *params = calloc(1, sizeof(*params));
   params->vtable = paramVtable;
   params->id = (unsigned int)InterlockedIncrement(&nextParamId);
   params->logAccess = traceParams;
   populateCapabilities(params);
   if (traceParams)
      logLine("param %u: created by %s", params->id, reason);
   return params;
}

/* Log every entry; void pointers under resource-like keys are decoded as NVSDK_NGX_Resource_VK. */
static void dumpParams(const NVSDK_NGX_Parameter *params, const char *reason)
{
   if (!params) {
      logLine("%s: no parameters", reason);
      return;
   }
   logLine("%s: param %u, %d entries", reason, params->id, params->entryCount);
   for (int i = 0; i < params->entryCount; i++) {
      const ParamEntry *entry = &params->entries[i];
      char valueBuffer[64];
      formatValue(entry, valueBuffer, sizeof(valueBuffer));
      BOOL isCallback = strstr(entry->name, "Callback") != NULL;
      /* DLSS-G's camera matrices: pointers to 16 floats */
      if (entry->type == typeVoidPtr && entry->value.ptr && strncmp(entry->name, "DLSSG.", 6) == 0 &&
          (strstr(entry->name, "ClipTo") || strstr(entry->name, "ViewTo")) &&
          !IsBadReadPtr(entry->value.ptr, 16 * sizeof(float))) {
         const float *m = entry->value.ptr;
         logLine("   %s = [%g %g %g %g] [%g %g %g %g] [%g %g %g %g] [%g %g %g %g]", entry->name, m[0], m[1], m[2],
                 m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
         continue;
      }
      /* Not every pointer is a resource (DLSS-G passes queues, allocators, text...): look only at readable memory */
      if (entry->type == typeVoidPtr && entry->value.ptr && !isCallback &&
          !IsBadReadPtr(entry->value.ptr, sizeof(NVSDK_NGX_Resource_VK))) {
         const NVSDK_NGX_Resource_VK *resource = entry->value.ptr;
         if (resource->Type == NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW) {
            const NVSDK_NGX_ImageViewInfo_VK *view = &resource->Resource.ImageViewInfo;
            logLine("   %s = image view 0x%llx image 0x%llx %ux%u format %d aspect 0x%x mip %u+%u layer %u+%u rw %d",
                    entry->name, (unsigned long long)view->ImageView, (unsigned long long)view->Image, view->Width,
                    view->Height, view->Format, view->SubresourceRange.aspectMask,
                    view->SubresourceRange.baseMipLevel, view->SubresourceRange.levelCount,
                    view->SubresourceRange.baseArrayLayer, view->SubresourceRange.layerCount, resource->ReadWrite);
            continue;
         }
         if (resource->Type == NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER) {
            logLine("   %s = buffer 0x%llx size %u rw %d", entry->name,
                    (unsigned long long)resource->Resource.BufferInfo.Buffer,
                    resource->Resource.BufferInfo.SizeInBytes, resource->ReadWrite);
            continue;
         }
      }
      logLine("   %s = %s %s", entry->name, typeNames[entry->type], valueBuffer);
   }
}

/* ------------------------------------------------------------------------------------------------------------ */
/* NGX core entry points (Vulkan) */

struct NVSDK_NGX_Handle {
   unsigned int Id;
   /* Fixed at creation */
   NVSDK_NGX_Feature feature;
   int createFlags;
   unsigned int renderWidth, renderHeight;
   unsigned int outputWidth, outputHeight;
   BOOL released;
   /* Render sizes seen by EvaluateFeature (dynamic resolution) */
   unsigned int lastRenderWidth, lastRenderHeight;
   unsigned int minRenderWidth, minRenderHeight, maxRenderWidth, maxRenderHeight;
   LONG renderSizeChanges;
   LONG evaluations;
};


static LONG nextHandleId;
static LONG evaluateCount;

static void logInit(const char *function, unsigned long long appId, const wchar_t *dataPath, VkInstance instance,
                    VkPhysicalDevice physicalDevice, VkDevice device, int version)
{
   char path[MAX_PATH] = "";
   if (dataPath)
      WideCharToMultiByte(CP_UTF8, 0, dataPath, -1, path, sizeof(path), NULL, NULL);
   logLine("%s: app id 0x%llx path \"%s\" instance %p physical device %p device %p sdk version 0x%x", function, appId,
           path, (void *)instance, (void *)physicalDevice, (void *)device, version);
}

/* Remembers the device and looks up the NVX functions, through the game's gdpa or vulkan-1.dll. */
static NVSDK_NGX_Result initVulkan(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device,
                                   PFN_vkGetDeviceProcAddr gdpa)
{
   if (!device) {
      logLine("   no VkDevice: DLSS unavailable");
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
   }
   if (!gdpa) {
      HMODULE vulkanDll = GetModuleHandleA("vulkan-1.dll");
      if (!vulkanDll)
         vulkanDll = LoadLibraryA("vulkan-1.dll");
      gdpa = vulkanDll ? (PFN_vkGetDeviceProcAddr)(void *)GetProcAddress(vulkanDll, "vkGetDeviceProcAddr") : NULL;
   }
   EnterCriticalSection(&vk.lock);
   vk.instance = instance;
   vk.physicalDevice = physicalDevice;
   vk.device = device;
   vk.module = VK_NULL_HANDLE;
   vk.function = VK_NULL_HANDLE;
   vk.interpolateFunction = VK_NULL_HANDLE;
#define LOAD_DEVICE_FUNCTION(field, name) vk.field = gdpa ? (PFN_##name)(void *)gdpa(device, #name) : NULL
   LOAD_DEVICE_FUNCTION(createCuModule, vkCreateCuModuleNVX);
   LOAD_DEVICE_FUNCTION(createCuFunction, vkCreateCuFunctionNVX);
   LOAD_DEVICE_FUNCTION(destroyCuModule, vkDestroyCuModuleNVX);
   LOAD_DEVICE_FUNCTION(destroyCuFunction, vkDestroyCuFunctionNVX);
   LOAD_DEVICE_FUNCTION(cmdCuLaunchKernel, vkCmdCuLaunchKernelNVX);
   LOAD_DEVICE_FUNCTION(getImageViewHandle64, vkGetImageViewHandle64NVX);
   LOAD_DEVICE_FUNCTION(cmdCopyImage, vkCmdCopyImage);
   LOAD_DEVICE_FUNCTION(cmdPipelineBarrier, vkCmdPipelineBarrier);
#undef LOAD_DEVICE_FUNCTION
   vk.ready = vk.createCuModule && vk.createCuFunction && vk.destroyCuModule && vk.destroyCuFunction &&
              vk.cmdCuLaunchKernel && vk.getImageViewHandle64;
   LeaveCriticalSection(&vk.lock);
   if (!vk.ready) {
      logLine("   the device lacks VK_NVX_binary_import / VK_NVX_image_view_handle (is this Crispier?): "
              "DLSS unavailable");
      return NVSDK_NGX_Result_FAIL_PlatformError;
   }
   logLine("   ready: MetalFX through the Crispier NVX channel");
   return NVSDK_NGX_Result_Success;
}

static void dumpFinish(BOOL write);

static void shutdownVulkan(void)
{
   dumpFinish(FALSE); /* a dump in progress can't be written without the device */
   EnterCriticalSection(&vk.lock);
   if (vk.ready && vk.function)
      vk.destroyCuFunction(vk.device, vk.function, NULL);
   if (vk.ready && vk.interpolateFunction)
      vk.destroyCuFunction(vk.device, vk.interpolateFunction, NULL);
   if (vk.ready && vk.module)
      vk.destroyCuModule(vk.device, vk.module, NULL);
   vk.function = VK_NULL_HANDLE;
   vk.interpolateFunction = VK_NULL_HANDLE;
   vk.module = VK_NULL_HANDLE;
   vk.ready = FALSE;
   vk.device = VK_NULL_HANDLE;
   LeaveCriticalSection(&vk.lock);
}

/* The channel module and one of its functions (KK_MFX_FUNCTION_*), created once per device. */
static BOOL ensureFunction(const char *name, VkCuFunctionNVX *function)
{
   EnterCriticalSection(&vk.lock);
   VkResult result = VK_SUCCESS;
   if (vk.ready && !vk.module) {
      const VkCuModuleCreateInfoNVX moduleInfo = {VK_STRUCTURE_TYPE_CU_MODULE_CREATE_INFO_NVX, NULL,
                                                  strlen(KK_MFX_MODULE_MAGIC), KK_MFX_MODULE_MAGIC};
      result = vk.createCuModule(vk.device, &moduleInfo, NULL, &vk.module);
      if (result != VK_SUCCESS)
         vk.module = VK_NULL_HANDLE;
   }
   if (vk.ready && vk.module && !*function) {
      const VkCuFunctionCreateInfoNVX functionInfo = {VK_STRUCTURE_TYPE_CU_FUNCTION_CREATE_INFO_NVX, NULL,
                                                      vk.module, name};
      result = vk.createCuFunction(vk.device, &functionInfo, NULL, function);
      if (result != VK_SUCCESS)
         *function = VK_NULL_HANDLE;
   }
   if (result != VK_SUCCESS)
      logLine("   creating the MetalFX function %s failed (VkResult %d); is this Crispier?", name, result);
   BOOL ok = *function != VK_NULL_HANDLE;
   LeaveCriticalSection(&vk.lock);
   return ok;
}

static BOOL ensureUpscaler(void)
{
   return ensureFunction(KK_MFX_FUNCTION_UPSCALE, &vk.function);
}

/* Frame generation is offered unless KK_NGX_FG=0 or a file named fg.disable sits next to this DLL; the game still
 * decides whether to turn it on. */
static BOOL frameGenerationEnabled(void)
{
   static LONG state; /* 0 unknown, 1 off, 2 on */
   if (!state) {
      BOOL on = TRUE;
      char value[8];
      if (GetEnvironmentVariableA("KK_NGX_FG", value, sizeof(value)))
         on = value[0] != '0';
      char path[MAX_PATH];
      HMODULE self = NULL;
      if (on && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                      GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (const char *)(void *)frameGenerationEnabled, &self) &&
          GetModuleFileNameA(self, path, sizeof(path))) {
         char *slash = strrchr(path, '\\');
         if (slash && (size_t)(slash - path) + sizeof("\\fg.disable") <= sizeof(path)) {
            strcpy(slash, "\\fg.disable");
            on = GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES;
         }
      }
      InterlockedExchange(&state, on ? 2 : 1);
      logLine("frame generation (DLSS-G through MetalFX): %s", on ? "offered" : "off (KK_NGX_FG=0 or fg.disable)");
   }
   return state == 2;
}

static unsigned int getUInt(NVSDK_NGX_Parameter *params, const char *name, unsigned int fallback)
{
   unsigned int value = fallback;
   getValue(params, -1, name, typeUInt, &value);
   return value;
}

static float getFloat(NVSDK_NGX_Parameter *params, const char *name, float fallback)
{
   float value = fallback;
   getValue(params, -1, name, typeFloat, &value);
   return value;
}

/* An image a parameter names, for copies: a Vulkan image view's image and subresource, or a D3D12 resource's image */
typedef struct {
   VkImage image;
   uint32_t layer, mip;
   uint32_t width, height;
   VkFormat format;
   VkImageAspectFlags aspect;
   int dxgiFormat; /* D3D12 resources, else -1 */
} ImageRef;

#ifdef KK_NGX_D3D12
/* D3D12 games store ID3D12Resource pointers (SetD3d12Resource); src/ngxD3D12.c views them. */
static uint64_t d3d12ViewHandle(ID3D12Resource *resource, VkDescriptorType descriptorType);
static BOOL d3d12Image(ID3D12Resource *resource, ImageRef *ref);
static BOOL d3d12ResourceSize(ID3D12Resource *resource, unsigned int *width, unsigned int *height);
static BOOL d3d12Session(void);

static enum ValueType storedType(NVSDK_NGX_Parameter *params, const char *name)
{
   const ParamEntry *entry = findEntry(params, name, FALSE);
   return entry ? entry->type : typeNone;
}

/* A D3D12 resource: stored with SetD3d12Resource, or as a plain pointer (Set(void *)), which Streamline uses for every
 * resource it passes (Forza Horizon 6), once NGX runs on a D3D12 device */
static BOOL isD3D12Resource(NVSDK_NGX_Parameter *params, const char *name)
{
   const enum ValueType type = storedType(params, name);
   return type == typeD3D12 || (type == typeVoidPtr && d3d12Session());
}
#endif

/* An image view resource as a 64-bit NVX handle, 0 if missing or not an image view. */
static uint64_t viewHandle(NVSDK_NGX_Parameter *params, const char *name, VkDescriptorType descriptorType)
{
   void *pointer = NULL;
   if (getValue(params, -1, name, typeVoidPtr, &pointer) != NVSDK_NGX_Result_Success || !pointer)
      return 0;
#ifdef KK_NGX_D3D12
   if (isD3D12Resource(params, name))
      return d3d12ViewHandle(pointer, descriptorType);
#endif
   const NVSDK_NGX_Resource_VK *resource = pointer;
   if (resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !resource->Resource.ImageViewInfo.ImageView)
      return 0;
   const VkImageViewHandleInfoNVX info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_HANDLE_INFO_NVX, NULL,
                                          resource->Resource.ImageViewInfo.ImageView, descriptorType, VK_NULL_HANDLE};
   return vk.getImageViewHandle64(vk.device, &info);
}

/* The Vulkan image view resource stored under name, or NULL (absent, or a D3D12 resource) */
static const NVSDK_NGX_ImageViewInfo_VK *vkImageView(NVSDK_NGX_Parameter *params, const char *name)
{
   void *pointer = NULL;
   if (getValue(params, -1, name, typeVoidPtr, &pointer) != NVSDK_NGX_Result_Success || !pointer)
      return NULL;
#ifdef KK_NGX_D3D12
   if (isD3D12Resource(params, name))
      return NULL;
#endif
   const NVSDK_NGX_Resource_VK *resource = pointer;
   if (resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !resource->Resource.ImageViewInfo.Image)
      return NULL;
   return &resource->Resource.ImageViewInfo;
}

static VkImageAspectFlags aspectOf(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_D16_UNORM:
   case VK_FORMAT_D32_SFLOAT:
   case VK_FORMAT_X8_D24_UNORM_PACK32:
   case VK_FORMAT_D16_UNORM_S8_UINT:
   case VK_FORMAT_D24_UNORM_S8_UINT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return VK_IMAGE_ASPECT_DEPTH_BIT;
   case VK_FORMAT_S8_UINT:
      return VK_IMAGE_ASPECT_STENCIL_BIT;
   default:
      return VK_IMAGE_ASPECT_COLOR_BIT;
   }
}

/* The image stored under name, Vulkan or D3D12 (the D3D12 path's resources aren't NVSDK_NGX_Resource_VK, so
 * vkImageView gives nothing for them) */
static BOOL imageRef(NVSDK_NGX_Parameter *params, const char *name, ImageRef *ref)
{
   memset(ref, 0, sizeof(*ref));
   ref->dxgiFormat = -1;
   void *pointer = NULL;
   if (getValue(params, -1, name, typeVoidPtr, &pointer) != NVSDK_NGX_Result_Success || !pointer)
      return FALSE;
#ifdef KK_NGX_D3D12
   if (isD3D12Resource(params, name))
      return d3d12Image(pointer, ref);
#endif
   const NVSDK_NGX_ImageViewInfo_VK *view = vkImageView(params, name);
   if (!view)
      return FALSE;
   ref->image = view->Image;
   ref->layer = view->SubresourceRange.baseArrayLayer;
   ref->mip = view->SubresourceRange.baseMipLevel;
   ref->width = view->Width;
   ref->height = view->Height;
   ref->format = view->Format;
   ref->aspect = aspectOf(view->Format);
   return ref->image != VK_NULL_HANDLE;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init(unsigned long long appId, const wchar_t *dataPath,
                                                             VkInstance instance, VkPhysicalDevice physicalDevice,
                                                             VkDevice device, PFN_vkGetInstanceProcAddr gipa,
                                                             PFN_vkGetDeviceProcAddr gdpa,
                                                             const NVSDK_NGX_FeatureCommonInfo *featureInfo,
                                                             NVSDK_NGX_Version version)
{
   /* Older SDKs pass other things where gipa/gdpa are now, so look the functions up ourselves. */
   logInit("NVSDK_NGX_VULKAN_Init", appId, dataPath, instance, physicalDevice, device, (int)version);
   return initVulkan(instance, physicalDevice, device, NULL);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_Ext(unsigned long long appId, const wchar_t *dataPath,
                                                                 VkInstance instance,
                                                                 VkPhysicalDevice physicalDevice, VkDevice device,
                                                                 NVSDK_NGX_Version version,
                                                                 const NVSDK_NGX_Parameter *params)
{
   logInit("NVSDK_NGX_VULKAN_Init_Ext", appId, dataPath, instance, physicalDevice, device, (int)version);
   return initVulkan(instance, physicalDevice, device, NULL);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_Ext2(unsigned long long appId,
                                                                  const wchar_t *dataPath, VkInstance instance,
                                                                  VkPhysicalDevice physicalDevice, VkDevice device,
                                                                  PFN_vkGetInstanceProcAddr gipa,
                                                                  PFN_vkGetDeviceProcAddr gdpa,
                                                                  NVSDK_NGX_Version version,
                                                                  const NVSDK_NGX_Parameter *params)
{
   logInit("NVSDK_NGX_VULKAN_Init_Ext2", appId, dataPath, instance, physicalDevice, device, (int)version);
   return initVulkan(instance, physicalDevice, device, gdpa);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_ProjectID(
   const char *projectId, NVSDK_NGX_EngineType engineType, const char *engineVersion, const wchar_t *dataPath,
   VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
   PFN_vkGetDeviceProcAddr gdpa, const NVSDK_NGX_FeatureCommonInfo *featureInfo, NVSDK_NGX_Version version)
{
   logLine("NVSDK_NGX_VULKAN_Init_ProjectID: project \"%s\" engine %d \"%s\"", projectId ? projectId : "",
           (int)engineType, engineVersion ? engineVersion : "");
   logInit("   ", 0, dataPath, instance, physicalDevice, device, (int)version);
   return initVulkan(instance, physicalDevice, device, NULL);
}

/* NGX 3.x apps (Streamline's core library) call this instead of Init_ProjectID when they pass vkGet*ProcAddr; the
 * leading arguments are Init_ProjectID's, the rest (proc addresses, SDK version, parameters) aren't needed here. */
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_ProjectID_Ext(
   const char *projectId, NVSDK_NGX_EngineType engineType, const char *engineVersion, const wchar_t *dataPath,
   VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device)
{
   logLine("NVSDK_NGX_VULKAN_Init_ProjectID_Ext: project \"%s\" engine %d \"%s\"", projectId ? projectId : "",
           (int)engineType, engineVersion ? engineVersion : "");
   logInit("   ", 0, dataPath, instance, physicalDevice, device, 0);
   return initVulkan(instance, physicalDevice, device, NULL);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_with_ProjectID(
   const char *projectId, NVSDK_NGX_EngineType engineType, const char *engineVersion, const wchar_t *dataPath,
   VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
   PFN_vkGetDeviceProcAddr gdpa, const NVSDK_NGX_FeatureCommonInfo *featureInfo, NVSDK_NGX_Version version)
{
   return NVSDK_NGX_VULKAN_Init_ProjectID(projectId, engineType, engineVersion, dataPath, instance, physicalDevice,
                                          device, gipa, gdpa, featureInfo, version);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Shutdown(void)
{
   logLine("NVSDK_NGX_VULKAN_Shutdown");
   shutdownVulkan();
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Shutdown1(VkDevice device)
{
   logLine("NVSDK_NGX_VULKAN_Shutdown1: device %p", (void *)device);
   if (!device || device == vk.device)
      shutdownVulkan();
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetParameters(NVSDK_NGX_Parameter **outParams)
{
   static NVSDK_NGX_Parameter *sharedParams;
   if (!sharedParams)
      sharedParams = newParams("NVSDK_NGX_VULKAN_GetParameters (shared)");
   populateCapabilities(sharedParams);
   if (outParams)
      *outParams = sharedParams;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_AllocateParameters(NVSDK_NGX_Parameter **outParams)
{
   NVSDK_NGX_Parameter *params = newParams("NVSDK_NGX_VULKAN_AllocateParameters");
   if (outParams)
      *outParams = params;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetCapabilityParameters(NVSDK_NGX_Parameter **outParams)
{
   NVSDK_NGX_Parameter *params = newParams("NVSDK_NGX_VULKAN_GetCapabilityParameters");
   if (outParams)
      *outParams = params;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_PopulateParameters_Impl(NVSDK_NGX_Parameter *params)
{
   if (params && params->vtable == paramVtable)
      populateCapabilities(params);
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_DestroyParameters(NVSDK_NGX_Parameter *params)
{
   if (params && params->vtable == paramVtable)
      free(params);
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetScratchBufferSize(NVSDK_NGX_Feature featureId,
                                                                             const NVSDK_NGX_Parameter *params,
                                                                             size_t *outSize)
{
   if (outSize)
      *outSize = 0;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature1(VkDevice device, VkCommandBuffer commandBuffer,
                                                                       NVSDK_NGX_Feature featureId,
                                                                       NVSDK_NGX_Parameter *params,
                                                                       NVSDK_NGX_Handle **outHandle)
{
   const BOOL frameGeneration = featureId == NVSDK_NGX_Feature_FrameGeneration && frameGenerationEnabled();
   if (featureId != NVSDK_NGX_Feature_SuperSampling && !frameGeneration) {
      logLine("NVSDK_NGX_VULKAN_CreateFeature: feature %d is not supported (DLSS Super Resolution%s)",
              (int)featureId, frameGenerationEnabled() ? " and Frame Generation" : "");
      return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
   }
   if (!params || params->vtable != paramVtable || !outHandle)
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
   if (frameGeneration) {
      dumpParams(params, "CreateFeature (frame generation) parameters");
      if (!ensureFunction(KK_MFX_FUNCTION_INTERPOLATE, &vk.interpolateFunction))
         return NVSDK_NGX_Result_FAIL_PlatformError;
      NVSDK_NGX_Handle *handle = calloc(1, sizeof(*handle));
      if (!handle)
         return NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
      handle->Id = (unsigned int)InterlockedIncrement(&nextHandleId);
      handle->feature = featureId;
      handle->outputWidth = getUInt(params, "DLSSG.Width", 0);
      handle->outputHeight = getUInt(params, "DLSSG.Height", 0);
      logLine("CreateFeature: handle %u, frame generation %ux%u", handle->Id, handle->outputWidth,
              handle->outputHeight);
      *outHandle = handle;
      return NVSDK_NGX_Result_Success;
   }
   if (!ensureUpscaler())
      return NVSDK_NGX_Result_FAIL_PlatformError;

   /* Handles are never freed: games read them again after releasing. */
   NVSDK_NGX_Handle *handle = calloc(1, sizeof(*handle));
   if (!handle)
      return NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
   handle->Id = (unsigned int)InterlockedIncrement(&nextHandleId);
   handle->feature = featureId;
   getValue(params, -1, "DLSS.Feature.Create.Flags", typeInt, &handle->createFlags);
   handle->renderWidth = getUInt(params, NVSDK_NGX_Parameter_Width, 0);
   handle->renderHeight = getUInt(params, NVSDK_NGX_Parameter_Height, 0);
   handle->outputWidth = getUInt(params, NVSDK_NGX_Parameter_OutWidth, 0);
   handle->outputHeight = getUInt(params, NVSDK_NGX_Parameter_OutHeight, 0);
   logLine("CreateFeature: handle %u, %ux%u -> %ux%u, flags 0x%x", handle->Id, handle->renderWidth,
           handle->renderHeight, handle->outputWidth, handle->outputHeight, handle->createFlags);
   if (!handle->renderWidth || !handle->renderHeight || !handle->outputWidth || !handle->outputHeight)
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
   *outHandle = handle;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature(VkCommandBuffer commandBuffer,
                                                                      NVSDK_NGX_Feature featureId,
                                                                      NVSDK_NGX_Parameter *params,
                                                                      NVSDK_NGX_Handle **outHandle)
{
   return NVSDK_NGX_VULKAN_CreateFeature1(VK_NULL_HANDLE, commandBuffer, featureId, params, outHandle);
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_ReleaseFeature(NVSDK_NGX_Handle *handle)
{
   if (!handle)
      return NVSDK_NGX_Result_FAIL_FeatureNotFound;
   logLine("ReleaseFeature: handle %u after %ld evaluations; render size changed %ld times (%ux%u to %ux%u)",
           handle->Id, handle->evaluations, handle->renderSizeChanges, handle->minRenderWidth, handle->minRenderHeight,
           handle->maxRenderWidth, handle->maxRenderHeight);
   handle->released = TRUE;
   return NVSDK_NGX_Result_Success;
}

/* An image view resource's size from its NVSDK_NGX_Resource_VK, 0 if missing. */
static void resourceSize(NVSDK_NGX_Parameter *params, const char *name, unsigned int *width, unsigned int *height)
{
   void *pointer = NULL;
   *width = *height = 0;
   if (getValue(params, -1, name, typeVoidPtr, &pointer) != NVSDK_NGX_Result_Success || !pointer)
      return;
#ifdef KK_NGX_D3D12
   if (isD3D12Resource(params, name)) {
      d3d12ResourceSize(pointer, width, height);
      return;
   }
#endif
   const NVSDK_NGX_Resource_VK *resource = pointer;
   if (resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW)
      return;
   *width = resource->Resource.ImageViewInfo.Width;
   *height = resource->Resource.ImageViewInfo.Height;
}

/* Dumps: the frame generation images of DUMP_COUNT consecutive evaluations, copied to host memory and written, some
 * evaluations later (long done on the GPU), to C:\users\Public\kk-dump-e<evaluation>-<name>-<w>x<h>-vk<VkFormat>.raw
 * (tightly packed rows; the format's texel size per pixel, depth as 32-bit floats). Evaluation k's previous real frame
 * is evaluation k-1's Backbuffer (HUDLess without the UI), so a dump of 3 has two previous/current/generated sets.
 * OutputReal is dumped after this evaluation wrote it: the real frame DLSS-G presents after the generated one.
 * Triggers: KK_NGX_DUMP=<n> (the n-th frame generation evaluation of the session), the file
 * C:\users\Public\kk-dump.now (deleted when seen), or a new value of DUMP_NOW in the control file. */
#define DUMP_IMAGES 7
#define DUMP_MAX_FRAMES 8
#define DUMP_WRITE_DELAY 16
static const char *const dumpNames[DUMP_IMAGES] = {"DLSSG.HUDLess", "DLSSG.Backbuffer", "DLSSG.UI",
                                                   "DLSSG.OutputInterpolated", "DLSSG.OutputReal", "DLSSG.MVecs",
                                                   "DLSSG.Depth"};
static struct {
   int envAt;       /* KK_NGX_DUMP, -1 not read yet */
   LONG startAt;    /* the first evaluation to copy, 0 none pending */
   int frames;      /* evaluations to copy */
   int copied;      /* evaluations copied so far */
   LONG writeAt;    /* the evaluation at which to write them, 0 none */
   char lastToken[SWITCH_SIZE];
   struct {
      VkBuffer buffer;
      VkDeviceMemory memory;
      VkDeviceSize size;
      char name[128];
   } slots[DUMP_MAX_FRAMES][DUMP_IMAGES];
} dump = {.envAt = -1, .lastToken = "0"};

/* Bytes per texel of a format a dump can copy, 0 for the others */
static uint32_t texelSize(VkFormat format, VkImageAspectFlags aspect)
{
   if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT)
      return format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_D16_UNORM_S8_UINT ? 2 : 4;
   switch (format) {
   case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
   case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: case VK_FORMAT_R16G16_SFLOAT:
   case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT:
      return 4;
   case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT:
      return 8;
   case VK_FORMAT_R32G32B32A32_SFLOAT:
      return 16;
   case VK_FORMAT_R8_UNORM:
      return 1;
   case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM:
      return 2;
   default:
      return 0;
   }
}

#define VKF(name) PFN_##name name##_ = vulkanDll ? (PFN_##name)(void *)GetProcAddress(vulkanDll, #name) : NULL

/* Writes (or, with write FALSE, just frees) what the dump copied */
static void dumpFinish(BOOL write)
{
   HMODULE vulkanDll = GetModuleHandleA("vulkan-1.dll");
   VKF(vkMapMemory); VKF(vkUnmapMemory); VKF(vkFreeMemory); VKF(vkDestroyBuffer);
   int written = 0, failed = 0;
   for (int f = 0; f < DUMP_MAX_FRAMES; f++)
      for (int i = 0; i < DUMP_IMAGES; i++) {
         if (!dump.slots[f][i].buffer)
            continue;
         if (!vkMapMemory_ || !vkUnmapMemory_ || !vkFreeMemory_ || !vkDestroyBuffer_ || !vk.device)
            return; /* no device any more: nothing can be freed */
         void *data = NULL;
         VkResult result = write ? vkMapMemory_(vk.device, dump.slots[f][i].memory, 0, dump.slots[f][i].size, 0, &data)
                                 : VK_NOT_READY;
         if (result == VK_SUCCESS) {
            char path[192];
            snprintf(path, sizeof(path), "C:\\users\\Public\\kk-dump-%s.raw", dump.slots[f][i].name);
            FILE *file = fopen(path, "wb");
            size_t done = file ? fwrite(data, 1, (size_t)dump.slots[f][i].size, file) : 0;
            if (file)
               fclose(file);
            vkUnmapMemory_(vk.device, dump.slots[f][i].memory);
            if (done == dump.slots[f][i].size) {
               logLine("dump: wrote %s (%llu bytes)", path, (unsigned long long)done);
               written++;
            } else {
               logLine("dump: writing %s failed (%s, %zu of %llu bytes)", path, file ? "short write" : "can't open",
                       done, (unsigned long long)dump.slots[f][i].size);
               failed++;
            }
         } else if (write) {
            logLine("dump: mapping %s failed (VkResult %d)", dump.slots[f][i].name, result);
            failed++;
         }
         vkDestroyBuffer_(vk.device, dump.slots[f][i].buffer, NULL);
         vkFreeMemory_(vk.device, dump.slots[f][i].memory, NULL);
         dump.slots[f][i].buffer = VK_NULL_HANDLE;
         dump.slots[f][i].memory = VK_NULL_HANDLE;
      }
   if (write)
      logLine("dump: done, %d files written, %d failed", written, failed);
   dump.writeAt = 0;
   dump.startAt = 0;
   dump.copied = 0;
}

/* Copies this evaluation's images into host-visible buffers, after everything the evaluation recorded */
static void dumpCopy(NVSDK_NGX_Parameter *params, VkCommandBuffer commandBuffer, LONG evaluation, int frame)
{
   HMODULE vulkanDll = GetModuleHandleA("vulkan-1.dll");
   VKF(vkCreateBuffer); VKF(vkGetBufferMemoryRequirements); VKF(vkAllocateMemory); VKF(vkBindBufferMemory);
   VKF(vkGetPhysicalDeviceMemoryProperties); VKF(vkCmdCopyImageToBuffer); VKF(vkDestroyBuffer); VKF(vkFreeMemory);
   if (!vkCreateBuffer_ || !vkGetBufferMemoryRequirements_ || !vkAllocateMemory_ || !vkBindBufferMemory_ ||
       !vkGetPhysicalDeviceMemoryProperties_ || !vkCmdCopyImageToBuffer_ || !vkDestroyBuffer_ || !vkFreeMemory_ ||
       !vk.cmdPipelineBarrier) {
      logLine("dump: e%ld: Vulkan functions missing", (long)evaluation);
      return;
   }
   VkPhysicalDeviceMemoryProperties memoryProperties;
   vkGetPhysicalDeviceMemoryProperties_(vk.physicalDevice, &memoryProperties);
   const VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   vk.cmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                         &barrier, 0, NULL, 0, NULL);
   int copies = 0;
   for (int i = 0; i < DUMP_IMAGES; i++) {
      ImageRef ref;
      if (!imageRef(params, dumpNames[i], &ref) || !ref.width || !ref.height) {
         logLine("dump: e%ld %s: no image", (long)evaluation, dumpNames[i]);
         continue;
      }
      const uint32_t texel = texelSize(ref.format, ref.aspect);
      if (!texel) {
         logLine("dump: e%ld %s: format %d (DXGI %d) not dumped", (long)evaluation, dumpNames[i], ref.format,
                 ref.dxgiFormat);
         continue;
      }
      const VkDeviceSize size = (VkDeviceSize)ref.width * ref.height * texel;
      const VkBufferCreateInfo bufferInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size,
                                             VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      VkResult result = vkCreateBuffer_(vk.device, &bufferInfo, NULL, &buffer);
      if (result != VK_SUCCESS) {
         logLine("dump: e%ld %s: vkCreateBuffer (%llu bytes) failed: VkResult %d", (long)evaluation, dumpNames[i],
                 (unsigned long long)size, result);
         continue;
      }
      VkMemoryRequirements requirements;
      vkGetBufferMemoryRequirements_(vk.device, buffer, &requirements);
      uint32_t type = UINT32_MAX;
      const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      for (uint32_t t = 0; t < memoryProperties.memoryTypeCount && type == UINT32_MAX; t++)
         if ((requirements.memoryTypeBits & (1u << t)) &&
             (memoryProperties.memoryTypes[t].propertyFlags & wanted) == wanted)
            type = t;
      const VkMemoryAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, requirements.size, type};
      result = type == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT
                                  : vkAllocateMemory_(vk.device, &allocateInfo, NULL, &memory);
      if (result == VK_SUCCESS)
         result = vkBindBufferMemory_(vk.device, buffer, memory, 0);
      if (result != VK_SUCCESS) {
         logLine("dump: e%ld %s: host memory (%llu bytes, type %u) failed: VkResult %d", (long)evaluation,
                 dumpNames[i], (unsigned long long)requirements.size, type, result);
         if (memory)
            vkFreeMemory_(vk.device, memory, NULL);
         vkDestroyBuffer_(vk.device, buffer, NULL);
         continue;
      }
      const VkBufferImageCopy region = {
         .imageSubresource = {ref.aspect, ref.mip, ref.layer, 1},
         .imageExtent = {ref.width, ref.height, 1},
      };
      /* Crispier doesn't track layouts; GENERAL is what DLSS-G's resources are in */
      vkCmdCopyImageToBuffer_(commandBuffer, ref.image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
      dump.slots[frame][i].buffer = buffer;
      dump.slots[frame][i].memory = memory;
      dump.slots[frame][i].size = size;
      snprintf(dump.slots[frame][i].name, sizeof(dump.slots[frame][i].name), "e%ld-%s-%ux%u-vk%d", (long)evaluation,
               dumpNames[i] + 6, ref.width, ref.height, ref.format);
      copies++;
   }
   vk.cmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                         &barrier, 0, NULL, 0, NULL);
   logLine("dump: copying %d frame generation images at evaluation %ld (%d of %d)", copies, (long)evaluation,
           frame + 1, dump.frames);
}
#undef VKF

/* Called at the end of every frame generation evaluation, after its commands */
static void dumpSchedule(NVSDK_NGX_Parameter *params, VkCommandBuffer commandBuffer, LONG evaluation)
{
   if (dump.envAt < 0) {
      char value[16];
      dump.envAt = GetEnvironmentVariableA("KK_NGX_DUMP", value, sizeof(value)) ? atoi(value) : 0;
   }
   if (dump.writeAt && evaluation >= dump.writeAt) {
      dumpFinish(TRUE);
      return;
   }
   const BOOL busy = dump.startAt || dump.writeAt;
   if (!busy) {
      const char *token = switchValue(SW_DUMP_NOW);
      BOOL now = FALSE;
      if (strcmp(token, dump.lastToken) != 0) {
         now = strcmp(token, "0") != 0 && token[0];
         snprintf(dump.lastToken, sizeof(dump.lastToken), "%s", token);
      }
      if (evaluation % 8 == 0 && GetFileAttributesA("C:\\users\\Public\\kk-dump.now") != INVALID_FILE_ATTRIBUTES) {
         DeleteFileA("C:\\users\\Public\\kk-dump.now");
         now = TRUE;
      }
      if (now || (dump.envAt > 0 && evaluation == dump.envAt)) {
         int frames = atoi(switchValue(SW_DUMP_COUNT));
         dump.frames = frames < 1 ? 1 : frames > DUMP_MAX_FRAMES ? DUMP_MAX_FRAMES : frames;
         dump.startAt = evaluation;
         dump.copied = 0;
         dumpParams(params, "dump: frame generation parameters");
      }
   }
   if (dump.startAt && evaluation >= dump.startAt) {
      dumpCopy(params, commandBuffer, evaluation, dump.copied);
      if (++dump.copied >= dump.frames) {
         dump.startAt = 0;
         dump.writeAt = evaluation + DUMP_WRITE_DELAY;
      }
   }
}

/* The frame interval for MetalFX, by KK_NGX_FG_DT: "raw", the wall-clock time since the previous evaluation (what
 * crispier-ngx always passed; 0 after a gap over 0.25 s); "smooth", its running average; "fixed:<ms>"; "0", unknown (the
 * driver then uses 1/60 s). A native test with a pan finds MetalFX's generated frame at the
 * midpoint whatever the interval, so this is an A/B switch, not a fix. */
static float frameInterval(float *rawOut)
{
   static LARGE_INTEGER lastTime, frequency;
   static float smoothed;
   LARGE_INTEGER now;
   QueryPerformanceCounter(&now);
   if (!frequency.QuadPart)
      QueryPerformanceFrequency(&frequency);
   float raw = 0.0f;
   if (lastTime.QuadPart && frequency.QuadPart)
      raw = (float)((double)(now.QuadPart - lastTime.QuadPart) / (double)frequency.QuadPart);
   lastTime = now;
   if (raw > 0.25f)
      raw = 0.0f;
   if (raw > 0.0f)
      smoothed = smoothed > 0.0f ? smoothed + 0.1f * (raw - smoothed) : raw;
   *rawOut = raw;
   const char *mode = switchValue(SW_FG_DT);
   if (_stricmp(mode, "smooth") == 0)
      return smoothed;
   if (_strnicmp(mode, "fixed:", 6) == 0) {
      const float ms = (float)atof(mode + 6);
      return ms > 0.0f && ms < 250.0f ? ms / 1000.0f : 0.0f;
   }
   if (strcmp(mode, "0") == 0)
      return 0.0f;
   return raw;
}

/* The depth convention of the game's projection (DLSSG.CameraViewToClip, 16 floats, row or column vectors): 1
 * inverted (the far plane at depth 0), 0 normal (at 1), -1 when it isn't a perspective projection with far well beyond
 * near. In a perspective projection clip w is the view depth (one of elements 11 and 14 is 1 or -1, element 15 is 0)
 * and the depth at infinity is element 10 over it. */
static int projectionDepthInverted(NVSDK_NGX_Parameter *params)
{
   void *pointer = NULL;
   if (getValue(params, -1, "DLSSG.CameraViewToClip", typeVoidPtr, &pointer) != NVSDK_NGX_Result_Success || !pointer ||
       IsBadReadPtr(pointer, 16 * sizeof(float)))
      return -1;
   const float *m = pointer;
   const float w11 = m[11] < 0.0f ? -m[11] : m[11], w14 = m[14] < 0.0f ? -m[14] : m[14];
   const float farDepth = m[10] < 0.0f ? -m[10] : m[10];
   const BOOL perspective = m[15] > -1e-6f && m[15] < 1e-6f &&
                            ((w11 > 0.9999f && w11 < 1.0001f) || (w14 > 0.9999f && w14 < 1.0001f));
   if (!perspective)
      return -1;
   if (farDepth < 0.1f)
      return 1;
   return farDepth > 0.99f && farDepth < 1.1f ? 0 : -1;
}

/* Frame generation (DLSS-G): one generated frame between the previous backbuffer and this one, through
 * Crispier's MetalFX frame interpolator. Parameter names are DLSS-G's (sl.dlss_g); every parameter is
 * logged for the first evaluations so the mapping can be checked against a real run. */
static LONG fgEvaluations; /* every frame generation evaluation of the session, across feature handles */

static NVSDK_NGX_Result evaluateFrameGeneration(VkCommandBuffer commandBuffer, NVSDK_NGX_Handle *handle,
                                                NVSDK_NGX_Parameter *params)
{
   if (!commandBuffer || !params || params->vtable != paramVtable || !vk.interpolateFunction)
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
   LONG evaluation = InterlockedIncrement(&handle->evaluations);
   const LONG sessionEvaluation = InterlockedIncrement(&fgEvaluations);
   BOOL logThis = evaluation <= 3 || evaluation % 3600 == 0;
   if (logThis)
      dumpParams(params, "EvaluateFeature (frame generation) parameters");
   refreshSwitches();

   int enable = 1;
   getValue(params, -1, "DLSSG.EnableInterp", typeInt, &enable);
   if (!enable) {
      if (logThis)
         logLine("EvaluateFeature (frame generation) #%ld: interpolation disabled by the game", evaluation);
      return NVSDK_NGX_Result_Success;
   }

   /* With a HUD-less color, interpolate the scene alone and let MetalFX put the UI back: from the UI image when
    * there's one, else from the backbuffer, which is the HUD-less color with the UI composited over it (MetalFX takes
    * the difference as the UI). Without, the HUD and reticle are interpolated with the scene and move with it. */
   uint64_t backbuffer = viewHandle(params, "DLSSG.Backbuffer", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
   /* KK_NGX_HUDLESS=0 interpolates the backbuffer, HUD and all, even when there's a HUD-less color */
   const BOOL hudlessWanted = !switchIs(SW_HUDLESS, "0");
   uint64_t hudless = hudlessWanted ? viewHandle(params, "DLSSG.HUDLess", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) : 0;
   /* The game's separate UI image only with KK_NGX_UI_IMAGE=1: by default MetalFX takes the UI from the backbuffer
    * (the HUD-less color with the UI over it), as crispier-ffx does for FSR. With Dark Ages' UI image the generated frames
    * came out duller than the real ones. */
   const BOOL uiImageWanted = switchIs(SW_UI_IMAGE, "1");
   uint64_t ui = uiImageWanted ? viewHandle(params, "DLSSG.UI", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) : 0;
   /* KK_NGX_UI_FROM_HUDLESS=1: the image tagged HUD-less is the game's UI layer (color and coverage alpha; DOOM: The
    * Dark Ages tags it so, and its UI tag is an unfinished scene): the driver takes that UI back out of the backbuffer
    * (KK_MFX_INTERPOLATE_UI_UNCOMPOSITE), interpolates the HUD-less result and lets MetalFX put the UI over the
    * generated frame. UI_SEPARATE goes with it: a driver without UI_UNCOMPOSITE interpolates the backbuffer, HUD and
    * all, with the UI over it, as before. */
   static int uiFromHudless = -1;
   if (uiFromHudless < 0) {
      char value[8];
      uiFromHudless = GetEnvironmentVariableA("KK_NGX_UI_FROM_HUDLESS", value, sizeof(value)) && value[0] == '1';
   }
   /* In that mode the driver also puts the real frame under the UI in the generated frame
    * (KK_MFX_INTERPOLATE_UI_MASK), as its blending and antialiased edges leave HUD in what un-compositing gives:
    * KK_NGX_UI_MASK=0 and KK_NGX_UI_UNCOMPOSITE=0 turn either off. It also drops motion under the UI
    * (KK_MFX_INTERPOLATE_UI_STILL), so what's left of the HUD isn't moved out from under it: KK_NGX_UI_STILL=0 */
   static int uiMaskWanted = -1, uiUncompositeWanted = -1, uiStillWanted = -1;
   if (uiMaskWanted < 0) {
      char value[8];
      uiMaskWanted = !(GetEnvironmentVariableA("KK_NGX_UI_MASK", value, sizeof(value)) && value[0] == '0');
   }
   if (uiUncompositeWanted < 0) {
      char value[8];
      uiUncompositeWanted =
         !(GetEnvironmentVariableA("KK_NGX_UI_UNCOMPOSITE", value, sizeof(value)) && value[0] == '0');
   }
   if (uiStillWanted < 0) {
      char value[8];
      uiStillWanted = !(GetEnvironmentVariableA("KK_NGX_UI_STILL", value, sizeof(value)) && value[0] == '0');
   }
   /* KK_NGX_HUDLESS_LINEAR=1: the HUD-less image holds linear color in a UNORM format while the backbuffer is sRGB
    * encoded (DOOM: The Dark Ages; both are 8-bit UNORM, so the formats can't tell): the driver encodes it before
    * interpolating (KK_MFX_INTERPOLATE_COLOR_LINEAR), so it matches the backbuffer MetalFX takes the UI from */
   static int hudlessLinear = -1;
   if (hudlessLinear < 0) {
      char value[8];
      hudlessLinear = GetEnvironmentVariableA("KK_NGX_HUDLESS_LINEAR", value, sizeof(value)) && value[0] == '1';
   }
   /* An HDR10 backbuffer (10-bit UNORM, PQ) with a HUD-less color and a UI image (DOOM: The Dark Ages with HDR on):
    * the scene and the UI come from those two, never the backbuffer. On Crispier that game's HDR backbuffer reads
    * back empty at evaluation, so taking the UI from it (and copying it to OutputReal) made every frame black. The
    * driver brings the sRGB UI to PQ at KK_NGX_HDR_UI_NITS (default the driver's 203) for MetalFX and composites it
    * over the HUD-less color into OutputReal (KK_MFX_INTERPOLATE_UI_PQ). KK_NGX_HDR_UI=0: as with SDR. */
   static int hdrUiWanted = -1, hdrUiNits = 0;
   if (hdrUiWanted < 0) {
      char value[16];
      hdrUiWanted = !(GetEnvironmentVariableA("KK_NGX_HDR_UI", value, sizeof(value)) && value[0] == '0');
      if (GetEnvironmentVariableA("KK_NGX_HDR_UI_NITS", value, sizeof(value)))
         hdrUiNits = atoi(value) > 0 && atoi(value) < 4096 ? atoi(value) : 0;
   }
   BOOL hdrUi = FALSE;
   if (hdrUiWanted && hudless && !uiFromHudless) {
      ImageRef backbufferRef;
      if (imageRef(params, "DLSSG.Backbuffer", &backbufferRef) &&
          (backbufferRef.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
           backbufferRef.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)) {
         /* An 8-bit UI layer with real alpha (Forza Horizon 6's HDR UI is A2B10G10R10, and its backbuffer is fine) */
         ImageRef uiRef;
         const BOOL uiLayer8 = imageRef(params, "DLSSG.UI", &uiRef) &&
                               (uiRef.format == VK_FORMAT_R8G8B8A8_UNORM || uiRef.format == VK_FORMAT_B8G8R8A8_UNORM ||
                                uiRef.format == VK_FORMAT_R8G8B8A8_SRGB || uiRef.format == VK_FORMAT_B8G8R8A8_SRGB);
         uint64_t uiImage = uiLayer8 ? viewHandle(params, "DLSSG.UI", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) : 0;
         if (uiImage) {
            ui = uiImage;
            hdrUi = TRUE;
         }
      }
   }
   const BOOL uiLayer = uiFromHudless && hudless && backbuffer;
   const BOOL uiSeparate = !uiLayer && hudless && ui;
   const BOOL uiComposited = !uiLayer && hudless && !ui && backbuffer;
   const BOOL useHudless = uiSeparate || uiComposited;
   const char *colorName = useHudless ? "DLSSG.HUDLess" : "DLSSG.Backbuffer";
   unsigned int width = getUInt(params, useHudless ? "DLSSG.HUDLessSubrectWidth" : "DLSSG.BackbufferSubrectWidth", 0);
   unsigned int height = getUInt(params, useHudless ? "DLSSG.HUDLessSubrectHeight" : "DLSSG.BackbufferSubrectHeight", 0);
   if (!width || !height)
      resourceSize(params, colorName, &width, &height);
   unsigned int inputWidth = getUInt(params, "DLSSG.MVecsSubrectWidth", 0);
   unsigned int inputHeight = getUInt(params, "DLSSG.MVecsSubrectHeight", 0);
   if (!inputWidth || !inputHeight)
      resourceSize(params, "DLSSG.MVecs", &inputWidth, &inputHeight);
   int reset = 0, depthInverted = 0, cameraMotionIncluded = 1;
   getValue(params, -1, "DLSSG.Reset", typeInt, &reset);
   getValue(params, -1, "DLSSG.DepthInverted", typeInt, &depthInverted);
   getValue(params, -1, "DLSSG.CameraMotionIncluded", typeInt, &cameraMotionIncluded);
   const int gameDepthInverted = depthInverted;
   /* KK_NGX_FG_DEPTH: inverted or normal instead of what the game says; auto goes by the game's projection when that
    * tells (MetalFX orders what it moves by depth, so the wrong convention puts the background over what is in front
    * of it). A game whose flag and projection disagree is logged once either way. */
   const int projectionInverted = projectionDepthInverted(params);
   if (projectionInverted >= 0 && projectionInverted != gameDepthInverted) {
      static LONG warned;
      if (!InterlockedExchange(&warned, 1))
         logLine("EvaluateFeature (frame generation) #%ld: the game says depth is %s but its projection "
                 "(DLSSG.CameraViewToClip) has it %s; KK_NGX_FG_DEPTH=auto goes by the projection (now: %s)",
                 evaluation, gameDepthInverted ? "inverted" : "normal", projectionInverted ? "inverted" : "normal",
                 switchValue(SW_FG_DEPTH));
   }
   if (switchIs(SW_FG_DEPTH, "inverted"))
      depthInverted = 1;
   else if (switchIs(SW_FG_DEPTH, "normal"))
      depthInverted = 0;
   else if (switchIs(SW_FG_DEPTH, "auto") && projectionInverted >= 0)
      depthInverted = projectionInverted;
   /* KK_NGX_FG_MV=<x>,<y> multiplies the motion scale (2304,1490 at that motion size is the scale before) */
   const float gameScaleX = getFloat(params, "DLSSG.MvecScaleX", 1.0f);
   const float gameScaleY = getFloat(params, "DLSSG.MvecScaleY", 1.0f);
   float mvFactorX = 1.0f, mvFactorY = 1.0f;
   if (!switchIs(SW_FG_MV, "game") && sscanf(switchValue(SW_FG_MV), "%f,%f", &mvFactorX, &mvFactorY) != 2)
      mvFactorX = mvFactorY = 1.0f;

   /* DLSSG.CameraFOV is in radians, which no field of view above pi can be: DOOM: The Dark Ages passes degrees (58.7),
    * and MetalFX got 3364 degrees */
   const float gameFov = getFloat(params, "DLSSG.CameraFOV", 0.0f);
   const float fov = gameFov > 3.1416f ? gameFov * (3.14159265f / 180.0f) : gameFov;
   struct kk_mfx_interpolate_params block = {
      .magic = KK_MFX_INTERPOLATE_MAGIC,
      .version = KK_MFX_INTERPOLATE_VERSION,
      .color = useHudless ? hudless : backbuffer,
      .depth = viewHandle(params, "DLSSG.Depth", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
      .motion = viewHandle(params, "DLSSG.MVecs", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
      .ui = uiLayer ? hudless : uiSeparate ? ui : uiComposited ? backbuffer : 0,
      .output = viewHandle(params, "DLSSG.OutputInterpolated", VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
      .output_real = viewHandle(params, "DLSSG.OutputReal", VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
      .width = width,
      .height = height,
      .color_x = getUInt(params, useHudless ? "DLSSG.HUDLessSubrectBaseX" : "DLSSG.BackbufferSubrectBaseX", 0),
      .color_y = getUInt(params, useHudless ? "DLSSG.HUDLessSubrectBaseY" : "DLSSG.BackbufferSubrectBaseY", 0),
      .input_width = inputWidth,
      .input_height = inputHeight,
      /* DLSSG.MvecScale brings the vectors to pixels of the motion image, whatever the game stores: Streamline
       * multiplies the game's scale by the image's size (DOOM: The Dark Ages -1152,-745; Forza Horizon 6 960,-540).
       * GTA V Enhanced stores pixels and its scale is 1: taking a scale that small as "normalized, times the size"
       * made its vectors 2304 times too long, and every moving thing in the generated frames was torn apart. */
      .mv_scale_x = mvFactorX * gameScaleX,
      .mv_scale_y = mvFactorY * gameScaleY,
      .jitter_x = getFloat(params, "DLSSG.JitterOffsetX", 0.0f),
      .jitter_y = getFloat(params, "DLSSG.JitterOffsetY", 0.0f),
      .near_plane = getFloat(params, "DLSSG.CameraNear", 0.0f),
      .far_plane = getFloat(params, "DLSSG.CameraFar", 0.0f),
      .fov = fov,
      .aspect_ratio = getFloat(params, "DLSSG.CameraAspectRatio", 0.0f),
      .flags = (reset ? KK_MFX_INTERPOLATE_RESET : 0) | (depthInverted ? KK_MFX_INTERPOLATE_DEPTH_INVERTED : 0) |
               (uiSeparate || uiLayer ? KK_MFX_INTERPOLATE_UI_SEPARATE : 0) |
               (uiLayer && uiUncompositeWanted ? KK_MFX_INTERPOLATE_UI_UNCOMPOSITE : 0) |
               (uiLayer && uiMaskWanted ? KK_MFX_INTERPOLATE_UI_MASK : 0) |
               (uiLayer && uiStillWanted ? KK_MFX_INTERPOLATE_UI_STILL : 0) |
               (useHudless && hudlessLinear ? KK_MFX_INTERPOLATE_COLOR_LINEAR : 0) |
               (hdrUi ? KK_MFX_INTERPOLATE_UI_PQ | ((uint32_t)hdrUiNits << KK_MFX_INTERPOLATE_UI_NITS_SHIFT) : 0),
   };
   float rawInterval = 0.0f;
   block.delta_time = frameInterval(&rawInterval);
   /* The color MetalFX interpolates is DLSS-G's output-size, post-upscale (unjittered) frame, while
    * DLSSG.JitterOffset is the render's jitter in render pixels: KK_NGX_FG_JITTER=0 passes none, =out scales it to
    * output pixels. No difference natively for a pan. */
   if (switchIs(SW_FG_JITTER, "0")) {
      block.jitter_x = block.jitter_y = 0.0f;
   } else if (switchIs(SW_FG_JITTER, "out")) {
      block.jitter_x *= (float)width / (float)inputWidth;
      block.jitter_y *= (float)height / (float)inputHeight;
   }

   if (!block.color || !block.depth || !block.motion || !block.output || !width || !height || !inputWidth ||
       !inputHeight) {
      if (evaluation <= 16)
         logLine("EvaluateFeature (frame generation) #%ld: missing input (color %d depth %d motion %d output %d, "
                 "%ux%u, motion %ux%u)", evaluation, block.color != 0, block.depth != 0, block.motion != 0,
                 block.output != 0, width, height, inputWidth, inputHeight);
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
   }
   /* DLSS-G presents OutputReal as the real frame after the generated one, so it must get this evaluation's
    * backbuffer, HUD and all. Without a HUD-less color the driver copies the color it interpolates there (the
    * backbuffer). With one, that color is the scene without the HUD, in the HUD-less image's format (Dark Ages: RGBA into
    * a BGRA output, so every real frame flashed with red and blue swapped and no HUD), so the backbuffer is copied here.
    * Streamline passes OutputInterpolated and OutputReal as two images that swap every frame (Forza Horizon 6): an
    * OutputReal left unwritten still holds the previous generated frame, half a frame behind, and the picture
    * alternates between two camera times. Until this copy saw D3D12 resources, Forza Horizon 6 showed exactly that shake.
    * KK_NGX_FG_REAL: copy (default), driver (the driver's copy of the interpolated color: the right time, no HUD with
    * a HUD-less color), off (nothing: the old D3D12 behaviour, to confirm the shake). */
   const BOOL realOff = switchIs(SW_FG_REAL, "off");
   const BOOL realByDriver = switchIs(SW_FG_REAL, "driver");
   ImageRef realSource, realOutput;
   BOOL copyReal = FALSE;
   if (realOff) {
      block.output_real = 0;
   } else if (useHudless && block.output_real && !realByDriver && !hdrUi) {
      copyReal = imageRef(params, "DLSSG.Backbuffer", &realSource) && imageRef(params, "DLSSG.OutputReal", &realOutput);
      if (copyReal && realSource.image == realOutput.image && realSource.layer == realOutput.layer &&
          realSource.mip == realOutput.mip) {
         copyReal = FALSE; /* already there */
         block.output_real = 0;
      } else if (copyReal && vk.cmdCopyImage) {
         block.output_real = 0;
      } else {
         copyReal = FALSE;
         static LONG warned;
         if (!InterlockedExchange(&warned, 1))
            logLine("EvaluateFeature (frame generation) #%ld: can't copy the backbuffer to OutputReal; the driver "
                    "copies the interpolated (HUD-less) color there instead", evaluation);
      }
   }
   if (logThis) {
      ImageRef refs[5];
      static const char *const names[5] = {"Backbuffer", "HUDLess", "UI", "OutputInterpolated", "OutputReal"};
      char text[512];
      size_t used = 0;
      for (int i = 0; i < 5; i++) {
         char name[40];
         snprintf(name, sizeof(name), "DLSSG.%s", names[i]);
         if (imageRef(params, name, &refs[i]))
            used += snprintf(text + used, sizeof(text) - used, " %s %ux%u vk%d dxgi%d image 0x%llx;", names[i],
                             refs[i].width, refs[i].height, refs[i].format, refs[i].dxgiFormat,
                             (unsigned long long)refs[i].image);
         else
            used += snprintf(text + used, sizeof(text) - used, " %s -;", names[i]);
         if (used >= sizeof(text))
            break;
      }
      logLine("   images:%s", text);
   }
   const VkCuLaunchInfoNVX launch = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, NULL, vk.interpolateFunction, 1, 1, 1, 1, 1,
                                     1, 0, sizeof(block), (const void *const *)&block, 0, NULL};
   vk.cmdCuLaunchKernel(commandBuffer, &launch);
   if (copyReal) {
      const uint32_t copyWidth = getUInt(params, "DLSSG.BackbufferSubrectWidth", realSource.width);
      const uint32_t copyHeight = getUInt(params, "DLSSG.BackbufferSubrectHeight", realSource.height);
      const VkImageCopy region = {
         .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, realSource.mip, realSource.layer, 1},
         .srcOffset = {(int32_t)getUInt(params, "DLSSG.BackbufferSubrectBaseX", 0),
                       (int32_t)getUInt(params, "DLSSG.BackbufferSubrectBaseY", 0), 0},
         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, realOutput.mip, realOutput.layer, 1},
         .dstOffset = {(int32_t)block.output_x, (int32_t)block.output_y, 0},
         .extent = {copyWidth, copyHeight, 1},
      };
      /* Crispier doesn't track layouts; GENERAL is what DLSS-G's resources are in */
      vk.cmdCopyImage(commandBuffer, realSource.image, VK_IMAGE_LAYOUT_GENERAL, realOutput.image,
                      VK_IMAGE_LAYOUT_GENERAL, 1, &region);
   }
   dumpSchedule(params, commandBuffer, sessionEvaluation);
   if (logThis || sessionEvaluation % 600 == 0)
      logLine("EvaluateFeature (frame generation) #%ld (session %ld): handle %u, %ux%u from %s, motion %ux%u scale "
              "%.3f,%.3f (game %.3f,%.3f, %s; camera motion %s), depth %s (game %d, projection %d, %s), jitter %.3f,%.3f (%s), near "
              "%.3f far %.1f fov %.3f rad (game %.3f) aspect %.3f, UI %s, reset %d, interval "
              "%.4f s (raw %.4f, %s), real frame %s", evaluation, (long)sessionEvaluation, handle->Id, width, height,
              colorName, inputWidth, inputHeight, block.mv_scale_x, block.mv_scale_y, gameScaleX, gameScaleY,
              switchValue(SW_FG_MV), cameraMotionIncluded ? "included" : "not included",
              depthInverted ? "inverted" : "normal", gameDepthInverted, projectionInverted, switchValue(SW_FG_DEPTH),
              block.jitter_x,
              block.jitter_y, switchValue(SW_FG_JITTER), block.near_plane, block.far_plane, block.fov, gameFov,
              block.aspect_ratio,
              uiLayer ? "layer (HUD-less tag)" : hdrUi ? "separate image, HDR (PQ)" : uiSeparate ? "separate image" :
              uiComposited ? "from the backbuffer" : "none",
              reset, block.delta_time, rawInterval, switchValue(SW_FG_DT),
              copyReal ? "backbuffer copy" : block.output_real ? "driver copy" : realOff ? "not written (off)" : "none");
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_EvaluateFeature(VkCommandBuffer commandBuffer,
                                                                        const NVSDK_NGX_Handle *handle,
                                                                        const NVSDK_NGX_Parameter *constParams,
                                                                        void *progressCallback)
{
   NVSDK_NGX_Parameter *params = (NVSDK_NGX_Parameter *)constParams;
   if (!handle || handle->released)
      return NVSDK_NGX_Result_FAIL_FeatureNotFound;
   if (handle->feature == NVSDK_NGX_Feature_FrameGeneration)
      return evaluateFrameGeneration(commandBuffer, (NVSDK_NGX_Handle *)handle, params);
   if (!commandBuffer || !params || params->vtable != paramVtable || !vk.function)
      return NVSDK_NGX_Result_FAIL_InvalidParameter;

   LONG count = InterlockedIncrement(&evaluateCount);
   BOOL logThis = count <= 2 || count % 3600 == 0;
   if (logThis)
      dumpParams(params, "EvaluateFeature parameters");

   int reset = 0;
   getValue(params, -1, "Reset", typeInt, &reset);
   /* DLSS sharpens when the game asks (DoSharpening, strength -1..1); MetalFX sharpening takes 0..1 */
   float sharpness = 0.0f;
   if (handle->createFlags & NVSDK_NGX_DLSS_Feature_Flags_DoSharpening) {
      sharpness = getFloat(params, NVSDK_NGX_Parameter_Sharpness, 0.0f);
      sharpness = sharpness < 0.0f ? 0.0f : (sharpness > 1.0f ? 1.0f : sharpness);
   }
   struct kk_mfx_upscale_params block = {
      .magic = KK_MFX_PARAMS_MAGIC,
      .version = KK_MFX_PARAMS_VERSION,
      .color = viewHandle(params, "Color", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
      .depth = viewHandle(params, "Depth", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
      .motion = viewHandle(params, "MotionVectors", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
      .output = viewHandle(params, "Output", VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
      .exposure = viewHandle(params, "ExposureTexture", VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
      .render_width = getUInt(params, "DLSS.Render.Subrect.Dimensions.Width", handle->renderWidth),
      .render_height = getUInt(params, "DLSS.Render.Subrect.Dimensions.Height", handle->renderHeight),
      .output_width = handle->outputWidth,
      .output_height = handle->outputHeight,
      .color_x = getUInt(params, "DLSS.Input.Color.Subrect.Base.X", 0),
      .color_y = getUInt(params, "DLSS.Input.Color.Subrect.Base.Y", 0),
      .depth_x = getUInt(params, "DLSS.Input.Depth.Subrect.Base.X", 0),
      .depth_y = getUInt(params, "DLSS.Input.Depth.Subrect.Base.Y", 0),
      .motion_x = getUInt(params, "DLSS.Input.MV.Subrect.Base.X", 0),
      .motion_y = getUInt(params, "DLSS.Input.MV.Subrect.Base.Y", 0),
      .output_x = getUInt(params, "DLSS.Output.Subrect.Base.X", 0),
      .output_y = getUInt(params, "DLSS.Output.Subrect.Base.Y", 0),
      .jitter_x = getFloat(params, "Jitter.Offset.X", 0.0f),
      .jitter_y = getFloat(params, "Jitter.Offset.Y", 0.0f),
      .mv_scale_x = getFloat(params, "MV.Scale.X", 1.0f),
      .mv_scale_y = getFloat(params, "MV.Scale.Y", 1.0f),
      .pre_exposure = getFloat(params, "DLSS.Pre.Exposure", 1.0f),
      .flags = (uint32_t)handle->createFlags | (reset ? KK_MFX_FLAG_RESET : 0),
      .max_render_width = handle->renderWidth,
      .max_render_height = handle->renderHeight,
      .sharpness = sharpness,
   };
   /* Dynamic resolution shows up as render size changes between evaluations */
   NVSDK_NGX_Handle *feature = (NVSDK_NGX_Handle *)handle;
   LONG evaluation = InterlockedIncrement(&feature->evaluations);
   if (evaluation == 1) {
      feature->minRenderWidth = feature->maxRenderWidth = block.render_width;
      feature->minRenderHeight = feature->maxRenderHeight = block.render_height;
   } else if (block.render_width != feature->lastRenderWidth || block.render_height != feature->lastRenderHeight) {
      LONG changes = InterlockedIncrement(&feature->renderSizeChanges);
      if (changes <= 64 || changes % 1000 == 0)
         logLine("EvaluateFeature: handle %u render size %ux%u -> %ux%u at evaluation %ld (change %ld)", feature->Id,
                 feature->lastRenderWidth, feature->lastRenderHeight, block.render_width, block.render_height,
                 evaluation, changes);
   }
   feature->lastRenderWidth = block.render_width;
   feature->lastRenderHeight = block.render_height;
   if (block.render_width < feature->minRenderWidth) feature->minRenderWidth = block.render_width;
   if (block.render_height < feature->minRenderHeight) feature->minRenderHeight = block.render_height;
   if (block.render_width > feature->maxRenderWidth) feature->maxRenderWidth = block.render_width;
   if (block.render_height > feature->maxRenderHeight) feature->maxRenderHeight = block.render_height;

   if (!block.color || !block.depth || !block.motion || !block.output) {
      if (count <= 16)
         logLine("EvaluateFeature #%ld: a required resource is missing (color %d depth %d motion %d output %d)", count,
                 block.color != 0, block.depth != 0, block.motion != 0, block.output != 0);
      return NVSDK_NGX_Result_FAIL_InvalidParameter;
   }

   /* Crispier copies the block while recording (kk_mfx_channel.h), so the stack copy is enough. */
   const VkCuLaunchInfoNVX launch = {VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX, NULL, vk.function, 1, 1, 1, 1, 1, 1, 0,
                                     sizeof(block), (const void *const *)&block, 0, NULL};
   vk.cmdCuLaunchKernel(commandBuffer, &launch);
   if (logThis)
      logLine("EvaluateFeature #%ld: handle %u, %ux%u -> %ux%u, jitter %.3f,%.3f, reset %d, sharpness %.3f", count,
              handle->Id, block.render_width, block.render_height, block.output_width, block.output_height,
              block.jitter_x, block.jitter_y, reset, block.sharpness);
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_EvaluateFeature_C(VkCommandBuffer commandBuffer,
                                                                          const NVSDK_NGX_Handle *handle,
                                                                          const NVSDK_NGX_Parameter *params,
                                                                          void *progressCallback)
{
   return NVSDK_NGX_VULKAN_EvaluateFeature(commandBuffer, handle, params, progressCallback);
}

/* Super Resolution, and Frame Generation when it's turned on, are served; Streamline enables whatever is
 * reported, so the rest say NotImplemented. */
static void fillRequirement(NVSDK_NGX_FeatureRequirement *requirement, NVSDK_NGX_Feature feature)
{
   if (!requirement)
      return;
   const BOOL served = feature == NVSDK_NGX_Feature_SuperSampling ||
                       (feature == NVSDK_NGX_Feature_FrameGeneration && frameGenerationEnabled());
   requirement->FeatureSupported = served ? NVSDK_NGX_FeatureSupportResult_Supported
                                          : NVSDK_NGX_FeatureSupportResult_NotImplemented;
   requirement->MinHWArchitecture = 0;
   strcpy(requirement->MinOSVersion, "10.0.0");
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureRequirements(
   VkInstance instance, VkPhysicalDevice physicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo *discoveryInfo,
   NVSDK_NGX_FeatureRequirement *outRequirement)
{
   logLine("NVSDK_NGX_VULKAN_GetFeatureRequirements: feature %d",
           discoveryInfo ? (int)discoveryInfo->FeatureID : -1);
   fillRequirement(outRequirement,
                   discoveryInfo ? discoveryInfo->FeatureID : NVSDK_NGX_Feature_SuperSampling);
   return NVSDK_NGX_Result_Success;
}

/* The extensions real DLSS on Vulkan asks for; Crispier provides them under the NVIDIA profile. */
static const char *deviceExtensionNames[] = { VK_NVX_BINARY_IMPORT_EXTENSION_NAME,
                                              VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME };
static VkExtensionProperties deviceExtensions[2];

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(
   const NVSDK_NGX_FeatureDiscoveryInfo *discoveryInfo, uint32_t *outCount, VkExtensionProperties **outExtensions)
{
   logLine("NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements: feature %d",
           discoveryInfo ? (int)discoveryInfo->FeatureID : -1);
   if (outCount)
      *outCount = 0;
   if (outExtensions)
      *outExtensions = NULL;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(
   VkInstance instance, VkPhysicalDevice physicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo *discoveryInfo,
   uint32_t *outCount, VkExtensionProperties **outExtensions)
{
   logLine("NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements: feature %d",
           discoveryInfo ? (int)discoveryInfo->FeatureID : -1);
   /* Only those the device has: a driver without them would fail the game's vkCreateDevice.
    * Without a physical device, both. */
   VkExtensionProperties *available = NULL;
   uint32_t availableCount = 0;
   BOOL known = FALSE; /* the device's extensions are in available */
   HMODULE vulkanDll = physicalDevice ? GetModuleHandleA("vulkan-1.dll") : NULL;
   PFN_vkEnumerateDeviceExtensionProperties enumerate =
      vulkanDll ? (PFN_vkEnumerateDeviceExtensionProperties)(void *)GetProcAddress(
                     vulkanDll, "vkEnumerateDeviceExtensionProperties")
                : NULL;
   if (enumerate && enumerate(physicalDevice, NULL, &availableCount, NULL) == VK_SUCCESS) {
      available = calloc(availableCount + 1, sizeof(*available));
      known = available && enumerate(physicalDevice, NULL, &availableCount, available) >= VK_SUCCESS;
   }
   uint32_t count = 0;
   for (int i = 0; i < 2; i++) {
      BOOL present = !known;
      for (uint32_t j = 0; known && j < availableCount && !present; j++)
         present = strcmp(available[j].extensionName, deviceExtensionNames[i]) == 0;
      if (!present) {
         logLine("   the device lacks %s: not asked for", deviceExtensionNames[i]);
         continue;
      }
      snprintf(deviceExtensions[count].extensionName, VK_MAX_EXTENSION_NAME_SIZE, "%s", deviceExtensionNames[i]);
      deviceExtensions[count].specVersion = 1;
      count++;
   }
   free(available);
   if (outCount)
      *outCount = count;
   if (outExtensions)
      *outExtensions = deviceExtensions;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_RequiredExtensions(unsigned int *outInstanceCount,
                                                                             const char ***outInstanceExtensions,
                                                                             unsigned int *outDeviceCount,
                                                                             const char ***outDeviceExtensions)
{
   logLine("NVSDK_NGX_VULKAN_RequiredExtensions");
   static const char *noInstanceExtensions[1];
   if (outInstanceCount)
      *outInstanceCount = 0;
   if (outInstanceExtensions)
      *outInstanceExtensions = noInstanceExtensions;
   if (outDeviceCount)
      *outDeviceCount = 2;
   if (outDeviceExtensions)
      *outDeviceExtensions = deviceExtensionNames;
   return NVSDK_NGX_Result_Success;
}

NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_UpdateFeature(const NVSDK_NGX_Application_Identifier *appId,
                                                                 const NVSDK_NGX_Feature featureId)
{
   logLine("NVSDK_NGX_UpdateFeature: feature %d", (int)featureId);
   return NVSDK_NGX_Result_Success;
}

/* C helpers for the parameter object, exported by the core alongside the class. */
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetULL(NVSDK_NGX_Parameter *p, const char *k, unsigned long long v) { setULLSlot(p, k, v); }
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetF(NVSDK_NGX_Parameter *p, const char *k, float v) { setFloatSlot(p, k, v); }
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetD(NVSDK_NGX_Parameter *p, const char *k, double v) { setDoubleSlot(p, k, v); }
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetUI(NVSDK_NGX_Parameter *p, const char *k, unsigned int v) { setUIntSlot(p, k, v); }
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetI(NVSDK_NGX_Parameter *p, const char *k, int v) { setIntSlot(p, k, v); }
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetD3d11Resource(NVSDK_NGX_Parameter *p, const char *k, ID3D11Resource *v) { setD3D11Slot(p, k, v); }
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetD3d12Resource(NVSDK_NGX_Parameter *p, const char *k, ID3D12Resource *v) { setD3D12Slot(p, k, v); }
NGX_EXPORT void NVSDK_CONV NVSDK_NGX_Parameter_SetVoidPointer(NVSDK_NGX_Parameter *p, const char *k, void *v) { setVoidPtrSlot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetULL(NVSDK_NGX_Parameter *p, const char *k, unsigned long long *v) { return getULLSlot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetF(NVSDK_NGX_Parameter *p, const char *k, float *v) { return getFloatSlot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetD(NVSDK_NGX_Parameter *p, const char *k, double *v) { return getDoubleSlot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetUI(NVSDK_NGX_Parameter *p, const char *k, unsigned int *v) { return getUIntSlot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetI(NVSDK_NGX_Parameter *p, const char *k, int *v) { return getIntSlot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetD3d11Resource(NVSDK_NGX_Parameter *p, const char *k, ID3D11Resource **v) { return getD3D11Slot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetD3d12Resource(NVSDK_NGX_Parameter *p, const char *k, ID3D12Resource **v) { return getD3D12Slot(p, k, v); }
NGX_EXPORT NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetVoidPointer(NVSDK_NGX_Parameter *p, const char *k, void **v) { return getVoidPtrSlot(p, k, v); }

#ifdef KK_NGX_D3D12
#include "ngxD3D12.c"
#endif

/* ------------------------------------------------------------------------------------------------------------ */

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
   if (reason == DLL_PROCESS_ATTACH) {
      InitializeCriticalSection(&logLock);
      startTicks = GetTickCount64();
      openLog();
      char exePath[MAX_PATH] = "", dllPath[MAX_PATH] = "";
      GetModuleFileNameA(NULL, exePath, sizeof(exePath));
      GetModuleFileNameA(instance, dllPath, sizeof(dllPath));
      InitializeCriticalSection(&vk.lock);
      char trace[8];
      traceParams = GetEnvironmentVariableA("KK_NGX_TRACE", trace, sizeof(trace)) && trace[0] == '1';
      logLine("crispier-ngx loaded: process %lu \"%s\", module \"%s\"", GetCurrentProcessId(), exePath, dllPath);
   } else if (reason == DLL_PROCESS_DETACH) {
      logLine("crispier-ngx unloaded (%ld evaluations)", evaluateCount);
   }
   return TRUE;
}
