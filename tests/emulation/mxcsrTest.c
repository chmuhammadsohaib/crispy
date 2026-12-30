// SPDX-License-Identifier: MIT
// mxcsrTest: x86-64 Windows test of the SSE exception flags (MXCSR bits 5:0). Each case clears the flags, runs one
// SSE operation, and reads them back with stmxcsr, fxsave and xsave; also checks ldmxcsr/stmxcsr round trips and the
// MxCsr a vectored exception handler sees. Expected values are what x86 hardware reports.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <float.h>
#include <string.h>
#include <immintrin.h>

static unsigned getcsr(void) { unsigned v; __asm__ volatile("stmxcsr %0" : "=m"(v)); return v; }
static void setcsr(unsigned v) { __asm__ volatile("ldmxcsr %0" ::"m"(v)); }
static unsigned fxsaveCsr(void)
{
    static __attribute__((aligned(64))) uint8_t area[512];
    __asm__ volatile("fxsave64 %0" : "=m"(area));
    return *(unsigned *)(area + 24);
}
static unsigned xsaveCsr(void)
{
    static __attribute__((aligned(64))) uint8_t area[4096];
    memset(area, 0, sizeof(area));
    __asm__ volatile("xsave64 %0" : "=m"(area) : "a"(3), "d"(0));
    return *(unsigned *)(area + 24);
}

static volatile float f1 = 1.0f, f3 = 3.0f, f0 = 0.0f, fmax = FLT_MAX, fmin = FLT_MIN, fneg = -1.0f, fbig = 1e10f, f15 = 1.5f;
static volatile float fden = 1e-40f;
static volatile float sink;
static volatile int isink;

static int fails;
static void check(const char *name, unsigned want, void (*op)(void))
{
    setcsr(0x1f80);
    op();
    unsigned a = getcsr() & 0x3f, b = fxsaveCsr() & 0x3f, c = xsaveCsr() & 0x3f;
    int ok = a == want && b == want && c == want;
    if (!ok) fails++;
    printf("%-22s stmxcsr %02x fxsave %02x xsave %02x want %02x %s\n", name, a, b, c, want, ok ? "OK" : "DIFF");
}
static void opInexact(void) { sink = f1 / f3; }
static void opDivZero(void) { sink = f1 / f0; }
static void opOverflow(void) { sink = fmax * fmax; }
static void opUnderflow(void) { sink = fmin * fmin; }
static void opInvalid(void) { sink = f0 / f0; }
static void opSqrtNeg(void) { sink = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(fneg))); }
static void opDenormal(void) { sink = fden + f1; }
static void opCvttBig(void) { isink = _mm_cvtt_ss2si(_mm_set_ss(fbig)); }
static void opCvtInexact(void) { isink = _mm_cvt_ss2si(_mm_set_ss(f15)); }
static void opExact(void) { sink = f1 + f3; }

static volatile unsigned vehCsr;
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    vehCsr = ep->ContextRecord->MxCsr;
    if (*(uint8_t *)ep->ContextRecord->Rip == 0xcc) ep->ContextRecord->Rip++;
    ep->ContextRecord->MxCsr = (ep->ContextRecord->MxCsr & ~0x3fu) | 0x08;  // resume with OE set
    return EXCEPTION_CONTINUE_EXECUTION;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    check("exact add", 0x00, opExact);
    check("inexact div", 0x20, opInexact);
    check("divide by zero", 0x04, opDivZero);
    check("overflow", 0x28, opOverflow);
    check("underflow", 0x30, opUnderflow);
    check("invalid 0/0", 0x01, opInvalid);
    check("sqrt(-1)", 0x01, opSqrtNeg);
    check("denormal operand", 0x22, opDenormal);
    check("cvttss2si overflow", 0x01, opCvttBig);
    check("cvtss2si inexact", 0x20, opCvtInexact);

    for (unsigned v = 0; v < 0x40; v += 0x15) {
        setcsr(0x1f80 | v);
        unsigned r = getcsr();
        int ok = r == (0x1f80 | v);
        if (!ok) fails++;
        printf("ldmxcsr %04x -> %04x %s\n", 0x1f80 | v, r, ok ? "OK" : "DIFF");
    }

    PVOID h = AddVectoredExceptionHandler(1, veh);
    setcsr(0x1f80);
    opInexact();
    __debugbreak();
    unsigned after = getcsr();
    RemoveVectoredExceptionHandler(h);
    int ok = (vehCsr & 0x3f) == 0x20 && (after & 0x3f) == 0x08;
    if (!ok) fails++;
    printf("veh context MxCsr %04x, after resume %04x (want flags 20, then 08) %s\n", vehCsr, after, ok ? "OK" : "DIFF");
    setcsr(0x1f80);
    printf("mxcsrTest: %d differences (denormal-operand DE is a known host limit)\n", fails);
    return 0;
}
