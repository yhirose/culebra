// Unit test for how the process layer (include/stdlib/proc.h) waits on a
// child with no pipe, on POSIX. No interpreter or JIT linkage.
//
// Whether a child is reaped as it exits or on the wait's own limit is not a
// question a clock can answer in a program: a process short of CPU takes
// longer than the 100 ms limit either way. Here the limit is an hour, so a
// wait that slept it out would not come back at all.
//
// Built and run by CTest (see CMakeLists.txt), whose TIMEOUT is the failure.

#include <stdlib/proc.h>

#include <cstdio>
#include <vector>

int main() {
  namespace proc = culebra::proc;
  using proc::Stream;
  std::vector<proc::_detail::Child> running;
  running.push_back(proc::_detail::spawn_child(
      {"true"}, nullptr, nullptr, nullptr, 0, nullptr,
      {Stream::Null, Stream::Null, Stream::Null}));
  if (running[0].done) {
    std::fprintf(stderr, "FAIL: could not spawn `true`\n");
    return 1;
  }
  char buf[256];
  int nap = 1;
  while (!proc::_detail::finished(running[0]))
    if (!proc::_detail::wait_step(running, buf, sizeof(buf),
                                  /*pto=*/3600 * 1000, nap)) {
      std::fprintf(stderr, "FAIL: wait_step gave up\n");
      return 1;
    }
  auto outcome = proc::_detail::reap_child(running[0]);
  if (!outcome.spawned || outcome.result.code != 0) {
    std::fprintf(stderr, "FAIL: `true` exited with %lld\n",
                 static_cast<long long>(outcome.result.code));
    return 1;
  }
  std::puts("proc_test OK");
}
