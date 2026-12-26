#pragma once

// AOT bootstrap entry. The `culebra build` driver emits an IR `int
// main(int, char**)` that immediately calls into this function with
// the program's `__culebra_main` as `main_fn`. We do here exactly what
// `JIT::exec` does in-process (argv seeding, exception coalescing) so
// that AOT-built binaries and `culebra --jit` behave the same.
//
// This header is included from `src/runtime/culebra_rt.cc`, which is
// what forces the symbol to be emitted into `libculebra_rt.a`. Other
// TUs are free to include it too; the inline + COMDAT semantics keep
// the archive copy authoritative when linking AOT-emitted objects.

#ifdef CULEBRA_JIT_ENABLED

#include <base/exit_hooks.h>
#include <base/root_guard.h>
#include <rt/rt.h>

#include <cstdio>
#include <exception>
#include <stdexcept>

extern "C" CULEBRA_RT_KEEP CULEBRA_RT_INLINE int culebra_aot_bootstrap(
    int argc, char** argv, void (*main_fn)()) {
  // Skip argv[0] (program name) so `Sys.argv` matches the
  // `culebra --jit script.cul -- a b c` convention where the holder
  // is populated with only the user-supplied args.
  auto& argv_holder = culebra::sys_argv();
  argv_holder.clear();
  if (argc > 1) {
    argv_holder.reserve(static_cast<size_t>(argc - 1));
    for (int i = 1; i < argc; ++i) {
      argv_holder.emplace_back(argv[i] ? argv[i] : "");
    }
  }

  // UTF-8 paths and console output and cooperative Ctrl+C, same as the CLI:
  // the program's loop safepoints and (if it runs the interpreter) statement
  // poll observe the flag.
  culebra::leave_own_console();
  culebra::install_utf8_locale();
  culebra::install_console_utf8();
  culebra::install_sigint_handler();

  // Stop any isolate and close any watch the program left running, on every
  // exit path — the AOT twin of the script lanes' ScriptTeardownGuard (which
  // lives in vm/, out of this layer's reach). A top-level
  // `let w = FS.watch(...)` never runs its drop (docs/language.md), so without
  // this its OS notification thread would live into process teardown, and the
  // three backends would differ in when the watch, or the isolate, stops.
  struct ScriptTeardownGuard {
    ~ScriptTeardownGuard() {
      if (auto* join_all = culebra::isolate_teardown_join_hook.load()) join_all();
      culebra::fswatch::fs_watch_close_all();
    }
  };

  // The top-level defers an uncaught exit skipped run before the report, as
  // in JIT::exec.
  auto drain_defers = [] {
    try {
      culebra_runtime_defer_run_to(0);
    } catch (...) {
      // interrupt: a press inside a defer is dropped; the process is already
      // exiting on the error that started the drain, as JIT::exec's does.
      // thrown value: dropped for the same reason. The report that follows is
      // of the error the drain started on.
    }
  };
  // An uncaught exit's report comes out once the guard has run, as the script
  // lanes print theirs after their guard's scope has unwound: what a stopped
  // isolate prints comes before it on every engine. An exception that is not
  // culebra's ends the process at the root, as from the CLI's main.
  using Report = std::optional<culebra::UncaughtReport>;
  auto run_main = [&]() -> Report {
    try {
      main_fn();
    } catch (const CulebraException& e) {
      // Format first, then consume the carrier's reference (the payload's
      // final +1). The shared formatter is what keeps this identical to
      // `JIT::exec` and the VM's boundary.
      auto s = format_uncaught_throw(e);
      culebra_runtime_consume_throw(e);
      drain_defers();
      return culebra::uncaught_report(std::move(s));
    } catch (const culebra::Interrupted& e) {
      culebra_runtime_release_passed_error();
      drain_defers();
      return culebra::uncaught_report(e);
    } catch (culebra::CulebraError& e) {
      culebra_runtime_release_passed_error();
      drain_defers();
      // Backfill a positionless runtime error from the published op position
      // (JIT::exec does the same before main.cc reports it).
      _jit_backfill_op_pos(e);
      return culebra::uncaught_report(e);
    } catch (const std::exception& e) {
      return culebra::uncaught_report(e);
    }
    return std::nullopt;
  };
  auto uncaught = culebra::run_root([&]() -> Report {
    ScriptTeardownGuard script_teardown_guard;
    Report report = run_main();
    // Sys.on_uncaught's function is told while the program can still run.
    if (report) culebra_runtime_tell_uncaught(report->line);
    return report;
  });
  if (uncaught) std::fprintf(stderr, "%s\n", uncaught->line.c_str());
  culebra::run_exit_hooks();
  return uncaught ? uncaught->status : 0;
}

#endif  // CULEBRA_JIT_ENABLED
