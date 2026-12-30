/* nvapi-stub: an nvapi64.dll that loads, initializes and reports the NVIDIA driver version, and offers no other NVAPI
 * functions, so games skip NVAPI features (as on AMD/Intel) instead of retrying LoadLibrary("nvapi64.dll") forever.
 * The version is a current one (581.80): RDR2 reads it through NVAPI and warns "Please update your driver. Game
 * requires version 511.79 or newer" at every launch without it; GTA V Enhanced fails its minimum hardware check below
 * 580.82.
 * NVAPI_STUB_DRIVER_VERSION=<major><2-digit minor> (e.g. 58197) reports another one. Games call NVAPI through
 * nvapi.lib's wrappers, which return NVAPI_NO_IMPLEMENTATION for a function this returns NULL for: Reflex and other
 * NVAPI features are skipped; DLSS goes through NGX (crispier-ngx), not NVAPI. Set NVAPI_STUB_LOG=1 to log the queried
 * IDs to C:\nvapi-stub.log.
 *
 * Streamline (DLSS in DOOM: The Dark Ages, GTA V) takes a successful NvAPI_Initialize as a complete NVAPI and calls
 * functions this doesn't have (NvAPI_Vulkan_InitLowLatencyDevice for Reflex: Dark Ages crashed turning DLSS on), so in
 * a process that loaded Streamline (sl.interposer.dll) the stub is unavailable, as before: Streamline skips NVAPI.
 *
 * NVAPI_STUB_GPU=1 (opt-in while it's new) offers what Streamline needs for DLSS and DLSS-G instead, in every process:
 * one NVIDIA GeForce RTX 4070 (Ada) GPU whose adapter LUID is the DXGI adapter's, driver info, Reflex that does
 * nothing (D3D and Vulkan; Vulkan's NvAPI_Vulkan_Sleep signals the low-latency semaphore at once, since the game waits
 * on it before each frame) and errors, not missing functions, for driver settings and displays. Written from NVIDIA's
 * public NVAPI documentation; the function IDs are NVAPI's interface numbers. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <dxgi.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int NvAPI_Status;
#define NVAPI_OK 0
#define NVAPI_ERROR (-1)
#define NVAPI_NO_IMPLEMENTATION (-3)
#define NVAPI_INVALID_ARGUMENT (-5)
#define NVAPI_NVIDIA_DEVICE_NOT_FOUND (-6)
#define NVAPI_END_ENUMERATION (-7)
#define NVAPI_INVALID_HANDLE (-8)
#define NVAPI_INCOMPATIBLE_STRUCT_VERSION (-9)
#define NVAPI_SETTING_NOT_FOUND (-160)
#define NVAPI_EXECUTABLE_NOT_FOUND (-166)

typedef char NvAPI_ShortString[64];

typedef struct {
    unsigned int version;
    unsigned int drvVersion;
    unsigned int bldChangeListNum;
    NvAPI_ShortString szBuildBranchString;
    NvAPI_ShortString szAdapterString;
} NV_DISPLAY_DRIVER_VERSION;
#define NV_DISPLAY_DRIVER_VERSION_VER (sizeof(NV_DISPLAY_DRIVER_VERSION) | (1 << 16))

/* 581.80 unless NVAPI_STUB_DRIVER_VERSION says otherwise */
static unsigned int driver_version(void)
{
    char value[16];
    DWORD len = GetEnvironmentVariableA("NVAPI_STUB_DRIVER_VERSION", value, sizeof(value));
    if (len && len < sizeof(value))
    {
        unsigned long v = strtoul(value, NULL, 10);
        if (v >= 10000 && v <= 99999) return (unsigned int)v;
    }
    return 58180;
}

static void branch_string(NvAPI_ShortString branch)
{
    unsigned int v = driver_version();
    snprintf(branch, sizeof(NvAPI_ShortString), "r%u_%02u", v / 100, v % 100);
}

static NvAPI_Status __cdecl Initialize(void) { return NVAPI_OK; }
static NvAPI_Status __cdecl Unload(void) { return NVAPI_OK; }

