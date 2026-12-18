// Unit test for what a root says of a foreign exception
// (include/base/root_guard.h): the line the process ends on names the type,
// a std::exception's what(), and, on macOS, an NSException's name and reason.
// The end itself (the abort, the defers before it, every engine and root) is
// tests/uncaught_foreign_test.sh's, which drives the binary.
//
// Built and run by CTest (see CMakeLists.txt).

#include <base/root_guard.h>

#include <cstdio>
#include <stdexcept>
#include <string>

#if defined(__APPLE__)
extern "C" void* objc_getClass(const char*);
extern "C" void* sel_registerName(const char*);
extern "C" void objc_msgSend();
extern "C" void objc_exception_throw(void*);
#endif

struct Foreign {};
namespace host {
struct Error {};
}  // namespace host

namespace {

int failures = 0;

template <class Throw>
void check(Throw&& do_throw, const std::string& want) {
  std::string got;
  try {
    do_throw();
  } catch (...) {
    got = culebra::describe_current_exception();
  }
  if (got == want) return;
  std::printf("FAIL: want \"%s\", got \"%s\"\n", want.c_str(), got.c_str());
  failures++;
}

#if defined(__APPLE__)
void* ns_string(const char* s) {
  return reinterpret_cast<void* (*)(void*, void*, const char*)>(objc_msgSend)(
      objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), s);
}

[[noreturn]] void throw_ns_exception() {
  void* exc = reinterpret_cast<void* (*)(void*, void*, void*, void*, void*)>(
      objc_msgSend)(objc_getClass("NSException"),
                    sel_registerName("exceptionWithName:reason:userInfo:"),
                    ns_string("NSRangeException"),
                    ns_string("index 5 beyond bounds"), nullptr);
  objc_exception_throw(exc);
  __builtin_unreachable();
}
#endif

}  // namespace

int main() {
  check([] { throw Foreign{}; }, "Foreign");
  check([] { throw host::Error{}; }, "host::Error");
  check([] { throw std::runtime_error("boom"); }, "std::runtime_error: boom");
  check([] { throw 7; }, "int");
#if defined(__APPLE__)
  check(throw_ns_exception,
        "NSException: NSRangeException: index 5 beyond bounds");
  // `@throw` takes any object; one with no name or reason is its class alone
  // (a string's is the runtime's own, so only its shape is checked).
  try {
    objc_exception_throw(ns_string("plain"));
  } catch (...) {
    std::string got = culebra::describe_current_exception();
    if (got.empty() || got.find(':') != std::string::npos) {
      std::printf("FAIL: a thrown NSString described as \"%s\"\n", got.c_str());
      failures++;
    }
  }
#endif
  if (failures == 0) std::printf("root_guard_test: all passed\n");
  return failures == 0 ? 0 : 1;
}
