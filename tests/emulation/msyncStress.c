// SPDX-License-Identifier: MIT
/* msyncStress: lost-wakeup hunt for the in-process sync objects. Worker pairs ping-pong through auto/manual events,
 * semaphores and mutexes with WaitForSingleObject, wait-any WaitForMultipleObjects (the msync server path) and
 * alertable waits that APCs interrupt. Every wait has a 5 s timeout; a timeout while the partner is known to have
 * signalled is a lost wakeup. Prints one line per scenario and "msyncStress: PASS" / "FAIL". */
#include <windows.h>
#include <stdio.h>

static volatile LONG failures, stop;
static DWORD iterations = 200000;

struct pair { HANDLE ping, pong, extra[2]; int kind; volatile LONG done; };

static void fail(const char *what, int kind, DWORD i, DWORD r)
{
  InterlockedIncrement(&failures);
  printf("FAIL: %s kind %d iteration %lu result %lx\n", what, kind, (unsigned long)i, (unsigned long)r);
  fflush(stdout);
}

static VOID CALLBACK apc(ULONG_PTR p) { InterlockedIncrement((LONG *)p); }

/* kind 0: auto events, single waits; 1: auto events, wait-any with two never-signalled extras (server path);
 * 2: semaphores, wait-any; 3: auto events, alertable wait-any (APCs fired at it) */
static DWORD WINAPI responder(void *arg)
{
  struct pair *p = arg;
  HANDLE set[3] = { p->ping, p->extra[0], p->extra[1] };
  for (DWORD i = 0; i < iterations && !stop; i++) {
    DWORD r;
    if (p->kind == 0) r = WaitForSingleObject(p->ping, 5000);
    else if (p->kind == 3) {
      do r = WaitForMultipleObjectsEx(3, set, FALSE, 5000, TRUE); while (r == WAIT_IO_COMPLETION);
    } else r = WaitForMultipleObjects(3, set, FALSE, 5000);
    if (r != WAIT_OBJECT_0) { fail("responder wait", p->kind, i, r); stop = 1; break; }
    if (p->kind == 2) ReleaseSemaphore(p->pong, 1, NULL); else SetEvent(p->pong);
  }
  p->done = 1;
  return 0;
}

static DWORD WINAPI initiator(void *arg)
{
  struct pair *p = arg;
  HANDLE set[3] = { p->pong, p->extra[0], p->extra[1] };
  for (DWORD i = 0; i < iterations && !stop; i++) {
    DWORD r;
    if (p->kind == 2) ReleaseSemaphore(p->ping, 1, NULL); else SetEvent(p->ping);
    if (p->kind == 0) r = WaitForSingleObject(p->pong, 5000);
    else r = WaitForMultipleObjects(3, set, FALSE, 5000);
    if (r != WAIT_OBJECT_0) { fail("initiator wait", p->kind, i, r); stop = 1; break; }
  }
  return 0;
}

static volatile LONG counter, mutexHeld;
static HANDLE mutex;
static DWORD WINAPI mutexWorker(void *arg)
{
  HANDLE set[2] = { mutex, (HANDLE)arg };
  for (DWORD i = 0; i < iterations / 4 && !stop; i++) {
    DWORD r = (i & 1) ? WaitForSingleObject(mutex, 5000) : WaitForMultipleObjects(2, set, FALSE, 5000);
    if (r != WAIT_OBJECT_0) { fail("mutex wait", 9, i, r); stop = 1; break; }
    if (InterlockedIncrement(&mutexHeld) != 1) { fail("mutex not exclusive", 9, i, 0); stop = 1; }
    counter++;
    InterlockedDecrement(&mutexHeld);
    ReleaseMutex(mutex);
  }
  return 0;
}

static HANDLE late;
static DWORD WINAPI lateSetter(void *arg) { Sleep((DWORD)(ULONG_PTR)arg); SetEvent(late); return 0; }

