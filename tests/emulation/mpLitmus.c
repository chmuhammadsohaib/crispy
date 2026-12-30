// SPDX-License-Identifier: MIT
// mpLitmus.exe [iterations]: x86 message-passing litmus test for an x86 emulator. One thread writes the payload and then
// a flag; the other reads the flag and then the payload. x86 (TSO) forbids seeing the new flag with an old payload.
// Variants: scalar mov payload, 16-byte SSE payload (movups), rep movsb payload, and a "publish" pattern that writes a
// 256-byte record then a sequence number. Prints violations per variant; 0 everywhere is x86 behaviour.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <emmintrin.h>

static volatile LONG go;
static long iters = 2000000;
typedef struct { __attribute__((aligned(128))) volatile uint64_t data[32]; __attribute__((aligned(128))) volatile uint64_t flag; } Shared;
static Shared *S;
static volatile long violations[4];
static volatile LONG phase;

static void storePayload(int v, uint64_t i) {
  switch (v) {
  case 0: S->data[0] = i; break;
  case 1: { __m128i x = _mm_set1_epi64x((long long)i); _mm_storeu_si128((__m128i *)&S->data[0], x); } break;
  case 2: { uint64_t buf[4] = {i, i, i, i}; void *d = (void *)&S->data[0]; const void *s = buf; size_t n = 32;
            __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory"); } break;
  case 3: for (int k = 0; k < 32; k++) S->data[k] = i; break;
  }
}
static int checkPayload(int v, uint64_t f) {
  switch (v) {
  case 0: return S->data[0] < f;
  case 1: { __m128i x = _mm_loadu_si128((const __m128i *)&S->data[0]); uint64_t a[2]; _mm_storeu_si128((__m128i *)a, x);
            return a[0] < f || a[1] < f; }
  case 2: { uint64_t buf[4]; void *d = buf; const void *s = (const void *)&S->data[0]; size_t n = 32;
            __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
            return buf[0] < f || buf[3] < f; }
  case 3: for (int k = 31; k >= 0; k--) if (S->data[k] < f) return 1; return 0;
  }
  return 0;
}
static DWORD WINAPI writer(void *p) {
  int v = (int)(intptr_t)p;
  while (!go) ;
  for (uint64_t i = 1; i <= (uint64_t)iters; i++) { storePayload(v, i); S->flag = i; }
  return 0;
}
static DWORD WINAPI reader(void *p) {
  int v = (int)(intptr_t)p;
  while (!go) ;
  long bad = 0;
  uint64_t f;
  do { f = S->flag; if (f && checkPayload(v, f)) bad++; } while (f < (uint64_t)iters);
  violations[v] = bad;
  return 0;
}
int main(int argc, char **argv) {
  if (argc > 1) iters = atol(argv[1]);
  const char *names[4] = {"scalar", "sse16", "repmovsb", "record256"};
  S = VirtualAlloc(NULL, sizeof(Shared), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  int total = 0;
  for (int v = 0; v < 4; v++) {
    memset((void *)S, 0, sizeof(*S)); go = 0;
    HANDLE t[2] = {CreateThread(NULL, 0, writer, (void *)(intptr_t)v, 0, NULL), CreateThread(NULL, 0, reader, (void *)(intptr_t)v, 0, NULL)};
    SetThreadAffinityMask(t[0], 1); SetThreadAffinityMask(t[1], 4);
    Sleep(50); go = 1;
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    printf("%-10s iterations %ld violations %ld\n", names[v], iters, violations[v]);
    total += violations[v] != 0;
    CloseHandle(t[0]); CloseHandle(t[1]);
  }
  printf("%s\n", total ? "FAIL (non-x86 ordering seen)" : "PASS (x86 ordering)");
  return total;
}