static NvAPI_Status __cdecl GetErrorMessage(NvAPI_Status status, NvAPI_ShortString message)
{
    if (!message) return NVAPI_INVALID_ARGUMENT;
    snprintf(message, sizeof(NvAPI_ShortString), status == NVAPI_OK ? "NVAPI_OK" : "NVAPI_ERROR %d", status);
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GetInterfaceVersionString(NvAPI_ShortString version)
{
    if (!version) return NVAPI_INVALID_ARGUMENT;
    snprintf(version, sizeof(NvAPI_ShortString), "NVidia Complete Version 1.10");
    return NVAPI_OK;
}

static NvAPI_Status __cdecl SYS_GetDriverAndBranchVersion(unsigned int *version, NvAPI_ShortString branch)
{
    if (!version || !branch) return NVAPI_INVALID_ARGUMENT;
    *version = driver_version();
    branch_string(branch);
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GetDisplayDriverVersion(void *display, NV_DISPLAY_DRIVER_VERSION *info)
{
    (void)display;
    if (!info) return NVAPI_INVALID_ARGUMENT;
    if (info->version != NV_DISPLAY_DRIVER_VERSION_VER) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    info->drvVersion = driver_version();
    info->bldChangeListNum = 0;
    branch_string(info->szBuildBranchString);
    snprintf(info->szAdapterString, sizeof(info->szAdapterString), "NVIDIA GeForce RTX 4070");
    return NVAPI_OK;
}


/* NVAPI_STUB_GPU=1: see the top */
static BOOL gpu_mode(void)
{
    static int on = -1;
    if (on < 0)
    {
        char value[8];
        on = GetEnvironmentVariableA("NVAPI_STUB_GPU", value, sizeof(value)) && value[0] == '1';
    }
    return on;
}

/* The one GPU's handles: any non-NULL values the caller hands back */
#define PHYSICAL_GPU ((void *)(uintptr_t)0x4b4b0001)
#define LOGICAL_GPU ((void *)(uintptr_t)0x4b4b0002)
#define NVAPI_MAX_PHYSICAL_GPUS 64
#define NVAPI_MAX_LOGICAL_GPUS 64

/* The DXGI adapter's LUID (Wine's adapter for the Vulkan device): Streamline matches the NVAPI GPU to the game's
 * device by it */
static BOOL adapter_luid(LUID *luid)
{
    static LONG state; /* 0 unknown, 1 none, 2 known */
    static LUID cached;
    if (!state)
    {
        LONG found = 1;
        HMODULE dxgi = LoadLibraryA("dxgi.dll");
        HRESULT (WINAPI *create)(REFIID, void **) =
            dxgi ? (HRESULT (WINAPI *)(REFIID, void **))(void *)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
        IDXGIFactory1 *factory = NULL;
        if (create && SUCCEEDED(create(&IID_IDXGIFactory1, (void **)&factory)))
        {
            IDXGIAdapter1 *adapter = NULL;
            if (SUCCEEDED(IDXGIFactory1_EnumAdapters1(factory, 0, &adapter)))
            {
                DXGI_ADAPTER_DESC1 desc;
                if (SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, &desc)))
                {
                    cached = desc.AdapterLuid;
                    found = 2;
                }
                IDXGIAdapter1_Release(adapter);
            }
            IDXGIFactory1_Release(factory);
        }
        InterlockedExchange(&state, found);
    }
    if (state == 2 && luid) *luid = cached;
    return state == 2;
}

static NvAPI_Status __cdecl EnumPhysicalGPUs(void *handles[NVAPI_MAX_PHYSICAL_GPUS], unsigned int *count)
{
    if (!handles || !count) return NVAPI_INVALID_ARGUMENT;
    handles[0] = PHYSICAL_GPU;
    *count = 1;
    return NVAPI_OK;
}

static NvAPI_Status __cdecl EnumLogicalGPUs(void *handles[NVAPI_MAX_LOGICAL_GPUS], unsigned int *count)
{
    if (!handles || !count) return NVAPI_INVALID_ARGUMENT;
    handles[0] = LOGICAL_GPU;
    *count = 1;
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GetLogicalGPUFromPhysicalGPU(void *physical, void **logical)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!logical) return NVAPI_INVALID_ARGUMENT;
    *logical = LOGICAL_GPU;
    return NVAPI_OK;
}

typedef struct {
    unsigned int version;
    void *pOSAdapterId; /* the caller's LUID to fill */
    unsigned int physicalGpuCount;
    void *physicalGpuHandles[NVAPI_MAX_PHYSICAL_GPUS];
    unsigned int reserved[8];
} NV_LOGICAL_GPU_DATA;

