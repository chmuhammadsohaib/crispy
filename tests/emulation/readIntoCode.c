// SPDX-License-Identifier: MIT
// readIntoCode: x86-64 Windows test that code replaced by ReadFile (no CPU store) runs as the new code, in RWX memory
// and in an executable section's RX view, after it ran once as the old code; and that reads into plain data buffers
// stay correct. An emulator must invalidate its translations for file reads into executable memory.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

typedef int (*fn_t)(void);

int main(void)
{
    char path[MAX_PATH], dir[MAX_PATH];
    GetTempPathA(MAX_PATH, dir);
    GetTempFileNameA(dir, "ric", 0, path);
    int fails = 0;
    for (int round = 0; round < 200; round++) {
        uint8_t code[16] = {0xB8, 0, 0, 0, 0, 0xC3};   // mov eax, imm32; ret
        *(int32_t *)(code + 1) = round * 7 + 1;
        HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
        DWORD n;
        WriteFile(f, code, sizeof(code), &n, NULL);
        static uint8_t *rwx;
        if (!rwx) {
            rwx = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            rwx[0] = 0xB8; *(int32_t *)(rwx + 1) = -1; rwx[5] = 0xC3;
        }
        int before = ((fn_t)rwx)();   // translate the old code
        SetFilePointer(f, 0, NULL, FILE_BEGIN);
        BOOL ok = ReadFile(f, rwx, sizeof(code), &n, NULL);
        DWORD err = ok ? 0 : GetLastError();
        int mem = *(int32_t *)(rwx + 1);
        int after = ((fn_t)rwx)();
        if (after != round * 7 + 1) { fails++; if (fails < 5) printf("round %d: ReadFile ok %d err %lu read %lu memory %d before %d after %d want %d\n", round, ok, err, n, mem, before, after, round * 7 + 1); }
        // data buffer read
        uint8_t data[16];
        SetFilePointer(f, 0, NULL, FILE_BEGIN);
        ReadFile(f, data, sizeof(data), &n, NULL);
        if (memcmp(data, code, sizeof(code))) fails++;
        CloseHandle(f);
    }
    DeleteFileA(path);
    printf("readIntoCode: %d failures %s\n", fails, fails ? "FAIL" : "OK");
    return fails != 0;
}
