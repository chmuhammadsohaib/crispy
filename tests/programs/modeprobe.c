/* SPDX-License-Identifier: MIT */
/* modeprobe: what a Windows program sees of the display modes.
 *   modeprobe [--no-dxgi]  every EnumDisplaySettingsW mode (plain and EDS_RAWMODE) and DXGI's GetDisplayModeList
 *                          (R8G8B8A8 and B8G8R8A8) of each output of each adapter
 *   modeprobe --r-mode     "r_mode <index> <width>x<height>@<Hz> of <count>": the largest mode at its highest refresh
 *                          rate, as an index into DXGI's 32 bpp list (width, height, then refresh rate ascending, as
 *                          Wine's and DXVK's dxgi order it), from EnumDisplaySettingsW alone (no D3D, no GPU) */
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#include <stdio.h>

static void dump_eds(DWORD flags, const char *tag)
{
    DEVMODEW dm; DWORD i;
    for (i = 0;; i++)
    {
        memset(&dm, 0, sizeof(dm)); dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsExW(NULL, i, &dm, flags)) break;
        printf("%s %lu %lux%lu %lubpp %luHz flags=%lx fixed=%lu orient=%lu\n", tag, i, dm.dmPelsWidth, dm.dmPelsHeight,
               dm.dmBitsPerPel, dm.dmDisplayFrequency, dm.dmDisplayFlags, dm.dmDisplayFixedOutput, dm.dmDisplayOrientation);
    }
    printf("%s count %lu\n", tag, i);
}

static void dump_dxgi(void)
{
    IDXGIFactory1 *f; IDXGIAdapter1 *a; IDXGIOutput *o; UINT ai, oi, n, k, fi;
    static const DXGI_FORMAT fmts[] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM};
    HMODULE dxgi = LoadLibraryA("dxgi.dll");
    HRESULT (WINAPI *create)(REFIID, void **) = dxgi ? (void *)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
    char path[MAX_PATH] = "";
    if (dxgi) GetModuleFileNameA(dxgi, path, sizeof(path));
    printf("dxgi module %s\n", path);
    if (!create || FAILED(create(&IID_IDXGIFactory1, (void **)&f))) { printf("dxgi factory failed\n"); return; }
    for (ai = 0; SUCCEEDED(IDXGIFactory1_EnumAdapters1(f, ai, &a)); ai++)
    {
        DXGI_ADAPTER_DESC1 ad; IDXGIAdapter1_GetDesc1(a, &ad);
        printf("adapter %u %ls\n", ai, ad.Description);
        for (oi = 0; SUCCEEDED(IDXGIAdapter1_EnumOutputs(a, oi, &o)); oi++)
        {
            DXGI_OUTPUT_DESC od; IDXGIOutput_GetDesc(o, &od);
            printf("output %u %ls %ldx%ld\n", oi, od.DeviceName, od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                   od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
            for (fi = 0; fi < 2; fi++)
            {
                DXGI_MODE_DESC *m; n = 0;
                IDXGIOutput_GetDisplayModeList(o, fmts[fi], 0, &n, NULL);
                m = calloc(n ? n : 1, sizeof(*m));
                IDXGIOutput_GetDisplayModeList(o, fmts[fi], 0, &n, m);
                for (k = 0; k < n; k++)
                    printf("dxgi fmt%u %u %ux%u %u/%u scan=%u scale=%u\n", fmts[fi], k, m[k].Width, m[k].Height,
                           m[k].RefreshRate.Numerator, m[k].RefreshRate.Denominator, m[k].ScanlineOrdering, m[k].Scaling);
                printf("dxgi fmt%u count %u\n", fmts[fi], n);
                free(m);
            }
            IDXGIOutput_Release(o);
        }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
}

struct mode { DWORD w, h, f; };

static int cmp_mode(const void *pa, const void *pb)
{
    const struct mode *a = pa, *b = pb;
    if (a->w != b->w) return a->w < b->w ? -1 : 1;
    if (a->h != b->h) return a->h < b->h ? -1 : 1;
    if (a->f != b->f) return a->f < b->f ? -1 : 1;
    return 0;
}

static int r_mode(void)
{
    struct mode *m = NULL; DEVMODEW dm; DWORD i, n = 0, cap = 0, j, best = 0;
    for (i = 0;; i++)
    {
        memset(&dm, 0, sizeof(dm)); dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsExW(NULL, i, &dm, 0)) break;
        if (dm.dmBitsPerPel != 32) continue;
        for (j = 0; j < n; j++)
            if (m[j].w == dm.dmPelsWidth && m[j].h == dm.dmPelsHeight && m[j].f == dm.dmDisplayFrequency) break;
        if (j < n) continue;
        if (n == cap && !(m = realloc(m, (cap = cap ? cap * 2 : 256) * sizeof(*m)))) return 1;
        m[n].w = dm.dmPelsWidth; m[n].h = dm.dmPelsHeight; m[n].f = dm.dmDisplayFrequency; n++;
    }
    if (!n) return 1;
    qsort(m, n, sizeof(*m), cmp_mode);
    for (j = 1; j < n; j++)
    {
        ULONGLONG a = (ULONGLONG)m[j].w * m[j].h, b = (ULONGLONG)m[best].w * m[best].h;
        if (a > b || (a == b && (m[j].w > m[best].w || (m[j].w == m[best].w && m[j].f >= m[best].f)))) best = j;
    }
    printf("r_mode %lu %lux%lu@%lu of %lu\n", best, m[best].w, m[best].h, m[best].f, n);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    DEVMODEW dm = {.dmSize = sizeof(dm)};
    if (argc > 1 && !strcmp(argv[1], "--r-mode")) return r_mode();
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm))
        printf("current %lux%lu %lubpp %luHz\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel, dm.dmDisplayFrequency);
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(NULL, ENUM_REGISTRY_SETTINGS, &dm))
        printf("registry %lux%lu %lubpp %luHz\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmBitsPerPel, dm.dmDisplayFrequency);
    dump_eds(0, "eds");
    dump_eds(EDS_RAWMODE, "raw");
    if (argc < 2 || strcmp(argv[1], "--no-dxgi")) dump_dxgi();
    fflush(stdout);
    return 0;
}