static NvAPI_Status __cdecl GPU_GetLogicalGpuInfo(void *logical, NV_LOGICAL_GPU_DATA *data)
{
    if (logical != LOGICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!data) return NVAPI_INVALID_ARGUMENT;
    if (data->version != (sizeof(*data) | (1u << 16))) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    if (data->pOSAdapterId && !adapter_luid(data->pOSAdapterId)) return NVAPI_ERROR;
    data->physicalGpuCount = 1;
    data->physicalGpuHandles[0] = PHYSICAL_GPU;
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GPU_GetAdapterIdFromPhysicalGpu(void *physical, void *luid)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!luid) return NVAPI_INVALID_ARGUMENT;
    return adapter_luid(luid) ? NVAPI_OK : NVAPI_ERROR;
}

/* Versions 1 and 2 have the same layout */
typedef struct {
    unsigned int version;
    unsigned int architecture;   /* NV_GPU_ARCHITECTURE_AD100 */
    unsigned int implementation; /* AD104 */
    unsigned int revision;
} NV_GPU_ARCH_INFO;

static NvAPI_Status __cdecl GPU_GetArchInfo(void *physical, NV_GPU_ARCH_INFO *info)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!info) return NVAPI_INVALID_ARGUMENT;
    if (info->version != (sizeof(*info) | (1u << 16)) && info->version != (sizeof(*info) | (2u << 16)))
        return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    info->architecture = 0x00000190;
    info->implementation = 0x00000004;
    info->revision = 0x000000a1;
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GPU_GetFullName(void *physical, NvAPI_ShortString name)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!name) return NVAPI_INVALID_ARGUMENT;
    snprintf(name, sizeof(NvAPI_ShortString), "NVIDIA GeForce RTX 4070");
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GPU_GetPCIIdentifiers(void *physical, unsigned int *device, unsigned int *subsystem,
                                                  unsigned int *revision, unsigned int *ext_device)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!device || !subsystem || !revision || !ext_device) return NVAPI_INVALID_ARGUMENT;
    *device = 0x278610de; /* device << 16 | vendor */
    *subsystem = 0;
    *revision = 0xa1;
    *ext_device = 0x2786;
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GPU_GetGPUType(void *physical, unsigned int *type)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!type) return NVAPI_INVALID_ARGUMENT;
    *type = 2; /* discrete */
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GPU_GetBusType(void *physical, unsigned int *type)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!type) return NVAPI_INVALID_ARGUMENT;
    *type = 3; /* PCI Express */
    return NVAPI_OK;
}

static NvAPI_Status __cdecl GPU_GetSystemType(void *physical, unsigned int *type)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!type) return NVAPI_INVALID_ARGUMENT;
    *type = 2; /* desktop */
    return NVAPI_OK;
}

/* Versions 1-3 grow by fields at the end; sizes in KB */
static NvAPI_Status __cdecl GPU_GetMemoryInfo(void *physical, unsigned int *info)
{
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!info) return NVAPI_INVALID_ARGUMENT;
    const unsigned int size = info[0] & 0xffff, version = info[0] >> 16;
    if (version < 1 || version > 3 || size != 4 * (version == 1 ? 5 : version == 2 ? 6 : 8))
        return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    const unsigned int kb = 12u * 1024 * 1024;
    info[1] = kb;        /* dedicated */
    info[2] = kb;        /* available dedicated */
    info[3] = 0;         /* system video */
    info[4] = 8u * 1024 * 1024; /* shared system */
    if (version >= 2) info[5] = kb; /* currently available dedicated */
    if (version >= 3) info[6] = info[7] = 0;
    return NVAPI_OK;
}

typedef struct {
    unsigned int version;
    unsigned int driverVersion;
    NvAPI_ShortString szBuildBranch;
    unsigned int flags; /* bIsDCHDriver and the package bits */
    NvAPI_ShortString szBuildBaseBranch; /* version 2 */
    unsigned int reservedEx;
} NV_DISPLAY_DRIVER_INFO;
#define DRIVER_INFO_V1_SIZE (offsetof(NV_DISPLAY_DRIVER_INFO, szBuildBaseBranch))