/* "timing": long waits and timeouts keep their meaning when waits are cut into slices (WINE_MSYNC_WATCH=1) */
static int timing(void)
{
  int bad = 0;
  HANDLE never = CreateEventA(NULL, TRUE, FALSE, NULL), set[2];
  late = CreateEventA(NULL, FALSE, FALSE, NULL);
  set[0] = never; set[1] = late;
  DWORD t = GetTickCount(), r = WaitForSingleObject(never, 2500), dt = GetTickCount() - t;
  printf("timeout 2500 ms single: result %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt);
  if (r != WAIT_TIMEOUT || dt < 2400 || dt > 3500) bad++;
  t = GetTickCount(); r = WaitForMultipleObjects(2, set, FALSE, 2500); dt = GetTickCount() - t;
  printf("timeout 2500 ms wait-any: result %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt);
  if (r != WAIT_TIMEOUT || dt < 2400 || dt > 3500) bad++;
  CloseHandle(CreateThread(NULL, 0, lateSetter, (void *)3300, 0, NULL));
  t = GetTickCount(); r = WaitForSingleObject(late, INFINITE); dt = GetTickCount() - t;
  printf("infinite single, set after 3300 ms: result %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt);
  if (r != WAIT_OBJECT_0 || dt < 3200 || dt > 3800) bad++;
  CloseHandle(CreateThread(NULL, 0, lateSetter, (void *)3300, 0, NULL));
  t = GetTickCount(); r = WaitForMultipleObjects(2, set, FALSE, INFINITE); dt = GetTickCount() - t;
  printf("infinite wait-any, set after 3300 ms: result %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt);
  if (r != WAIT_OBJECT_0 + 1 || dt < 3200 || dt > 3800) bad++;
  CloseHandle(CreateThread(NULL, 0, lateSetter, (void *)1500, 0, NULL));
  t = GetTickCount(); r = WaitForSingleObject(late, 5000); dt = GetTickCount() - t;
  printf("timeout 5000 ms, set after 1500 ms: result %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt);
  if (r != WAIT_OBJECT_0 || dt < 1400 || dt > 2000) bad++;
  printf("msyncStress timing: %s\n", bad ? "FAIL" : "PASS");
  return bad ? 1 : 0;
}

/* "server": waits on objects the wineserver signals (thread exit, process exit, completion port, waitable timer);
 * each is signalled about 1.3 s into an infinite wait; with WINE_MSYNC_WATCH=1 a missing wakeup shows up as a
 * "LOST WAKEUP" line and as a late return here (> 2 s) */
static DWORD WINAPI sleeper(void *arg) { Sleep((DWORD)(ULONG_PTR)arg); return 0; }
static HANDLE port;
static DWORD WINAPI poster(void *arg) { Sleep(1300); PostQueuedCompletionStatus(port, 1, 2, NULL); return 0; }
static int serverWaits(const char *self)
{
  int bad = 0;
  for (int round = 0; round < 5; round++) {
    DWORD t, r, dt;
    HANDLE th = CreateThread(NULL, 0, sleeper, (void *)1300, 0, NULL);
    t = GetTickCount(); r = WaitForSingleObject(th, INFINITE); dt = GetTickCount() - t; CloseHandle(th);
    printf("thread exit: %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt); if (r || dt > 2000) bad++;

    char cmd[600]; STARTUPINFOA si = { sizeof(si) }; PROCESS_INFORMATION pi;
    snprintf(cmd, sizeof(cmd), "\"%s\" sleep", self);
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
      Sleep(200);
      t = GetTickCount(); r = WaitForSingleObject(pi.hProcess, INFINITE); dt = GetTickCount() - t;
      printf("process exit: %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt); if (r) bad++;
      CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    } else { printf("CreateProcess failed %lu\n", GetLastError()); bad++; }

    port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    CloseHandle(CreateThread(NULL, 0, poster, NULL, 0, NULL));
    t = GetTickCount(); r = WaitForSingleObject(port, INFINITE); dt = GetTickCount() - t;
    printf("completion port: %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt); if (r || dt > 2000) bad++;
    CloseHandle(port);

    HANDLE timer = CreateWaitableTimerA(NULL, TRUE, NULL); LARGE_INTEGER due = { .QuadPart = -13000000LL };
    SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
    t = GetTickCount(); r = WaitForSingleObject(timer, INFINITE); dt = GetTickCount() - t;
    printf("waitable timer: %lx after %lu ms\n", (unsigned long)r, (unsigned long)dt); if (r || dt > 2000) bad++;
    CloseHandle(timer);
  }
  printf("msyncStress server: %s\n", bad ? "FAIL" : "PASS");
  return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
  if (argc > 1 && !strcmp(argv[1], "sleep")) { Sleep(1300); return 0; }
  if (argc > 1 && !strcmp(argv[1], "server")) return serverWaits(argv[0]);
  if (argc > 1 && !strcmp(argv[1], "timing")) return timing();
  if (argc > 1) iterations = strtoul(argv[1], NULL, 0);
  DWORD start = GetTickCount();
  for (int kind = 0; kind < 4; kind++) {
    enum { PAIRS = 6 };
    struct pair pairs[PAIRS];
    HANDLE threads[PAIRS * 2];
    LONG apcs = 0;
    for (int i = 0; i < PAIRS; i++) {
      struct pair *p = &pairs[i];
      p->kind = kind; p->done = 0;
      if (kind == 2) { p->ping = CreateSemaphoreA(NULL, 0, 1 << 20, NULL); p->pong = CreateSemaphoreA(NULL, 0, 1 << 20, NULL); }
      else { p->ping = CreateEventA(NULL, FALSE, FALSE, NULL); p->pong = CreateEventA(NULL, FALSE, FALSE, NULL); }
      p->extra[0] = CreateEventA(NULL, TRUE, FALSE, NULL);
      p->extra[1] = CreateSemaphoreA(NULL, 0, 1, NULL);
      threads[2 * i] = CreateThread(NULL, 0, responder, p, 0, NULL);
      threads[2 * i + 1] = CreateThread(NULL, 0, initiator, p, 0, NULL);
    }
    if (kind == 3) {
      /* interrupt the alertable responders with APCs while they ping-pong */
      for (;;) {
        int alive = 0;
        for (int i = 0; i < PAIRS; i++) if (!pairs[i].done) { alive = 1; QueueUserAPC(apc, threads[2 * i], (ULONG_PTR)&apcs); }
        if (!alive || stop) break;
        Sleep(1);
      }
    }
    WaitForMultipleObjects(PAIRS * 2, threads, TRUE, INFINITE);
    for (int i = 0; i < PAIRS; i++) {
      CloseHandle(threads[2 * i]); CloseHandle(threads[2 * i + 1]);
      CloseHandle(pairs[i].ping); CloseHandle(pairs[i].pong); CloseHandle(pairs[i].extra[0]); CloseHandle(pairs[i].extra[1]);
    }
    printf("kind %d: %lu round trips x %d pairs%s, failures %ld, %lu ms\n", kind, (unsigned long)iterations, PAIRS,
           kind == 3 ? " (APCs)" : "", failures, (unsigned long)(GetTickCount() - start));
    fflush(stdout);
    if (stop) break;
  }
  if (!stop) {
    HANDLE never = CreateEventA(NULL, TRUE, FALSE, NULL), threads[8];
    mutex = CreateMutexA(NULL, FALSE, NULL);
    for (int i = 0; i < 8; i++) threads[i] = CreateThread(NULL, 0, mutexWorker, never, 0, NULL);
    WaitForMultipleObjects(8, threads, TRUE, INFINITE);
    printf("mutex: counter %ld (expected %lu), failures %ld, %lu ms\n", counter, (unsigned long)(iterations / 4 * 8),
           failures, (unsigned long)(GetTickCount() - start));
    if (counter != (LONG)(iterations / 4 * 8)) failures++;
  }
  printf("msyncStress: %s\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
