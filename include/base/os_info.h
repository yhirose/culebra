// The operating system this program runs on, for Sys.os().
#pragma once

#include <string>

#include <base/os_compat.h>  // <windows.h> (guarded)

#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <sys/utsname.h>
#endif

namespace culebra {

// `name` and `arch` are what this executable was built for, named as the
// release downloads name them. `version` is asked of the system, "" where it
// does not say: macOS's product version, Linux's kernel release, Windows'
// major.minor.build.
struct OsInfo {
  std::string name, version, arch;
};

inline OsInfo os_info() {
  OsInfo os;
#if defined(__EMSCRIPTEN__)
  os.name = "wasm";
#elif defined(_WIN32)
  os.name = "windows";
  // Not GetVersionEx, which answers for the version the executable's manifest
  // names.
  using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
  OSVERSIONINFOW v{};
  v.dwOSVersionInfoSize = sizeof(v);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  auto get = ntdll ? reinterpret_cast<Fn>(reinterpret_cast<void*>(
                         GetProcAddress(ntdll, "RtlGetVersion")))
                   : nullptr;
  if (get && get(&v) == 0)
    os.version = std::to_string(v.dwMajorVersion) + "." +
                 std::to_string(v.dwMinorVersion) + "." +
                 std::to_string(v.dwBuildNumber);
#elif defined(__APPLE__)
  os.name = "macos";
  char text[64];
  size_t size = sizeof(text);
  if (sysctlbyname("kern.osproductversion", text, &size, nullptr, 0) == 0 &&
      size > 0)
    os.version.assign(text, size - 1);  // less its NUL
#else
  os.name = "linux";
  utsname u{};
  if (uname(&u) == 0) os.version = u.release;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
  os.arch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  os.arch = "x64";
#elif defined(__wasm__)
  os.arch = "wasm32";
#endif
  return os;
}

}  // namespace culebra