static NvAPI_Status __cdecl SYS_GetDisplayDriverInfo(NV_DISPLAY_DRIVER_INFO *info)
{
    if (!info) return NVAPI_INVALID_ARGUMENT;
    const BOOL v1 = info->version == (DRIVER_INFO_V1_SIZE | (1u << 16));
    const BOOL v2 = info->version == (sizeof(*info) | (2u << 16));
    if (!v1 && !v2) return NVAPI_INCOMPATIBLE_STRUCT_VERSION;
    info->driverVersion = driver_version();
    branch_string(info->szBuildBranch);
    info->flags = 1; /* DCH */
    if (v2)
    {
        branch_string(info->szBuildBaseBranch);
        info->reservedEx = 0;
    }
    return NVAPI_OK;
}

/* Displays and driver settings: none, as errors (Streamline calls these without checking for NULL) */
static NvAPI_Status __cdecl EnumNvidiaDisplayHandle(unsigned int index, void **handle)
{
    (void)index; (void)handle;
    return NVAPI_END_ENUMERATION;
}
static NvAPI_Status __cdecl DISP_GetGDIPrimaryDisplayId(unsigned int *id) { (void)id; return NVAPI_NVIDIA_DEVICE_NOT_FOUND; }
static NvAPI_Status __cdecl DISP_GetDisplayIdByDisplayName(const char *name, unsigned int *id)
{
    (void)name; (void)id;
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;
}
static NvAPI_Status __cdecl GPU_GetConnectedDisplayIds(void *physical, void *ids, unsigned int *count, unsigned int flags)
{
    (void)ids; (void)flags;
    if (physical != PHYSICAL_GPU) return NVAPI_INVALID_HANDLE;
    if (!count) return NVAPI_INVALID_ARGUMENT;
    *count = 0;
    return NVAPI_OK;
}
static NvAPI_Status __cdecl SYS_GetGpuAndOutputIdFromDisplayId(unsigned int id, void **gpu, unsigned int *output)
{
    (void)id; (void)gpu; (void)output;
    return NVAPI_NVIDIA_DEVICE_NOT_FOUND;
}
/* Driver settings (DRS): a session with a base profile and no settings in it. Streamline's sl.common needs the session
 * and base profile (DLSS-G won't start without its DRS context), then only reads settings, which aren't found. */
static char drs_session, drs_base_profile;
static NvAPI_Status __cdecl DRS_CreateSession(void **session)
{
    if (!session) return NVAPI_INVALID_ARGUMENT;
    *session = &drs_session;
    return NVAPI_OK;
}
static NvAPI_Status __cdecl DRS_DestroySession(void *session) { (void)session; return NVAPI_OK; }
static NvAPI_Status __cdecl DRS_LoadSettings(void *session) { return session == &drs_session ? NVAPI_OK : NVAPI_INVALID_HANDLE; }
static NvAPI_Status __cdecl DRS_GetBaseProfile(void *session, void **profile)
{
    if (session != &drs_session) return NVAPI_INVALID_HANDLE;
    if (!profile) return NVAPI_INVALID_ARGUMENT;
    *profile = &drs_base_profile;
    return NVAPI_OK;
}
static NvAPI_Status __cdecl DRS_FindApplicationByName(void *session, const unsigned short *name, void **profile, void *application)
{
    (void)session; (void)name; (void)profile; (void)application;
    return NVAPI_EXECUTABLE_NOT_FOUND;
}
static NvAPI_Status __cdecl DRS_GetSetting(void *session, void *profile, unsigned int id, void *setting)
{
    (void)session; (void)profile; (void)id; (void)setting;
    return NVAPI_SETTING_NOT_FOUND;
}
static NvAPI_Status __cdecl D3D_GetObjectHandleForResource(void *device, void *resource, void **handle)
{
    (void)device; (void)resource; (void)handle;
    return NVAPI_NO_IMPLEMENTATION;
}
static NvAPI_Status __cdecl IsNvShaderExtnOpCodeSupported(void *device, unsigned int opcode, BOOL *supported)
{
    (void)device; (void)opcode;
    if (!supported) return NVAPI_INVALID_ARGUMENT;
    *supported = FALSE;
    return NVAPI_OK;
}

/* Reflex: accepted and ignored. The sleep status reports the mode last set (NV_SET_SLEEP_MODE_PARAMS:
 * version, bLowLatencyMode, ...). */
