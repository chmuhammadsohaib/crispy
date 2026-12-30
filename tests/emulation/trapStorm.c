// SPDX-License-Identifier: MIT
// trapStorm: x86-64 Windows test for the cost and correctness of guest exceptions the program handles itself:
// ud2 and a LOCK-prefixed NOP (#UD, EXCEPTION_ILLEGAL_INSTRUCTION), int3, and reads of
// a PAGE_NOACCESS page (EXCEPTION_ACCESS_VIOLATION), each handled by a vectored handler that checks the context
// (RIP, a register set before the trap, the fault address), changes a register and resumes past the instruction.
// The same for a frame-based SEH language handler (found by unwinding), and for several threads at once.
//   trapStorm [count-per-kind=50000] [threads=4]
// Prints exceptions per second and microseconds per exception; exit code 0 only when every check passed.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

static uint8_t *noaccess;
static volatile LONG64 handled, bad;
extern char ud2_at[], lockud_at[], int3_at[], av_at[];

// One trap site per kind, each in its own noinline function so the handler can check the exact RIP.
// Convention: rax = token before the trap, the handler sets rbx = token ^ 0x5A5A and resumes past the instruction.
__attribute__((noinline)) static uint64_t trapUd2(uint64_t token)
{
    uint64_t out;
    __asm__ volatile("mov %1, %%rax\n\txor %%ebx, %%ebx\n\t.globl ud2_at\nud2_at:\n\tud2\n\tmov %%rbx, %0" : "=r"(out) : "r"(token) : "rax", "rbx", "memory");
    return out;
}
__attribute__((noinline)) static uint64_t trapLockNop(uint64_t token)
{
    uint64_t out;
    __asm__ volatile("mov %1, %%rax\n\txor %%ebx, %%ebx\n\t.globl lockud_at\nlockud_at:\n\t.byte 0xF0, 0x90\n\tmov %%rbx, %0" : "=r"(out) : "r"(token) : "rax", "rbx", "memory");
    return out;
}
__attribute__((noinline)) static uint64_t trapInt3(uint64_t token)
{
    uint64_t out;
    __asm__ volatile("mov %1, %%rax\n\txor %%ebx, %%ebx\n\t.globl int3_at\nint3_at:\n\tint3\n\tmov %%rbx, %0" : "=r"(out) : "r"(token) : "rax", "rbx", "memory");
    return out;
}
__attribute__((noinline)) static uint64_t trapAv(uint64_t token, void *p)
{
    uint64_t out;
    // mov rcx, [rdx] = 48 8B 0A (3 bytes)
    __asm__ volatile("mov %1, %%rax\n\tmov %2, %%rdx\n\txor %%ebx, %%ebx\n\t.globl av_at\nav_at:\n\t.byte 0x48, 0x8B, 0x0A\n\tmov %%rbx, %0"
                     : "=r"(out) : "r"(token), "r"(p) : "rax", "rbx", "rcx", "rdx", "memory");
    return out;
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    CONTEXT *c = e->ContextRecord;
    DWORD64 rip = c->Rip;
    int len = 0;
    switch (r->ExceptionCode) {
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        if (rip == (DWORD64)ud2_at || rip == (DWORD64)lockud_at) len = 2;
        break;
    case EXCEPTION_BREAKPOINT:
        if (rip == (DWORD64)int3_at) len = 1;
        break;
    case EXCEPTION_ACCESS_VIOLATION:
        if (rip == (DWORD64)av_at) {
            len = 3;
            if (r->NumberParameters < 2 || r->ExceptionInformation[0] != 0 || r->ExceptionInformation[1] != (ULONG_PTR)noaccess)
                InterlockedIncrement64(&bad);
        }
        break;
    }
    if (!len) return EXCEPTION_CONTINUE_SEARCH;
    if ((DWORD64)r->ExceptionAddress != rip) InterlockedIncrement64(&bad);
    c->Rbx = c->Rax ^ 0x5A5A;
    c->Rip += len;
    InterlockedIncrement64(&handled);
    return EXCEPTION_CONTINUE_EXECUTION;
}


// SEH variant: sehUd2(token) runs ud2 inside a function whose unwind info names sehHandler as its language handler
extern uint64_t sehUd2(uint64_t token);
extern char sehud2_at[];
__asm__(".text\n\t.globl sehUd2\n\t.def sehUd2; .scl 2; .type 32; .endef\n\t.seh_proc sehUd2\n"
        "sehUd2:\n\tpush %rbx\n\t.seh_pushreg %rbx\n\tsub $32, %rsp\n\t.seh_stackalloc 32\n\t.seh_endprologue\n\t"
        ".seh_handler sehHandler, @except\n\tmov %rcx, %rax\n\txor %ebx, %ebx\n\t.globl sehud2_at\nsehud2_at:\n\tud2\n\t"
        "mov %rbx, %rax\n\tadd $32, %rsp\n\tpop %rbx\n\tret\n\t.seh_endproc\n");
