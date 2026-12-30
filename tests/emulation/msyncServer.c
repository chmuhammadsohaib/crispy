// SPDX-License-Identifier: MIT
/* msyncServer: lost-wakeup hunt for waits on server-signalled objects (msync "server" events). Each scenario makes the
 * client block in a single, non-alertable wait on an object that only the wineserver signals, many times over and from
 * several threads at once:
 *   context: GetThreadContext on running threads (Wine waits on a per-request context object until the target stops);
 *            "context" uses pure loops, "context-yield" loops with a system call every 4096 iterations,
 *            "context-tight" a one-block loop (x++ until stop: the loop head is its own branch target)
 *   apc:     VirtualQueryEx on a child process (Wine queues a system APC there and waits on its completion object)
 *   thread:  WaitForSingleObject on short-lived threads
 *   process: WaitForSingleObject on short-lived child processes
 * A watchdog fails the run when a scenario makes no progress for 10 s (a lost wakeup without WINE_MSYNC_WATCH hangs
 * the waiter for good); single operations slower than 900 ms are counted as stalls (with WINE_MSYNC_WATCH=1 a lost
 * wakeup costs about one second and is also reported by the watch). Prints "msyncServer: PASS" / "FAIL". */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static volatile LONG stop, progress, stalls, failures;
static DWORD seconds = 20;

static int yieldingSpinners, tightSpinners;  /* "context-yield": the busy threads make a system call every 4096 iterations */
static DWORD WINAPI spinner(void *arg)
{
  volatile unsigned long x = 0;
  while (!stop) if (!(++x & 4095) && yieldingSpinners) SwitchToThread();
  return 0;
}
static DWORD WINAPI tightSpinner(void *arg)
{
  volatile unsigned long x = 0;
  while (!stop) x++;
  return 0;
}

static void stall(const char *what, DWORD ms)
{
  InterlockedIncrement(&stalls);
  printf("STALL: %s took %lu ms\n", what, (unsigned long)ms);
  fflush(stdout);
}

/* context: several threads read the contexts of busy threads in a loop */
static HANDLE busy[4];
static DWORD WINAPI contextReader(void *arg)
{
  DWORD n = 0, i = (DWORD)(ULONG_PTR)arg;
  while (!stop) {
    CONTEXT ctx; memset(&ctx, 0, sizeof(ctx)); ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    HANDLE t = busy[(i + n) % 4];
    DWORD t0 = GetTickCount();
    if (!GetThreadContext(t, &ctx)) { printf("GetThreadContext failed %lu\n", GetLastError()); InterlockedIncrement(&failures); break; }
    DWORD dt = GetTickCount() - t0;
    if (dt > 900) stall("GetThreadContext", dt);
    InterlockedIncrement(&progress); n++;
  }
  return n;
}

/* apc: VirtualQueryEx on another process, from several threads */
static HANDLE child;
static DWORD WINAPI apcQuery(void *arg)
{
  DWORD n = 0;
  while (!stop) {
    MEMORY_BASIC_INFORMATION mbi;
    DWORD t0 = GetTickCount();
    if (!VirtualQueryEx(child, (void *)0x10000, &mbi, sizeof(mbi))) { printf("VirtualQueryEx failed %lu\n", GetLastError()); InterlockedIncrement(&failures); break; }
    DWORD dt = GetTickCount() - t0;
    if (dt > 900) stall("VirtualQueryEx", dt);
    InterlockedIncrement(&progress); n++;
  }
  return n;
}

static DWORD WINAPI quick(void *arg) { return 0; }
static DWORD WINAPI threadWaiter(void *arg)
{
  DWORD n = 0;
  while (!stop) {
    HANDLE t = CreateThread(NULL, 0, quick, NULL, 0, NULL);
    DWORD t0 = GetTickCount(), r = WaitForSingleObject(t, 10000), dt = GetTickCount() - t0;
    CloseHandle(t);
    if (r) { printf("thread wait %lx\n", (unsigned long)r); InterlockedIncrement(&failures); break; }
    if (dt > 900) stall("thread exit wait", dt);
    InterlockedIncrement(&progress); n++;
  }
  return n;
}