static volatile LONG low_latency_mode;

typedef struct {
    unsigned int version;
    unsigned char bLowLatencyMode;
    unsigned char bLowLatencyBoost;
    unsigned int minimumIntervalUs;
    unsigned char rsvd[32];
} NV_SET_SLEEP_MODE_PARAMS;

typedef struct {
    unsigned int version;
    unsigned char bLowLatencyMode;
    unsigned char rsvd[128];
} NV_GET_SLEEP_STATUS_PARAMS;

static NvAPI_Status set_sleep_mode(const NV_SET_SLEEP_MODE_PARAMS *params)
{
    if (!params) return NVAPI_INVALID_ARGUMENT;
    InterlockedExchange(&low_latency_mode, params->bLowLatencyMode);
    return NVAPI_OK;
}

static NvAPI_Status get_sleep_status(NV_GET_SLEEP_STATUS_PARAMS *params)
{
    if (!params) return NVAPI_INVALID_ARGUMENT;
    params->bLowLatencyMode = (unsigned char)low_latency_mode;
    return NVAPI_OK;
}

/* NV_LATENCY_RESULT_PARAMS: a version, then frame reports; none, all zero */
static NvAPI_Status get_latency(unsigned int *params)
{
    if (!params) return NVAPI_INVALID_ARGUMENT;
    const unsigned int size = params[0] & 0xffff;
    if (size > sizeof(unsigned int)) memset(params + 1, 0, size - sizeof(unsigned int));
    return NVAPI_OK;
}

static NvAPI_Status __cdecl D3D_SetSleepMode(void *device, const NV_SET_SLEEP_MODE_PARAMS *params)
{
    (void)device;
    return set_sleep_mode(params);
}
static NvAPI_Status __cdecl D3D_Sleep(void *device) { (void)device; return NVAPI_OK; }
static NvAPI_Status __cdecl D3D_SetLatencyMarker(void *device, const void *params) { (void)device; (void)params; return NVAPI_OK; }
static NvAPI_Status __cdecl D3D_GetSleepStatus(void *device, NV_GET_SLEEP_STATUS_PARAMS *params)
{
    (void)device;
    return get_sleep_status(params);
}
static NvAPI_Status __cdecl D3D_GetLatency(void *device, unsigned int *params) { (void)device; return get_latency(params); }
static NvAPI_Status __cdecl D3D12_SetAsyncFrameMarker(void *queue, const void *params) { (void)queue; (void)params; return NVAPI_OK; }
static NvAPI_Status __cdecl D3D12_NotifyOutOfBandCommandQueue(void *queue, unsigned int type)
{
    (void)queue; (void)type;
    return NVAPI_OK;
}

/* Vulkan Reflex: InitLowLatencyDevice hands out a timeline semaphore the driver signals to the value given to
 * NvAPI_Vulkan_Sleep when the game may start its next frame; the game waits on it, so it's signalled at once */
typedef struct { int sType; const void *pNext; unsigned int flags; } VkSemaphoreCreateInfo_;
typedef struct { int sType; const void *pNext; int semaphoreType; uint64_t initialValue; } VkSemaphoreTypeCreateInfo_;
typedef struct { int sType; const void *pNext; uint64_t semaphore; uint64_t value; } VkSemaphoreSignalInfo_;
#define VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO_ 9
#define VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_ 1000207002
#define VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO_ 1000207005
#define VK_SEMAPHORE_TYPE_TIMELINE_ 1

static int (WINAPI *vk_create_semaphore)(void *, const VkSemaphoreCreateInfo_ *, const void *, uint64_t *);
static void (WINAPI *vk_destroy_semaphore)(void *, uint64_t, const void *);
static int (WINAPI *vk_signal_semaphore)(void *, const VkSemaphoreSignalInfo_ *);

/* One low-latency device at a time, as games have */
static void *low_latency_device;
static uint64_t low_latency_semaphore;

static BOOL load_vulkan(void)
{
    if (vk_signal_semaphore) return TRUE;
    HMODULE vulkan = LoadLibraryA("vulkan-1.dll");
    if (!vulkan) return FALSE;
    vk_create_semaphore = (void *)GetProcAddress(vulkan, "vkCreateSemaphore");
    vk_destroy_semaphore = (void *)GetProcAddress(vulkan, "vkDestroySemaphore");
    vk_signal_semaphore = (void *)GetProcAddress(vulkan, "vkSignalSemaphore");
    return vk_create_semaphore && vk_destroy_semaphore && vk_signal_semaphore;
}