EXCEPTION_DISPOSITION sehHandler(EXCEPTION_RECORD *r, void *frame, CONTEXT *c, void *dispatch)
{
    (void)frame; (void)dispatch;
    if (r->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION || c->Rip != (DWORD64)sehud2_at) return ExceptionContinueSearch;
    if ((DWORD64)r->ExceptionAddress != c->Rip) InterlockedIncrement64(&bad);
    c->Rbx = c->Rax ^ 0x5A5A;
    c->Rip += 2;
    InterlockedIncrement64(&handled);
    return ExceptionContinueExecution;
}

static double now(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / f.QuadPart;
}

static int count = 50000;
static int kindOf;

static LONG64 runKind(int kind, int n)
{
    LONG64 wrong = 0;
    for (int i = 0; i < n; i++) {
        uint64_t tok = ((uint64_t)GetCurrentThreadId() << 32) | (uint64_t)i, r = 0;
        switch (kind) {
        case 0: r = trapUd2(tok); break;
        case 1: r = trapLockNop(tok); break;
        case 2: r = trapInt3(tok); break;
        case 3: r = trapAv(tok, noaccess); break;
        }
        if (r != (tok ^ 0x5A5A)) wrong++;
    }
    return wrong;
}

static DWORD WINAPI threadMain(void *arg)
{
    LONG64 w = runKind(kindOf, count / 4);
    InterlockedAdd64((LONG64 *)arg, w);
    return 0;
}

static const char *kindName[] = {"ud2 (VEH)", "lock nop #UD (VEH)", "int3 (VEH)", "AV read (VEH)"};

int main(int argc, char **argv)
{
    int threads = 4, ok = 1;
    if (argc > 1) count = atoi(argv[1]);
    if (argc > 2) threads = atoi(argv[2]);
    noaccess = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    PVOID h = AddVectoredExceptionHandler(1, veh);
    for (int k = 0; k < 4; k++) {
        handled = bad = 0;
        runKind(k, 200); // warm up: translate the sites
        handled = 0;
        double t = now();
        LONG64 wrong = runKind(k, count);
        double dt = now() - t;
        int good = wrong == 0 && bad == 0 && handled == count;
        ok &= good;
        printf("%-22s 1 thread : %8.0f exc/s  %6.2f us/exc  handled %lld/%d  wrong %lld  bad-ctx %lld  %s\n", kindName[k],
               count / dt, dt * 1e6 / count, handled, count, wrong, bad, good ? "OK" : "FAIL");
        if (threads > 1) {
            HANDLE th[16];
            LONG64 w = 0;
            handled = bad = 0;
            kindOf = k;
            t = now();
            for (int i = 0; i < threads; i++) th[i] = CreateThread(NULL, 0, threadMain, &w, 0, NULL);
            WaitForMultipleObjects(threads, th, TRUE, INFINITE);
            dt = now() - t;
            for (int i = 0; i < threads; i++) CloseHandle(th[i]);
            LONG64 total = (LONG64)(count / 4) * threads;
            good = w == 0 && bad == 0 && handled == total;
            ok &= good;
            printf("%-22s %d threads: %8.0f exc/s  %6.2f us/exc  handled %lld/%lld  wrong %lld  bad-ctx %lld  %s\n", kindName[k],
                   threads, total / dt, dt * 1e6 / total, handled, total, w, bad, good ? "OK" : "FAIL");
        }
        fflush(stdout);
    }
    RemoveVectoredExceptionHandler(h);
    {
        // SEH: a frame-based language handler found by unwinding (no VEH registered at this point)
        int n = count;
        LONG64 wrong = 0;
        handled = bad = 0;
        sehUd2(1);
        handled = 0;
        double t = now();
        for (int i = 0; i < n; i++) {
            uint64_t tok = ((uint64_t)GetCurrentThreadId() << 32) | (uint64_t)i;
            if (sehUd2(tok) != (tok ^ 0x5A5A)) wrong++;
        }
        double dt = now() - t;
        int good = wrong == 0 && bad == 0 && handled == n;
        ok &= good;
        printf("%-22s 1 thread : %8.0f exc/s  %6.2f us/exc  handled %lld/%d  wrong %lld  %s\n", "ud2 (SEH frame handler)", n / dt, dt * 1e6 / n,
               handled, n, wrong, good ? "OK" : "FAIL");
    }
    printf("trapStorm: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
