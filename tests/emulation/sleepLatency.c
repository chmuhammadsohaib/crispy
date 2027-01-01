// SPDX-License-Identifier: MIT
// sleepLatency: how long Sleep(n), a timed wait on an event that is never set, a waitable timer, an alertable sleep
// and a message wait really take on a thread at each Windows priority. Windows keeps all of them within the timer
// resolution (1 ms after timeBeginPeriod(1)) whatever the priority; a host that stretches the timers of its low
// priority threads makes a game that paces its frames with Sleep(5) run at a fraction of its rate.
// Prints, for each kind of wait, one row per priority: average/maximum in ms when asked for 1, 5, 10 and 33 ms.
//   sleepLatency [rounds=12]     exits 0 when every average stays within 2 ms + 10 % of what was asked
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

enum { KINDS = 5, DURATIONS = 4, PRIORITIES = 7 };

static LARGE_INTEGER freq;
static const int priorities[PRIORITIES] = { THREAD_PRIORITY_IDLE, THREAD_PRIORITY_LOWEST, THREAD_PRIORITY_BELOW_NORMAL,
                                            THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_ABOVE_NORMAL,
                                            THREAD_PRIORITY_HIGHEST, THREAD_PRIORITY_TIME_CRITICAL };
static const char *const names[PRIORITIES] = { "idle", "lowest", "below normal", "normal", "above normal", "highest",
                                               "time critical" };
static const int durations[DURATIONS] = { 1, 5, 10, 33 };
static const char *const kinds[KINDS] = { "Sleep", "timed wait", "waitable timer", "alertable sleep", "message wait" };

struct job {
    int priority, rounds;
    double avg[KINDS][DURATIONS], max[KINDS][DURATIONS];
};

static double now_ms(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / freq.QuadPart;
}

static DWORD WINAPI run(void *arg)
{
    struct job *job = arg;
    HANDLE never = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE timer = CreateWaitableTimerW(NULL, TRUE, NULL);

    SetThreadPriority(GetCurrentThread(), job->priority);
    for (int kind = 0; kind < KINDS; kind++)
        for (int d = 0; d < DURATIONS; d++) {
            double sum = 0, worst = 0;
            for (int i = 0; i < job->rounds; i++) {
                double start = now_ms(), took;
                LARGE_INTEGER due;
                switch (kind) {
                case 0: Sleep(durations[d]); break;
                case 1: WaitForSingleObject(never, durations[d]); break;
                case 2:
                    due.QuadPart = -10000LL * durations[d];
                    SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
                    WaitForSingleObject(timer, INFINITE);
                    break;
                case 3: SleepEx(durations[d], TRUE); break;
                default: MsgWaitForMultipleObjects(0, NULL, FALSE, durations[d], QS_ALLINPUT); break;
                }
                took = now_ms() - start;
                sum += took;
                if (took > worst) worst = took;
            }
            job->avg[kind][d] = sum / job->rounds;
            job->max[kind][d] = worst;
        }
    CloseHandle(never);
    CloseHandle(timer);
    return 0;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 12, late = 0;
    struct job jobs[PRIORITIES];
    HANDLE threads[PRIORITIES];
    HMODULE winmm = LoadLibraryA("winmm.dll");
    UINT (WINAPI *begin_period)(UINT) = winmm ? (void *)GetProcAddress(winmm, "timeBeginPeriod") : NULL;

    if (rounds < 1) rounds = 1;
    QueryPerformanceFrequency(&freq);
    if (begin_period) begin_period(1);
    for (int p = 0; p < PRIORITIES; p++) {
        jobs[p].priority = priorities[p];
        jobs[p].rounds = rounds;
        threads[p] = CreateThread(NULL, 0, run, &jobs[p], 0, NULL);
    }
    WaitForMultipleObjects(PRIORITIES, threads, TRUE, INFINITE);
    for (int kind = 0; kind < KINDS; kind++) {
        printf("%s, average/maximum ms when asked for 1, 5, 10, 33 ms:\n", kinds[kind]);
        for (int p = 0; p < PRIORITIES; p++) {
            printf("  %-14s", names[p]);
            for (int d = 0; d < DURATIONS; d++) {
                printf("  %6.1f/%-6.1f", jobs[p].avg[kind][d], jobs[p].max[kind][d]);
                if (jobs[p].avg[kind][d] > durations[d] * 1.1 + 2.0) late++;
            }
            printf("\n");
        }
    }
    printf("%s: %d of %d averages late\n", late ? "FAIL" : "PASS", late, KINDS * DURATIONS * PRIORITIES);
    fflush(stdout);
    return late ? 1 : 0;
}