static NvAPI_Status __cdecl Vulkan_InitLowLatencyDevice(void *device, uint64_t *semaphore)
{
    if (!device || !semaphore) return NVAPI_INVALID_ARGUMENT;
    if (!load_vulkan()) return NVAPI_ERROR;
    const VkSemaphoreTypeCreateInfo_ type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_, NULL, VK_SEMAPHORE_TYPE_TIMELINE_, 0};
    const VkSemaphoreCreateInfo_ info = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO_, &type, 0};
    uint64_t created = 0;
    if (vk_create_semaphore(device, &info, NULL, &created) != 0) return NVAPI_ERROR;
    low_latency_device = device;
    low_latency_semaphore = created;
    *semaphore = created;
    return NVAPI_OK;
}

static NvAPI_Status __cdecl Vulkan_DestroyLowLatencyDevice(void *device)
{
    if (device && device == low_latency_device && low_latency_semaphore)
    {
        vk_destroy_semaphore(device, low_latency_semaphore, NULL);
        low_latency_semaphore = 0;
        low_latency_device = NULL;
    }
    return NVAPI_OK;
}

static NvAPI_Status __cdecl Vulkan_Sleep(void *device, uint64_t value)
{
    if (!device || device != low_latency_device || !low_latency_semaphore) return NVAPI_INVALID_ARGUMENT;
    const VkSemaphoreSignalInfo_ signal = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO_, NULL, low_latency_semaphore, value};
    if (GetEnvironmentVariableA("NVAPI_STUB_LOG", NULL, 0))
    {
        /* With Crispier's KK_WAIT_LOG host-signal lines, the semaphore's timeline is the one signaled to this value
         * at this time */
        static LARGE_INTEGER frequency;
        LARGE_INTEGER now;
        if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&now);
        FILE *f = fopen("C:\\nvapi-stub.log", "a");
        if (f)
        {
            fprintf(f, "Vulkan_Sleep %llu at %.4f s (thread %lu)\n", (unsigned long long)value,
                    (double)now.QuadPart / (double)frequency.QuadPart, GetCurrentThreadId());
            fclose(f);
        }
    }
    return vk_signal_semaphore(device, &signal) == 0 ? NVAPI_OK : NVAPI_ERROR;
}

static NvAPI_Status __cdecl Vulkan_SetSleepMode(void *device, const NV_SET_SLEEP_MODE_PARAMS *params)
{
    (void)device;
    return set_sleep_mode(params);
}
static NvAPI_Status __cdecl Vulkan_SetLatencyMarker(void *device, const void *params) { (void)device; (void)params; return NVAPI_OK; }
static NvAPI_Status __cdecl Vulkan_GetSleepStatus(void *device, NV_GET_SLEEP_STATUS_PARAMS *params)
{
    (void)device;
    return get_sleep_status(params);
}
static NvAPI_Status __cdecl Vulkan_GetLatency(void *device, unsigned int *params) { (void)device; return get_latency(params); }
static NvAPI_Status __cdecl Vulkan_NotifyOutOfBandVkQueue(void *device, void *queue, unsigned int type)
{
    (void)device; (void)queue; (void)type;
    return NVAPI_OK;
}

