// SPDX-License-Identifier: MIT
// splitFault: x86-64 Windows test: an 8 byte store that starts in a writable page and ends in a write-protected one must
// raise an access violation whose address is in the protected page (its first byte), leave the bytes in the writable
// page unchanged, and complete once the handler made that page writable. With the store's start reported instead, a
// handler that unprotects the page of the address retries forever.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
static uint8_t *second, *store;
static volatile int faults, wrong; static volatile uint8_t *got;
static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
    EXCEPTION_RECORD *r = e->ExceptionRecord; DWORD old;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    faults++; got = (uint8_t *)r->ExceptionInformation[1];
    if (got != second || r->ExceptionInformation[0] != 1) wrong++;
    if (store[0] != 0x11) wrong += 100;
    VirtualProtect(second, 4096, PAGE_READWRITE, &old);
    return EXCEPTION_CONTINUE_EXECUTION;
}
static int check(const char *name, int page, int alsoRo, int len)
{
    uint8_t *m = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); DWORD old; int ok;
    memset(m, 0x11, 0x10000);
    second = m + (page + 1) * 4096; store = second - len;
    VirtualProtect(second, 4096, PAGE_READONLY, &old);
    if (alsoRo >= 0) VirtualProtect(m + alsoRo * 4096, 4096, PAGE_READONLY, &old);
    faults = wrong = 0; got = NULL;
    __asm__ volatile("movq %1, (%0)" :: "r"(store), "r"(0x2222222222222222ull) : "memory");
    ok = faults == 1 && !wrong && *(uint64_t *)store == 0x2222222222222222ull;
    printf("%-52s faults %d wrong %d reported %+lld from the protected page  %s\n", name, faults, wrong,
           got ? (long long)(got - second) : 0, ok ? "OK" : "FAIL");
    VirtualFree(m, 0, MEM_RELEASE);
    return !ok;
}
int main(void)
{
    int f = 0;
    AddVectoredExceptionHandler(1, veh);
    f += check("within a 16K host page, 1 byte in the first", 0, -1, 1);
    f += check("within a 16K host page, 7 bytes in the first", 1, -1, 7);
    f += check("across host pages, first one all writable", 3, -1, 1);
    f += check("across host pages, first one has a read-only page", 3, 1, 1);
    printf("splitFault: %d failures %s\n", f, f ? "FAIL" : "OK");
    return !!f;
}
