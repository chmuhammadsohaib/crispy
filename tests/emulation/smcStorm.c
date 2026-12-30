// SPDX-License-Identifier: MIT
// smcStorm: x86-64 Windows test for self-modifying-code tracking under an x86 emulator.
// Threads keep writing data into a page that also holds code they execute (code and data on one
// page), with plain stores and through the C runtime's memcpy (native code under ARM64EC), and a patcher really
// changes that code now and then. Every result is checked: a call that runs an older version of the code than the
// one already published is counted as stale. Also covers same-thread patch-then-call and a block that patches an
// instruction later in the same block (inline SMC).
//   smcStorm [seconds-per-scenario=2] [threads=3]
// Exit code 0 only when no stale or wrong result was seen.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef int (*fn_t)(void);
static uint8_t *region;              // 64 KiB RWX
static volatile LONG stop, go;
static volatile LONG published;      // last value written into the shared function
static volatile LONG64 stale, wrong, calls, writes, patches;
static int seconds = 2, nthreads = 3;
static int scenario;                 // see names[]
static int noFlush;                  // SMC_NOFLUSH=1: the patcher never calls FlushInstructionCache
static const char *names[] = {
    "data-only same page (stores)", "data-only same page (memcpy)", "data on next 4K page (same 16K host page)",
    "data + cross-thread code patches", "data + self patch per thread", "inline SMC (block patches itself)",
};

static double now(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / f.QuadPart;
}

// mov eax, imm32 ; ret  at p+3 so the immediate is 4-byte aligned at p+4
static void emitConst(uint8_t *p, uint32_t v)
{
    p[0] = 0x90; p[1] = 0x90; p[2] = 0x90; p[3] = 0xB8; memcpy(p + 4, &v, 4); p[8] = 0xC3;
}
static fn_t constFn(uint8_t *p) { return (fn_t)(p + 3); }
static void patchConst(uint8_t *p, uint32_t v) { *(volatile uint32_t *)(p + 4) = v; }

// Inline SMC: mov byte [rip+1], imm8 ; mov eax, imm32 ; ret. The first instruction writes imm8 into the low byte
// of the following mov's immediate, so the call must return the imm8 that the first instruction carries.
static void emitInline(uint8_t *p)
{
    static const uint8_t code[] = {0xC6, 0x05, 0x01, 0x00, 0x00, 0x00, 0x00, 0xB8, 0x00, 0x00, 0x00, 0x00, 0xC3};
    memcpy(p, code, sizeof(code));
}

#define SHARED_FN 0x000          // shared function, patched by the patcher thread
#define SELF_FN   0x100          // per-thread functions, 0x40 apart
#define INLINE_FN 0x400          // per-thread inline-SMC functions, 0x40 apart
#define DATA      0x800          // per-thread data slots, 0x80 apart
#define NEXTPAGE  0x1000

static DWORD WINAPI worker(void *arg)
{
    int t = (int)(intptr_t)arg;
    uint8_t *data = region + (scenario == 2 ? NEXTPAGE : 0) + DATA + 0x80 * t;
    uint8_t src[64];
    uint8_t *self = region + SELF_FN + 0x40 * t, *inl = region + INLINE_FN + 0x40 * t;
    LONG64 n = 0, w = 0, st = 0, wr = 0;
    uint32_t selfVal = 0x1000 * (t + 1);
    while (!go) YieldProcessor();
    while (!stop) {
        LONG p = published;
        MemoryBarrier();
        int r = constFn(region + SHARED_FN)();
        if (r < p) st++;
        switch (scenario) {
        case 1:
            memset(src, (int)n, sizeof(src));
            memcpy(data, src, sizeof(src));
            w++;
            break;
        case 4:
            if ((n & 63) == 0) {
                patchConst(self, ++selfVal);
                if (constFn(self)() != (int)selfVal) wr++;
            }
            for (int i = 0; i < 8; i++) ((volatile uint64_t *)data)[i] = n + i;
            w++;
            break;
        case 5: {
            uint8_t v = (uint8_t)(n * 7 + t);
            inl[6] = v;                    // the imm8 of the patching instruction
            int r2 = ((fn_t)inl)();
            if ((r2 & 0xFF) != v) wr++;
            w++;
            break;
        }
        default:
            for (int i = 0; i < 8; i++) ((volatile uint64_t *)data)[i] = n + i;
            w++;
        }
        n++;
    }
    InterlockedAdd64(&calls, n); InterlockedAdd64(&writes, w);
    InterlockedAdd64(&stale, st); InterlockedAdd64(&wrong, wr);
    return 0;
}

static DWORD WINAPI patcher(void *arg)
{
    (void)arg;
    LONG v = published;
    while (!go) YieldProcessor();
    while (!stop) {
        Sleep(1);
        v++;
        patchConst(region + SHARED_FN, (uint32_t)v);
        if ((v & 1) && !noFlush) FlushInstructionCache(GetCurrentProcess(), region + SHARED_FN, 16);
        MemoryBarrier();
        published = v;
        InterlockedIncrement64(&patches);
    }
    return 0;
}

static int runScenario(int s)
{
    HANDLE th[17];
    scenario = s; stop = 0; go = 0; stale = wrong = calls = writes = patches = 0;
    published = 100;
    memset(region, 0xCC, 0x2000);
    emitConst(region + SHARED_FN, 100);
    for (int t = 0; t < nthreads; t++) { emitConst(region + SELF_FN + 0x40 * t, 0x1000 * (t + 1)); emitInline(region + INLINE_FN + 0x40 * t); }
    FlushInstructionCache(GetCurrentProcess(), region, 0x2000);
    for (int t = 0; t < nthreads; t++) th[t] = CreateThread(NULL, 0, worker, (void *)(intptr_t)t, 0, NULL);
    int np = nthreads;
    if (s == 3) th[np++] = CreateThread(NULL, 0, patcher, NULL, 0, NULL);
    double t0 = now();
    go = 1;
    Sleep(seconds * 1000);
    stop = 1;
    WaitForMultipleObjects(np, th, TRUE, INFINITE);
    double dt = now() - t0;
    for (int t = 0; t < np; t++) CloseHandle(th[t]);
    int ok = stale == 0 && wrong == 0;
    printf("%-44s threads %d  %8.0f iter/s  %9lld iters  %6lld patches  stale %lld  wrong %lld  %s\n",
           names[s], nthreads, calls / dt, calls, s == 3 ? patches : (s == 4 ? calls / 64 : (s == 5 ? calls : 0)),
           stale, wrong, ok ? "OK" : "FAIL");
    fflush(stdout);
    return ok;
}

int main(int argc, char **argv)
{
    if (argc > 1) seconds = atoi(argv[1]);
    if (argc > 2) nthreads = atoi(argv[2]);
    if (nthreads < 1) nthreads = 1;
    if (nthreads > 8) nthreads = 8;
    const char *only = getenv("SMC_ONLY");
    noFlush = getenv("SMC_NOFLUSH") != NULL;
    region = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!region) { printf("VirtualAlloc failed %lu\n", GetLastError()); return 2; }
    int ok = 1;
    for (int s = 0; s < 6; s++) {
        if (only && !strchr(only, '0' + s)) continue;
        ok &= runScenario(s);
    }
    printf("smcStorm: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