static char self[MAX_PATH];
static DWORD WINAPI processWaiter(void *arg)
{
  DWORD n = 0;
  while (!stop) {
    char cmd[MAX_PATH + 16]; STARTUPINFOA si = { sizeof(si) }; PROCESS_INFORMATION pi;
    snprintf(cmd, sizeof(cmd), "\"%s\" exit", self);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("CreateProcess failed %lu\n", GetLastError()); InterlockedIncrement(&failures); break; }
    DWORD t0 = GetTickCount(), r = WaitForSingleObject(pi.hProcess, 20000), dt = GetTickCount() - t0;
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    if (r) { printf("process wait %lx\n", (unsigned long)r); InterlockedIncrement(&failures); break; }
    if (dt > 5000) stall("process exit wait", dt);
    InterlockedIncrement(&progress); n++;
  }
  return n;
}

static int run(const char *name, LPTHREAD_START_ROUTINE fn, int nthreads)
{
  HANDLE th[8]; DWORD total = 0, start = GetTickCount(), last = 0, lastChange = GetTickCount();
  LONG s0 = stalls, f0 = failures;
  stop = 0; progress = 0;
  for (int i = 0; i < nthreads; i++) th[i] = CreateThread(NULL, 0, fn, (void *)(ULONG_PTR)i, 0, NULL);
  while (GetTickCount() - start < seconds * 1000) {
    Sleep(250);
    if ((DWORD)progress != last) { last = progress; lastChange = GetTickCount(); }
    else if (GetTickCount() - lastChange > 10000) {
      printf("FAIL: %s made no progress for 10 s (lost wakeup?)\n", name); fflush(stdout);
      InterlockedIncrement(&failures);
      ExitProcess(2);   /* the waiters may never return */
    }
  }
  stop = 1;
  for (int i = 0; i < nthreads; i++) { DWORD c = 0; WaitForSingleObject(th[i], INFINITE); GetExitCodeThread(th[i], &c); total += c; CloseHandle(th[i]); }
  printf("%s: %lu operations in %lu ms, stalls %ld, failures %ld\n", name, (unsigned long)total,
         (unsigned long)(GetTickCount() - start), stalls - s0, failures - f0);
  fflush(stdout);
  return 0;
}

int main(int argc, char **argv)
{
  if (argc > 1 && !strcmp(argv[1], "exit")) return 0;
  if (argc > 1 && !strcmp(argv[1], "idle")) { Sleep(600000); return 0; }
  const char *only = argc > 1 ? argv[1] : "all";
  if (argc > 2) seconds = strtoul(argv[2], NULL, 0);
  GetModuleFileNameA(NULL, self, sizeof(self));

  if (!strcmp(only, "all") || !strcmp(only, "context") || !strcmp(only, "context-yield") ||
      !strcmp(only, "context-tight")) {
    stop = 0; yieldingSpinners = !strcmp(only, "context-yield"); tightSpinners = !strcmp(only, "context-tight");
    for (int i = 0; i < 4; i++) busy[i] = CreateThread(NULL, 0, tightSpinners ? tightSpinner : spinner, NULL, 0, NULL);
    run(only[7] ? only : "context", contextReader, 4);
    for (int i = 0; i < 4; i++) { WaitForSingleObject(busy[i], INFINITE); CloseHandle(busy[i]); }
  }
  if (!strcmp(only, "all") || !strcmp(only, "apc")) {
    char cmd[MAX_PATH + 16]; STARTUPINFOA si = { sizeof(si) }; PROCESS_INFORMATION pi;
    snprintf(cmd, sizeof(cmd), "\"%s\" idle", self);
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
      child = pi.hProcess; CloseHandle(pi.hThread);
      Sleep(1500);
      run("apc", apcQuery, 4);
      TerminateProcess(child, 0); WaitForSingleObject(child, 10000); CloseHandle(child);
    } else { printf("CreateProcess failed %lu\n", GetLastError()); failures++; }
  }
  if (!strcmp(only, "all") || !strcmp(only, "thread")) run("thread", threadWaiter, 4);
  if (!strcmp(only, "all") || !strcmp(only, "process")) run("process", processWaiter, 2);

  printf("msyncServer: %s (stalls %ld)\n", failures || stalls ? "FAIL" : "PASS", stalls);
  return failures || stalls ? 1 : 0;
}
