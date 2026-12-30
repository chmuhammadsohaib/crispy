// SPDX-License-Identifier: MIT
// A tiny Windows "installer" for Crispy's selftest. Run as crispy-test-installer.exe it copies itself to
// C:\Program Files\Crispy Test App\CrispyTestApp.exe (and unins000.exe) and makes shortcuts through IShellLink, as real
// installers do: "Crispy Test App" in the All Users Start Menu, "Crispy Test App (Desktop)" on the user's Desktop (the
// same program, with arguments, working folder and icon) and "Uninstall Crispy Test App". With "/wait N" it stays
// running N seconds afterwards (a launcher still open while it installs something). Run under any other name (the
// installed copy) it prints a greeting and its arguments.
//   x86_64-w64-mingw32-clang -municode -O2 -o crispy-test-installer.exe test-installer.c -lole32 -luuid
#define COBJMACROS
#include <windows.h>
#include <shlobj.h>
#include <stdio.h>
#include <wchar.h>

static HRESULT shortcut(const wchar_t *lnk, const wchar_t *target, const wchar_t *dir, const wchar_t *args,
                        const wchar_t *icon)
{
   IShellLinkW *link;
   IPersistFile *file;
   HRESULT hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link);
   if (FAILED(hr)) return hr;
   IShellLinkW_SetPath(link, target);
   IShellLinkW_SetWorkingDirectory(link, dir);
   if (args) IShellLinkW_SetArguments(link, args);
   if (icon) IShellLinkW_SetIconLocation(link, icon, 0);
   hr = IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&file);
   if (SUCCEEDED(hr)) {
      hr = IPersistFile_Save(file, lnk, TRUE);
      IPersistFile_Release(file);
   }
   IShellLinkW_Release(link);
   return hr;
}

int wmain(int argc, wchar_t **argv)
{
   wchar_t self[MAX_PATH], dir[MAX_PATH], exe[MAX_PATH], unins[MAX_PATH], lnk[MAX_PATH];
   GetModuleFileNameW(NULL, self, MAX_PATH);
   if (!wcsstr(self, L"crispy-test-installer")) {
      printf("hello from crispy test app");
      for (int i = 1; i < argc; i++) printf(" %ls", argv[i]);
      printf("\n");
      return 0;
   }
   SHGetFolderPathW(NULL, CSIDL_PROGRAM_FILES, NULL, 0, dir);
   wcscat(dir, L"\\Crispy Test App");
   CreateDirectoryW(dir, NULL);
   swprintf(exe, MAX_PATH, L"%ls\\CrispyTestApp.exe", dir);
   swprintf(unins, MAX_PATH, L"%ls\\unins000.exe", dir);
   if (!CopyFileW(self, exe, FALSE) || !CopyFileW(self, unins, FALSE)) {
      printf("copy failed (%lu)\n", GetLastError());
      return 1;
   }
   CoInitialize(NULL);
   SHGetFolderPathW(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, lnk);
   wcscat(lnk, L"\\Crispy Test App.lnk");
   HRESULT hr = shortcut(lnk, exe, dir, NULL, NULL);
   SHGetFolderPathW(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, lnk);
   wcscat(lnk, L"\\Uninstall Crispy Test App.lnk");
   HRESULT hr2 = shortcut(lnk, unins, dir, NULL, NULL);
   SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY, NULL, SHGFP_TYPE_CURRENT, lnk);
   wcscat(lnk, L"\\Crispy Test App (Desktop).lnk");
   HRESULT hr3 = shortcut(lnk, exe, dir, L"--from-shortcut \"two words\"", exe);
   printf("installed %ls (shortcuts %s)\n", exe, SUCCEEDED(hr) && SUCCEEDED(hr2) && SUCCEEDED(hr3) ? "made" : "failed");
   fflush(stdout);
   if (argc > 2 && !wcscmp(argv[1], L"/wait")) Sleep(_wtoi(argv[2]) * 1000);
   return SUCCEEDED(hr) && SUCCEEDED(hr2) && SUCCEEDED(hr3) ? 0 : 1;
}
