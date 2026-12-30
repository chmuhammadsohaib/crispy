// SPDX-License-Identifier: MIT
// rxWrite: x86-64 Windows test: after code ran from an RWX page and the page was made PAGE_EXECUTE_READ, a
// write must raise an access violation (write, ExceptionInformation[0] = 1) and leave memory unchanged, each time,
// also after RX -> RWX -> RX changes.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
static uint8_t *page;
static volatile int avs;
static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionInformation[0] == 1 &&
        (uint8_t *)e->ExceptionRecord->ExceptionInformation[1] == page + 100) {
        avs++;
        e->ContextRecord->Rip += 7;   // skip "mov byte ptr [rax+100], 0x55" (c6 40 64 55 = 4 bytes) + padding
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
__attribute__((noinline)) static void poke(uint8_t *p)
{
    __asm__ volatile("mov %0, %%rax\n\t.byte 0xc6, 0x40, 0x64, 0x55\n\tnop\n\tnop\n\tnop" :: "r"(p) : "rax", "memory");
}
int main(void)
{
    page = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    page[0] = 0xB8; *(int32_t *)(page + 1) = 7; page[5] = 0xC3;
    AddVectoredExceptionHandler(1, veh);
    int fails = 0; DWORD old;
    for (int round = 0; round < 50; round++) {
        if (((int (*)(void))page)() != 7) fails++;
        VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old);
        int before = avs;
        poke(page);
        if (avs != before + 1 || page[100] == 0x55) fails++;
        if (((int (*)(void))page)() != 7) fails++;
        VirtualProtect(page, 4096, PAGE_EXECUTE_READWRITE, &old);
        page[100] = 0;
    }
    printf("rxWrite: %d access violations of 50, %d failures %s\n", avs, fails, fails ? "FAIL" : "OK");
    return fails != 0;
}
