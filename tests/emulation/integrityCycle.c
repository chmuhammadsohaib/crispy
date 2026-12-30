// SPDX-License-Identifier: MIT
// integrityCycle: x86-64 Windows test of a periodic integrity cycle over executable pages (a program re-protecting its
// code RX -> RWX -> RX and rewriting a few bytes about once a second while other threads keep running that code).
//   integrityCycle [seconds=8] [workers=4] [mode=0] [cycles/s=1]
// mode 0: RX -> RWX -> RX; mode 1: RX -> RW -> RX (execute removed in between). Each cycle does 40 re-protections and
// rewrites 0-8 functions (alternately restoring old bytes and writing new ones). Workers call all functions in a loop and
// check that results are never older than what the checker published (stale code = 0). Prints the worst worker
// iteration time per cycle; an emulator should keep translations through execute-preserving changes and only retranslate
// the functions whose bytes really changed.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#define PAGES 4
#define FUNCS (PAGES * 4096 / 64)
static uint8_t *region;
static volatile LONG expected[FUNCS];
static volatile LONG stop;
static volatile LONG64 iters, stale;
static volatile LONG64 worstTicks;   // worst iteration in the current cycle (QPC ticks)
static LARGE_INTEGER freq;
typedef int (*fn_t)(void);

static void writeFunc(int i, int value)
{
    uint8_t *p = region + i * 64;
    // mov eax, imm32; padding; ret - plus some filler work so blocks aren't trivial
    p[0] = 0xB8; *(int32_t *)(p + 1) = value;
    p[5] = 0x01; p[6] = 0xC0;            // add eax, eax
    p[7] = 0xD1; p[8] = 0xF8;            // sar eax, 1
    p[9] = 0xC3;
}

static DWORD WINAPI worker(void *arg)
{
    LONG64 n = 0, bad = 0;
    while (!stop) {
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        for (int i = 0; i < FUNCS; i++) {
            LONG e = expected[i];
            MemoryBarrier();
            int r = ((fn_t)(region + i * 64))();
            if (r < e) bad++;
        }
        QueryPerformanceCounter(&b);
        LONG64 d = b.QuadPart - a.QuadPart, w;
        while (d > (w = worstTicks) && InterlockedCompareExchange64(&worstTicks, d, w) != w) {}
        n++;
    }
    InterlockedAdd64(&iters, n); InterlockedAdd64(&stale, bad);
    return 0;
}

static volatile int sawExecAV;
static LONG CALLBACK avHandler(EXCEPTION_POINTERS *e)
{
    // an execute AV on the RW page: return to the caller as if the function returned
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionInformation[0] == 8 &&
        (uint8_t *)e->ExceptionRecord->ExceptionInformation[1] >= region &&
        (uint8_t *)e->ExceptionRecord->ExceptionInformation[1] < region + PAGES * 4096) {
        sawExecAV = 1;
        if (!stop) return EXCEPTION_CONTINUE_EXECUTION;   // a worker ran into the page while it was RW: retry
        e->ContextRecord->Rip = *(DWORD64 *)e->ContextRecord->Rsp;
        e->ContextRecord->Rsp += 8;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 8, workers = argc > 2 ? atoi(argv[2]) : 4, mode = argc > 3 ? atoi(argv[3]) : 0;
    double rate = argc > 4 ? atof(argv[4]) : 1.0;
    if (workers > 16) workers = 16;
    QueryPerformanceFrequency(&freq);
    region = VirtualAlloc(NULL, PAGES * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    for (int i = 0; i < FUNCS; i++) { writeFunc(i, 1000 + i); expected[i] = 1000 + i; }
    DWORD old;
    VirtualProtect(region, PAGES * 4096, PAGE_EXECUTE_READ, &old);
    PVOID h = AddVectoredExceptionHandler(1, avHandler);
    HANDLE th[16];
    for (int i = 0; i < workers; i++) th[i] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    Sleep(500);
    int cycles = (int)(seconds * rate), version = 0;
    double worstAll = 0;
    for (int c = 0; c < cycles; c++) {
        Sleep((DWORD)(1000 / rate));
        worstTicks = 0;
        Sleep(50);
        double before = (double)worstTicks * 1000 / freq.QuadPart;   // steady worst just before the cycle
        worstTicks = 0;
        int changed = c % 9;   // 0-8 functions rewritten this cycle
        for (int k = 0; k < 40; k++) {
            int page = k % PAGES;
            VirtualProtect(region + page * 4096, 4096, mode ? PAGE_READWRITE : PAGE_EXECUTE_READWRITE, &old);
            if (k < changed) {
                int i = (k * 37 + c * 11) % FUNCS;
                i = page * 64 + i % 64;      // a function on this page
                i %= FUNCS;
                if (c & 1) writeFunc(i, expected[i]);     // restore: same bytes
                else { version++; writeFunc(i, expected[i] + 1); }
                VirtualProtect(region + page * 4096, 4096, PAGE_EXECUTE_READ, &old);
                if (!(c & 1)) InterlockedExchange(&expected[i], expected[i] + 1);
            } else {
                VirtualProtect(region + page * 4096, 4096, PAGE_EXECUTE_READ, &old);
            }
        }
        Sleep(200);
        double during = (double)worstTicks * 1000 / freq.QuadPart;
        if (during > worstAll && c > 1) worstAll = during;
        printf("cycle %d: changed %d, worst iteration %.2f ms during/after cycle (%.2f ms before)\n", c, changed, during, before);
        fflush(stdout);
    }
    stop = 1;
    WaitForMultipleObjects(workers, th, TRUE, INFINITE);
    // execute AV check while RW
    VirtualProtect(region, 4096, PAGE_READWRITE, &old);
    sawExecAV = 0;
    ((fn_t)region)();
    RemoveVectoredExceptionHandler(h);
    int av = sawExecAV;
    printf("integrityCycle mode %d rate %.1f: %lld iterations, stale %lld, worst after warm-up %.2f ms, exec AV on RW page %s  %s\n",
           mode, rate, iters, stale, worstAll, av ? "yes" : "NO", stale || !av ? "FAIL" : "OK");
    return 0;
}
