// Smoke test: threads that all give the heap back at once, as concurrent
// JIT compiles do. It bites where another allocator replaces malloc, so under
// `just asan`: there glibc's own heap is still not set up when the first
// malloc_trim comes. That happens once per process, hence a child per try.

#include <base/os_compat.h>

#if defined(__GLIBC__)
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>
#endif

// Unity-TU entry (smoke_suite.cc): the named namespace keeps
// this file's internals from colliding with the other smokes.
namespace heap_release_smoke_ns {

#if defined(__GLIBC__)
namespace {

constexpr int kTries = 50;
constexpr int kThreads = 8;

void release_together() {
  std::atomic<int> ready{0};
  std::vector<std::thread> ts;
  for (int i = 0; i < kThreads; ++i) {
    ts.emplace_back([&ready] {
      ++ready;
      while (ready.load() < kThreads) std::this_thread::yield();
      culebra::os_release_free_heap();
    });
  }
  for (auto& t : ts) t.join();
}

}  // namespace

int run() {
  for (int i = 0; i < kTries; ++i) {
    pid_t pid = fork();
    if (pid == 0) {
      release_together();
      _exit(0);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
      std::fprintf(stderr, "heap_release: try %d failed (status %d)\n", i,
                   status);
      return 1;
    }
  }
  return 0;
}
#else
int run() { return 0; }
#endif

}  // namespace heap_release_smoke_ns
