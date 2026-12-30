// SPDX-License-Identifier: MIT
// protectView: x86-64 Windows test of the protection a program sees for its own code pages after running code there.
// An x86 emulator that write-protects code pages to notice self-modifying code changes the protection the program set,
// which VirtualQuery shows unless the emulator hides it; programs may compare it.
//   protectView
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static const char *pname(DWORD p)
{
    switch (p) {
    case PAGE_EXECUTE_READWRITE: return "RWX";
    case PAGE_EXECUTE_READ: return "RX";
    case PAGE_READWRITE: return "RW";
    case PAGE_READONLY: return "R";
    case PAGE_EXECUTE_WRITECOPY: return "WCX";
    default: return "?";
    }
}

typedef int (*fn_t)(void);

int main(void)
{
    static const uint8_t fn[] = {0xB8, 42, 0, 0, 0, 0xC3};
    // 1: RWX allocation, run code in it, query
    uint8_t *p = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    memcpy(p, fn, sizeof(fn));
    MEMORY_BASIC_INFORMATION m;
    VirtualQuery(p, &m, sizeof(m));
    printf("protectView alloc RWX before run: %s (%lx)\n", pname(m.Protect), m.Protect);
    int r = ((fn_t)p)();
    VirtualQuery(p, &m, sizeof(m));
    printf("protectView alloc RWX after run: %s (%lx) region %zu KB, result %d\n", pname(m.Protect), m.Protect, m.RegionSize / 1024, r);
    DWORD old = 0;
    VirtualProtect(p, 0x1000, PAGE_EXECUTE_READ, &old);
    printf("protectView VirtualProtect(RX) returned old %s (%lx)\n", pname(old), old);
    VirtualProtect(p, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    printf("protectView VirtualProtect(RWX) returned old %s (%lx)\n", pname(old), old);
    r = ((fn_t)p)();
    VirtualProtect(p, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    printf("protectView after run, VirtualProtect(RWX) returned old %s (%lx)\n", pname(old), old);
    // 2: image code page made RWX by the program, run code there, query
    uint8_t *img = (uint8_t *)main;
    VirtualProtect((void *)((uintptr_t)img & ~0xfffull), 0x1000, PAGE_EXECUTE_READWRITE, &old);
    VirtualQuery(img, &m, sizeof(m));
    printf("protectView image page set RWX: %s (%lx), old %s\n", pname(m.Protect), m.Protect, pname(old));
    r = ((fn_t)p)();
    VirtualQuery(img, &m, sizeof(m));
    printf("protectView image page after running code on it: %s (%lx)\n", pname(m.Protect), m.Protect);
    return 0;
}
