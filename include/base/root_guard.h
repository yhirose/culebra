#pragma once

// The roots of the process: where it, or a thread of its own, starts running
// culebra code. Each root names what culebra throws (an error, a thrown value,
// an interrupt) and answers for it; what is left is an exception that is not
// culebra's at all — a C++ exception a native or a host function let out, an
// Objective-C NSException from a system framework — and that one ends the
// process the same way from every root, on every engine: the scopes it
// unwound through ran their defers, one line on stderr names it, and the
// process aborts (docs/language.md, "Runtime errors").
//
// Without a handler at the root, what a foreign exception did depended on the
// engine: the executor's frames re-raised it into std::terminate, while the
// JIT's cleanup pads, finding nothing above them, fell off the end of their
// re-raise. Rust's runtime holds the same line: `lang_start` and
// `thread::spawn` run user code under `catch_unwind`.
//
// tools/checks/check_root_guard.sh keeps every root on run_root.

#include <base/stdout_capture.h>  // flush_own_output

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <typeinfo>
#include <utility>

#include <cxxabi.h>
#if defined(__APPLE__)
#include <dlfcn.h>
#endif

namespace culebra {

namespace _root_guard {

inline std::string demangled(const char* name) {
  int status = 0;
  char* d = abi::__cxa_demangle(name, nullptr, nullptr, &status);
  std::string out = status == 0 && d ? d : name;
  std::free(d);
  return out;
}

#if defined(__APPLE__)
// An Objective-C exception rides the C++ unwinder with a type_info named after
// the thrown object's class, and the object itself as the first word of the
// exception (objc_exception_throw lays it out so). The runtime is reached by
// name (dlsym): nothing here links libobjc, and a process without it loaded
// has no Objective-C exception to describe.
inline std::string objc_detail(const std::type_info& type) {
  using Fn = void* (*)(const char*);
  auto lookup = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "objc_lookUpClass"));
  auto sel = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "sel_registerName"));
  auto responds = reinterpret_cast<bool (*)(void*, void*)>(
      dlsym(RTLD_DEFAULT, "class_respondsToSelector"));
  auto class_of = reinterpret_cast<void* (*)(void*)>(
      dlsym(RTLD_DEFAULT, "object_getClass"));
  void* send = dlsym(RTLD_DEFAULT, "objc_msgSend");
  // A C++ type's name is mangled, so it never names an Objective-C class.
  if (!lookup || !sel || !responds || !class_of || !send ||
      !lookup(type.name()))
    return {};
  void* exc = abi::__cxa_current_primary_exception();
  if (!exc) return {};
  void* obj = *static_cast<void**>(exc);
  abi::__cxa_decrement_exception_refcount(exc);
  // `name` and `reason` are NSException's; `@throw` takes any object.
  auto text = [&](const char* message) -> std::string {
    void* s = sel(message);
    if (!obj || !responds(class_of(obj), s)) return {};
    void* str = reinterpret_cast<void* (*)(void*, void*)>(send)(obj, s);
    if (!str) return {};
    auto c = reinterpret_cast<const char* (*)(void*, void*)>(send)(
        str, sel("UTF8String"));
    return c ? c : "";
  };
  std::string name = text("name"), reason = text("reason");
  if (name.empty() && reason.empty()) return {};
  return name + ": " + reason;
}
#endif

}  // namespace _root_guard

// The exception being handled, as the line the process ends on names it: its
// type, then what it says where it says something — a std::exception's what(),
// an NSException's name and reason. Called inside a catch.
inline std::string describe_current_exception() {
  const std::type_info* type = abi::__cxa_current_exception_type();
  std::string out = type ? _root_guard::demangled(type->name()) : "unknown";
  try {
    throw;
  } catch (const std::exception& e) {
    return out + ": " + e.what();
  } catch (...) {
    // Not a std::exception: the type is all C++ can say of it.
    // interrupt: looked at, not stopped: the root's own catch holds the
    // exception and ends the process on it.
    // thrown value: the same.
  }
#if defined(__APPLE__)
  if (type)
    if (auto detail = _root_guard::objc_detail(*type); !detail.empty())
      return out + ": " + detail;
#endif
  return out;
}

// Run a root's body. Whatever the body's own handlers leave uncaught ends the
// process: what the program printed goes out, then the one line, then SIGABRT
// (status 134 from a POSIX shell). Except a forced unwind: glibc cancels a
// thread by unwinding it, and a handler that ends that unwind aborts the
// process with "exception not rethrown".
template <class Body>
decltype(auto) run_root(Body&& body) {
  try {
    return std::forward<Body>(body)();
  }
#if defined(__GLIBCXX__)
  catch (abi::__forced_unwind&) {
    throw;
  }
#endif
  catch (...) {
    flush_own_output();
    std::fprintf(stderr, "uncaught foreign exception: %s\n",
                 describe_current_exception().c_str());
    std::fflush(stderr);
    std::abort();
  }
}

}  // namespace culebra
