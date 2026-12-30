// SPDX-License-Identifier: MIT
// Prints whether d3d12.dll and dxgi.dll load natively or as Wine builtins; "spawn <exe>" also runs another program.
#include <windows.h>
#include <stdio.h>
#include <string.h>
static const char *kind(const char *dll) {
   HMODULE m = LoadLibraryA(dll);
   if (!m) return "missing";
   return memcmp((char *)m + 0x40, "Wine builtin DLL", 16) ? "native" : "builtin";
}
int main(int argc, char **argv) {
   char self[MAX_PATH]; GetModuleFileNameA(NULL, self, MAX_PATH);
   printf("%s: d3d12=%s dxgi=%s\n", strrchr(self, '\\') + 1, kind("d3d12.dll"), kind("dxgi.dll"));
   fflush(stdout);
   for (int i = 1; i + 1 < argc; i += 2) if (!strcmp(argv[i], "spawn")) {
      STARTUPINFOA si = {sizeof si}; PROCESS_INFORMATION pi;
      if (CreateProcessA(argv[i + 1], NULL, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) WaitForSingleObject(pi.hProcess, 60000);
      else printf("spawn %s failed %lu\n", argv[i + 1], GetLastError());
   }
   return 0;
}
