// SPDX-License-Identifier: MIT
// cpuidTruth: x86-64 Windows test that features CPUID advertises work: SERIALIZE (leaf 7.0 EDX bit 14) and
// AVX-NE-CONVERT (leaf 7.1 EDX bit 5: vcvtneps2bf16, vbcstnebf162ps, vcvtneebf162ps, vcvtneobf162ps,
// vbcstnesh2ps, vcvtneeph2ps, vcvtneoph2ps), checked against a software reference.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <intrin.h>

static uint16_t bf16_ref(float f)   // round to nearest even, denormal in/out flushed to zero, NaN quieted
{
    uint32_t u; memcpy(&u, &f, 4);
    if ((u & 0x7f800000) == 0x7f800000 && (u & 0x7fffff)) return (uint16_t)((u >> 16) | 0x40);
    if ((u & 0x7f800000) == 0) u &= 0x80000000;
    uint32_t r = u + 0x7fff + ((u >> 16) & 1);
    return (uint16_t)(r >> 16);
}
static float from_bf16(uint16_t h) { uint32_t u = (uint32_t)h << 16; float f; memcpy(&f, &u, 4); return f; }

int main(void)
{
    int r[4], fails = 0;
    __cpuidex(r, 7, 0); int ser = (r[3] >> 14) & 1;
    __cpuidex(r, 7, 1); int nec = (r[3] >> 5) & 1;
    printf("cpuid serialize %d avx-ne-convert %d\n", ser, nec);
    if (ser) { __asm__ volatile(".byte 0x0f, 0x01, 0xe8"); printf("serialize ran\n"); }
    if (nec) {
        __attribute__((aligned(32))) float in[8] = {1.0f, 1.00390625f, 1.01171875f, -3.14159f, 1e-40f, 3.4e38f, 0.0f, -0.0f};
        uint32_t qnan = 0x7fa00001; memcpy(&in[6], &qnan, 4);
        __attribute__((aligned(32))) uint16_t out[8];
        // vcvtneps2bf16 xmm0, ymmword [rcx]  (VEX.256.F3.0F38 72 /r)
        __asm__ volatile("vmovups (%0), %%ymm1\n\t.byte 0xc4,0xe2,0x7e,0x72,0xc1\n\tvmovdqu %%xmm0, (%1)\n\tvzeroupper"
                         :: "r"(in), "r"(out) : "xmm0", "xmm1", "memory");
        for (int i = 0; i < 8; i++) {
            uint16_t want = bf16_ref(in[i]);
            if (out[i] != want) fails++;
            printf("vcvtneps2bf16[%d] %04x want %04x %s\n", i, out[i], want, out[i] == want ? "OK" : "DIFF");
        }
        // vbcstnebf162ps ymm0, [rcx] (VEX.256.F3.0F38 B1 /r)
        __attribute__((aligned(32))) float outf[8];
        uint16_t b = 0x4049;
        __asm__ volatile(".byte 0xc4,0xe2,0x7e,0xb1,0x01\n\tvmovups %%ymm0, (%1)\n\tvzeroupper" :: "c"(&b), "r"(outf) : "xmm0", "memory");
        int ok = 1; for (int i = 0; i < 8; i++) ok &= outf[i] == from_bf16(b);
        if (!ok) fails++;
        printf("vbcstnebf162ps %f %s\n", outf[0], ok ? "OK" : "DIFF");
        // vcvtneebf162ps ymm0, [rcx] (VEX.256.F3.0F38 B0) even elements; vcvtneobf162ps (F2) odd elements
        __attribute__((aligned(32))) uint16_t src[16];
        for (int i = 0; i < 16; i++) src[i] = (uint16_t)(0x3f80 + i * 3);
        __asm__ volatile(".byte 0xc4,0xe2,0x7e,0xb0,0x01\n\tvmovups %%ymm0, (%1)\n\tvzeroupper" :: "c"(src), "r"(outf) : "xmm0", "memory");
        ok = 1; for (int i = 0; i < 8; i++) ok &= outf[i] == from_bf16(src[2 * i]);
        if (!ok) fails++;
        printf("vcvtneebf162ps %s\n", ok ? "OK" : "DIFF");
        __asm__ volatile(".byte 0xc4,0xe2,0x7f,0xb0,0x01\n\tvmovups %%ymm0, (%1)\n\tvzeroupper" :: "c"(src), "r"(outf) : "xmm0", "memory");
        ok = 1; for (int i = 0; i < 8; i++) ok &= outf[i] == from_bf16(src[2 * i + 1]);
        if (!ok) fails++;
        printf("vcvtneobf162ps %s\n", ok ? "OK" : "DIFF");
        // fp16: vbcstnesh2ps (66 B1), vcvtneeph2ps (66 B0), vcvtneoph2ps (none B0)
        uint16_t h[16]; for (int i = 0; i < 16; i++) h[i] = (uint16_t)(0x3c00 + i * 0x40);
        __asm__ volatile(".byte 0xc4,0xe2,0x7d,0xb1,0x01\n\tvmovups %%ymm0, (%1)\n\tvzeroupper" :: "c"(h), "r"(outf) : "xmm0", "memory");
        ok = 1; for (int i = 0; i < 8; i++) ok &= outf[i] == 1.0f;
        if (!ok) fails++;
        printf("vbcstnesh2ps %f %s\n", outf[0], ok ? "OK" : "DIFF");
        __asm__ volatile(".byte 0xc4,0xe2,0x7d,0xb0,0x01\n\tvmovups %%ymm0, (%1)\n\tvzeroupper" :: "c"(h), "r"(outf) : "xmm0", "memory");
        ok = 1; for (int i = 0; i < 8; i++) ok &= outf[i] == _cvtsh_ss(h[2 * i]);
        if (!ok) fails++;
        printf("vcvtneeph2ps %s\n", ok ? "OK" : "DIFF");
        __asm__ volatile(".byte 0xc4,0xe2,0x7c,0xb0,0x01\n\tvmovups %%ymm0, (%1)\n\tvzeroupper" :: "c"(h), "r"(outf) : "xmm0", "memory");
        ok = 1; for (int i = 0; i < 8; i++) ok &= outf[i] == _cvtsh_ss(h[2 * i + 1]);
        if (!ok) fails++;
        printf("vcvtneoph2ps %s\n", ok ? "OK" : "DIFF");
    }
    printf("cpuidTruth: %d differences\n", fails);
    return 0;
}
