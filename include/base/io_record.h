#pragma once

// What a run read and wrote, for `culebra --record-io=<file>`: every module
// it loaded and every file it read, looked at or changed, across all of its
// isolates (they are threads of this process, each with its own Runtime, so
// the record is process-wide). A build tool that runs a program this way
// learns its inputs and outputs from the run itself, as a compiler's -MD
// depfile tells make what a translation unit included: no list kept by hand.
//
// Each door that opens a file by its path reports it here (io_record), in
// the function that opens it; tools/checks/check_io_record_door.sh holds
// every such function to it. A child process (Proc.run) is not followed.
//
// The file is written when the process ends (an exit hook): JSON, an object
// of four sorted arrays of absolute paths, each with its directory's
// symlinks resolved and its own name kept (a link removed is the link):
//   modules  sources loaded by the entry and its imports
//   read     files whose content was asked for, there or not (one that
//            appears later would change the run)
//   probed   paths whose existence, kind, size, metadata or listing was asked,
//            and not read (a walk or a glob by the directory it starts in)
//   wrote    paths created, written, removed or renamed (either name), or
//            asked to be
// The record says what was touched, not what it means: a path the run wrote
// and read back is in both `wrote` and `read`, whatever the order. Which of
// them are a step's inputs (all but its outputs, as make takes them) is the
// build tool's to say, in one place, not the record's.

#include <base/exit_hooks.h>
#include <base/shared.h>  // json_escape

#include <atomic>
#include <cstdio>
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

inline std::set<std::string>& of(State& s, IoKind k) {
  return s.paths[static_cast<int>(k)];
}

inline void flush() {
  auto& s = state();
  std::lock_guard lock(s.mu);
  std::string json = "{";
  for (int k = 0; k < 4; ++k) {
    json += std::string(k ? ",\n " : "") + "\"" + kNames[k] + "\": [";
    bool first = true;
    for (const auto& p : s.paths[k]) {
      // looking at a file it read says nothing more
      if (k == static_cast<int>(IoKind::Probe) &&
          of(s, IoKind::Read).contains(p))
        continue;
      json += std::string(first ? "" : ", ") + json_escape(p);
      first = false;
    }
    json += "]";
  }
  json += "}\n";
  std::ofstream f(s.out, std::ios::binary | std::ios::trunc);
  f << json;
  f.close();
  if (!f) std::fprintf(stderr, "culebra: --record-io: cannot write '%s'\n",
                       s.out.c_str());
}

// `path` made absolute against the working directory, its directory's
// symlinks resolved before any `..` is taken (as the OS walks it) and its
// own name kept. A path that ends in `.`, `..` or `/` names a directory,
// resolved whole.
inline std::string absolute_of(std::string_view path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path abs = fs::absolute(fs::path(path), ec);
  if (ec) return std::string(path);
  auto name = abs.filename();
  bool dir_named = name.empty() || name == "." || name == "..";
  fs::path at = fs::weakly_canonical(dir_named ? abs : abs.parent_path(), ec);
  if (ec) return abs.lexically_normal().string();
  return (dir_named ? at : at / name).string();
}
}  // namespace _io_record

// Starts recording into `out`, written as the process ends. False, with
// nothing started, when `out` cannot be written: the run would end without
// its record, and the tool that asked for it would not know. The test opens
// it to append, so a record already there stays until the new one is.
inline bool start_io_record(const std::string& out) {
  {
    std::ofstream probe(out, std::ios::binary | std::ios::app);
    if (!probe) return false;
  }
  auto& s = _io_record::state();
  {
    std::lock_guard lock(s.mu);
    s.out = _io_record::absolute_of(out);
  }
  s.on.store(true, std::memory_order_release);
  arm_exit_hook(_io_record::flush);
  return true;
}

inline bool io_recording() {
  return _io_record::state().on.load(std::memory_order_acquire);
}

// Reports that the run touched `path` (relative to the working directory, or
// absolute) as `kind`. Costs one atomic load when nothing is recorded.
inline void io_record(IoKind kind, std::string_view path) {
  if (!io_recording() || path.empty()) return;
  std::string p = _io_record::absolute_of(path);
  auto& s = _io_record::state();
  std::lock_guard lock(s.mu);
  _io_record::of(s, kind).insert(std::move(p));
}

}  // namespace culebra