/* The NVAPI_STUB_GPU functions by interface number */
static void *gpu_function(unsigned int id)
{
    switch (id)
    {
    case 0xe5ac921f: return (void *)EnumPhysicalGPUs;
    case 0x48b3ea59: return (void *)EnumLogicalGPUs;
    case 0xadd604d1: return (void *)GetLogicalGPUFromPhysicalGPU;
    case 0x842b066e: return (void *)GPU_GetLogicalGpuInfo;
    case 0x0ff07fde: return (void *)GPU_GetAdapterIdFromPhysicalGpu;
    case 0xd8265d24: return (void *)GPU_GetArchInfo;
    case 0xceee8e9f: return (void *)GPU_GetFullName;
    case 0x2ddfb66e: return (void *)GPU_GetPCIIdentifiers;
    case 0xc33baeb1: return (void *)GPU_GetGPUType;
    case 0x1bb18724: return (void *)GPU_GetBusType;
    case 0xbaaabfcc: return (void *)GPU_GetSystemType;
    case 0x07f9b368: return (void *)GPU_GetMemoryInfo;
    case 0xc0599498: return (void *)GPU_GetMemoryInfo; /* the Ex version shares the layout's first fields */
    case 0x721faceb: return (void *)SYS_GetDisplayDriverInfo;
    case 0x9abdd40d: return (void *)EnumNvidiaDisplayHandle;
    case 0x1e9d8a31: return (void *)DISP_GetGDIPrimaryDisplayId;
    case 0xae457190: return (void *)DISP_GetDisplayIdByDisplayName;
    case 0x0078dba2: return (void *)GPU_GetConnectedDisplayIds;
    case 0x112ba1a5: return (void *)SYS_GetGpuAndOutputIdFromDisplayId;
    case 0x0694d52e: return (void *)DRS_CreateSession;
    case 0xdad9cff8: return (void *)DRS_DestroySession;
    case 0x375dbd6b: return (void *)DRS_LoadSettings;
    case 0xda8466a0: return (void *)DRS_GetBaseProfile;
    case 0xeee566b2: return (void *)DRS_FindApplicationByName;
    case 0x73bf8338: return (void *)DRS_GetSetting;
    case 0xfceac864: return (void *)D3D_GetObjectHandleForResource;
    case 0x3dfacec8: case 0x5f68da40: return (void *)IsNvShaderExtnOpCodeSupported;
    case 0xac1ca9e0: return (void *)D3D_SetSleepMode;
    case 0x852cd1d2: return (void *)D3D_Sleep;
    case 0xd9984c05: return (void *)D3D_SetLatencyMarker;
    case 0xaef96ca1: return (void *)D3D_GetSleepStatus;
    case 0x1a587f9c: return (void *)D3D_GetLatency;
    case 0x13c98f73: return (void *)D3D12_SetAsyncFrameMarker;
    case 0x03d6e8cb: return (void *)D3D12_NotifyOutOfBandCommandQueue;
    case 0x5c1696b6: return (void *)Vulkan_InitLowLatencyDevice;
    case 0x11a5932b: return (void *)Vulkan_DestroyLowLatencyDevice;
    case 0x2acfd162: return (void *)Vulkan_SetSleepMode;
    case 0x36732b1e: return (void *)Vulkan_Sleep;
    case 0xa17d13d6: return (void *)Vulkan_SetLatencyMarker;
    case 0xadf966af: return (void *)Vulkan_GetSleepStatus;
    case 0x3233d44a: return (void *)Vulkan_GetLatency;
    case 0x5d6d3840: return (void *)Vulkan_NotifyOutOfBandVkQueue;
    }
    return NULL;
}

/* Streamline loaded in this process (see the top) */
static BOOL streamline(void)
{
    return GetModuleHandleA("sl.interposer.dll") != NULL || GetModuleHandleA("sl.common.dll") != NULL;
}

__declspec(dllexport) void *__cdecl nvapi_QueryInterface(unsigned int id)
{
    static int log = -1;
    void *fn = NULL;

    switch (id)
    {
    case 0x0150e828: if (gpu_mode() || !streamline()) fn = (void *)Initialize; break;
    case 0xd22bdd7e: fn = (void *)Unload; break;
    case 0x6c2d048c: fn = (void *)GetErrorMessage; break;
    case 0x01053fa5: fn = (void *)GetInterfaceVersionString; break;
    case 0x2926aaad: fn = (void *)SYS_GetDriverAndBranchVersion; break;
    case 0xf951a4d1: fn = (void *)GetDisplayDriverVersion; break;
    default: if (gpu_mode()) fn = gpu_function(id); break;
    }

    if (log < 0) log = GetEnvironmentVariableA("NVAPI_STUB_LOG", NULL, 0) != 0;
    if (log)
    {
        /* C:\nvapi-stub.log: stderr from a Windows DLL doesn't reliably reach the terminal */
        FILE *f = fopen("C:\\nvapi-stub.log", "a");
        if (f) { fprintf(f, "QueryInterface 0x%08x -> %s\n", id, fn ? "implemented" : "NULL"); fclose(f); }
    }
    return fn;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
