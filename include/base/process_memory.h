// What this process holds of the machine's memory now, for
// Sys.memory_footprint(). It asks the system and nothing else (no collection,
// no allocation): cheap enough for a program drawing frames.
#pragma once

#include <cstdint>

#include <base/os_compat.h>  // <windows.h> (guarded)

#if defined(_WIN32)
#include <psapi.h>  // after <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#endif

namespace culebra {

// In bytes, or -1 where the platform does not say (WASM). macOS: the physical
// footprint, what Activity Monitor shows. Linux: the resident set. Windows:
// the working set.
inline int64_t memory_footprint_bytes() {
#if defined(_WIN32)
  PROCESS_MEMORY_COUNTERS c{};
  if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof(c))) return -1;
  return static_cast<int64_t>(c.WorkingSetSize);
#elif defined(__APPLE__)
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO,
                reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return -1;
  }
  return static_cast<int64_t>(info.phys_footprint);
#else
  // the second field of statm is the resident set, in pages. Read without
  // stdio, whose stream and buffer would be allocated each call.
  const int fd = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  char text[128];
  const ssize_t n = ::read(fd, text, sizeof(text) - 1);
  ::close(fd);
  if (n <= 0) return -1;
  text[n] = '\0';
  char* after_size = nullptr;
  std::strtoll(text, &after_size, 10);
  char* end = nullptr;
  const long long resident = std::strtoll(after_size, &end, 10);
  if (end == after_size) return -1;
  return static_cast<int64_t>(resident) * sysconf(_SC_PAGESIZE);
#endif
}

}  // namespace culebra
