// SPDX-License-Identifier: MIT
// unalignedTso: x86-64 Windows test of unaligned memory accesses that cross 16-byte lines from several threads (FEX's
// TSO emulation backpatches such accesses in its code buffer on the first fault). Checks values and that it survives.
//   unalignedTso [seconds=3] [threads=4]
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

static volatile LONG stop;
static volatile LONG64 total, bad;
static __attribute__((aligned(64))) uint8_t buf[16][128];

static DWORD WINAPI worker(void *arg)
{
    int t = (int)(intptr_t)arg;
    volatile uint64_t *q = (volatile uint64_t *)(buf[t] + 12);   // crosses 16 bytes
    volatile uint32_t *d = (volatile uint32_t *)(buf[t] + 46);   // crosses 48
    volatile uint16_t *h = (volatile uint16_t *)(buf[t] + 63);   // crosses 64
    LONG64 n = 0, b = 0;
    while (!stop) {
        uint64_t v = n * 0x9E3779B97F4A7C15ull;
        *q = v; *d = (uint32_t)v; *h = (uint16_t)v;
        if (*q != v || *d != (uint32_t)v || *h != (uint16_t)v) b++;
        InterlockedExchangeAdd64((volatile LONG64 *)(buf[t] + 72), 1);   // aligned atomic for contrast
        n++;
    }
    InterlockedAdd64(&total, n); InterlockedAdd64(&bad, b);
    return 0;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 3, n = argc > 2 ? atoi(argv[2]) : 4;
    if (n > 16) n = 16;
    HANDLE th[16];
    for (int i = 0; i < n; i++) th[i] = CreateThread(NULL, 0, worker, (void *)(intptr_t)i, 0, NULL);
    Sleep(seconds * 1000);
    stop = 1;
    WaitForMultipleObjects(n, th, TRUE, INFINITE);
    printf("unalignedTso threads %d: %.0f iter/s, wrong %lld  %s\n", n, (double)total / seconds, bad, bad ? "FAIL" : "OK");
    return bad ? 1 : 0;
}
