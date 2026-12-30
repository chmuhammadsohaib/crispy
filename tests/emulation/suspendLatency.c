// SPDX-License-Identifier: MIT
// suspendLatency: x86-64 Windows test of how long SuspendThread + GetThreadContext take on threads that spin in a loop
// inside one function (an emulator that only checks for suspension at block entries makes the second call wait until
// the loop exits).
// "tight" spins in a one-block loop instead (x++ until stop: the loop head is its own branch target, so an emulator
// that resumes there compiles a unit whose entry is the loop); a watchdog ends the spin after 20 s if a call blocks.
//   suspendLatency [rounds=200] [spinners=3] [tight]
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static volatile LONG stop;
static volatile LONG64 work[16];

__attribute__((noinline)) static void spin(int t)
{
    uint64_t a = t, b = 1;
    // a loop with a little arithmetic and a rarely taken exit test, entered once
    while (!stop) {
        for (int i = 0; i < 100000 && !stop; i++) {
            a = a * 6364136223846793005ull + 1442695040888963407ull;
            b ^= a >> 17;
        }
        work[t] += (LONG64)(b & 1) + 1;
    }
}

__attribute__((noinline)) static void tightSpin(int t)
{
    while (!stop) work[t]++;
}
static void tightSpinEnd(void) {}

static int tight;
static DWORD WINAPI spinner(void *arg) { if (tight) tightSpin((int)(intptr_t)arg); else spin((int)(intptr_t)arg); return 0; }
static DWORD WINAPI watchdog(void *arg) { Sleep(20000); if (!stop) { printf("watchdog: ending the spin\n"); stop = 1; } return 0; }

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 200, n = argc > 2 ? atoi(argv[2]) : 3;
    HANDLE th[16];
    tight = argc > 3 && !strcmp(argv[3], "tight");
    CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
    int outside = 0;
    for (int i = 0; i < n; i++) th[i] = CreateThread(NULL, 0, spinner, (void *)(intptr_t)i, 0, NULL);
    Sleep(200);
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    double total = 0, worst = 0;
    int bad = 0;
    for (int r = 0; r < rounds; r++) {
        for (int i = 0; i < n; i++) {
            QueryPerformanceCounter(&a);
            SuspendThread(th[i]);
            CONTEXT c;
            c.ContextFlags = CONTEXT_FULL;
            if (!GetThreadContext(th[i], &c)) bad++;
            else if (tight && !stop && (c.Rip < (DWORD64)tightSpin || c.Rip >= (DWORD64)tightSpinEnd)) outside++;
            ResumeThread(th[i]);
            QueryPerformanceCounter(&b);
            double ms = (double)(b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
            total += ms;
            if (ms > worst) worst = ms;
        }
        Sleep(1);
    }
    stop = 1;
    WaitForMultipleObjects(n, th, TRUE, INFINITE);
    printf("suspendLatency%s %d spinners x %d rounds: avg %.3f ms, worst %.3f ms, failed %d, rip outside the loop %d\n",
           tight ? " tight" : "", n, rounds, total / (rounds * n), worst, bad, outside);
    return bad || outside ? 1 : 0;
}
