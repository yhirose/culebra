#pragma once

// What a run read and wrote, for `culebra --record-io=<file>`: every module
// it loaded and every file it read, looked at or changed, across all of its
// isolates (they are threads of this process, each with its own Runtime, so
// the record is process-wide). A build tool that runs a program this way
// learns its inputs and outputs from the run itself, as a compiler's -MD
// depfile tells make what a translation unit included: no list kept by hand.
//
// Each door that touches a file by its path reports it here (io_record), at
// the place it touches it: the module loader, FS, File.open, Dir's live
// directories, Dir.zip, Env.load, Tensor's and Search's files and
// SharedBuffer.file. A child process (Proc.run) is not followed.
//
// The file is written when the process ends (an exit hook): JSON, an object
// of four sorted arrays of absolute paths, symlinks resolved as far as the
// path exists:
//   modules  sources loaded by the entry and its imports
//   read     files whose content was read
//   probed   paths whose existence, kind, size, metadata or listing was asked,
//            but not read (a walk or a glob is listed by the directory it
//            starts in)
//   wrote    paths created, written, removed or renamed (either name)

#include <base/exit_hooks.h>
#include <base/shared.h>  // json_escape

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

namespace culebra {

enum class IoKind { Module, Read, Probe, Write };

namespace _io_record {
inline constexpr const char* kNames[] = {"modules", "read", "probed", "wrote"};

struct State {
  std::atomic<bool> on{false};
  std::mutex mu;
  std::string out;
  std::set<std::string> paths[4];
};
// Never destroyed: an isolate may still report while statics go down.
inline State& state() {
  static State* s = new State;
  return *s;
}

inline void flush() {
  auto& s = state();
  std::lock_guard lock(s.mu);
  std::string json = "{";
  for (int k = 0; k < 4; ++k) {
    json += std::string(k ? ",\n " : "") + "\"" + kNames[k] + "\": [";
    bool first = true;
    for (const auto& p : s.paths[k]) {
      // a file read was looked at too; that says nothing more
      if (k == static_cast<int>(IoKind::Probe) &&
          s.paths[static_cast<int>(IoKind::Read)].contains(p))
        continue;
      json += std::string(first ? "" : ", ") + json_escape(p);
      first = false;
    }
    json += "]";
  }
  json += "}\n";
  std::ofstream f(s.out, std::ios::binary | std::ios::trunc);
  f << json;
}
}  // namespace _io_record

// Starts recording into `out` (an absolute path), written as the process
// ends.
inline void start_io_record(std::string out) {
  auto& s = _io_record::state();
  {
    std::lock_guard lock(s.mu);
    s.out = std::move(out);
  }
  s.on.store(true, std::memory_order_release);
  arm_exit_hook(_io_record::flush);
}

inline bool io_recording() {
  return _io_record::state().on.load(std::memory_order_acquire);
}

// Reports that the run touched `path` (relative to the working directory, or
// absolute) as `kind`. Costs one atomic load when nothing is recorded.
inline void io_record(IoKind kind, std::string_view path) {
  if (!io_recording() || path.empty()) return;
  std::error_code ec;
  auto abs = std::filesystem::weakly_canonical(
      std::filesystem::absolute(std::filesystem::path(path), ec), ec);
  std::string p = ec ? std::string(path) : abs.string();
  auto& s = _io_record::state();
  std::lock_guard lock(s.mu);
  s.paths[static_cast<int>(kind)].insert(std::move(p));
}

}  // namespace culebra
