// SPDX-License-Identifier: MIT
#define _WIN32_WINNT 0x0A00 /* IsWow64Process2 */
#include <stdio.h>
#include <windows.h>
int main(void)
{
   SYSTEM_INFO si;
   USHORT process, native;
   GetNativeSystemInfo(&si);
   IsWow64Process2(GetCurrentProcess(), &process, &native);
   printf("hello from %s (process machine 0x%x, native 0x%x, page %lu)\n",
          sizeof(void *) == 8 ? "64-bit" : "32-bit", process, native, si.dwPageSize);
   return 0;
}
