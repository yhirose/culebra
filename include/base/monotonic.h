#pragma once

// The process's monotonic clock in seconds since it started, from one origin
// for everything that reads it: Time.monotonic(), Sys.time() and the
// collector's trace (CULEBRA_GC_TRACE), so a program's own timings line up
// with its collections. A header that depends on nothing else of culebra's.

#include <chrono>

namespace culebra {

// Set while the process starts (static initialization), not at a first call.
inline const std::chrono::steady_clock::time_point monotonic_origin =
    std::chrono::steady_clock::now();

inline double monotonic_seconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                       monotonic_origin)
      .count();
}

}  // namespace culebra
