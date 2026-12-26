// The per-user directories the system sets aside for programs. Empty where
// the environment names none: the caller goes without rather than write into
// whatever directory the user happens to be in.
#pragma once

#include <cstdlib>
#include <filesystem>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace culebra {

inline std::filesystem::path env_path(const char* name) {
  const char* v = std::getenv(name);
  return v ? std::filesystem::path(v) : std::filesystem::path();
}

#ifdef _WIN32
// %LOCALAPPDATA% is the per-user, non-roaming place Windows keeps things a
// program installed for itself: no elevation, no registry, and deleting it
// undoes the install completely.
inline std::filesystem::path local_app_data() {
  if (auto p = env_path("LOCALAPPDATA"); !p.empty()) return p;
  if (auto p = env_path("USERPROFILE"); !p.empty())
    return p / "AppData" / "Local";
  return {};
}
#endif

// Where a program keeps what it can make again.
inline std::filesystem::path user_cache_dir() {
#ifdef _WIN32
  return local_app_data();
#else
#ifndef __APPLE__
  // The XDG spec has a relative path ignored.
  if (auto p = env_path("XDG_CACHE_HOME"); p.is_absolute()) return p;
#endif
  auto home = env_path("HOME");
  if (!home.is_absolute()) return {};
#ifdef __APPLE__
  return home / "Library" / "Caches";
#else
  return home / ".cache";
#endif
#endif
}

// Make `dir` if need be, and answer whether what is in it can only have been
// put there by this user: theirs, and closed to other writers. Under `sudo`
// with HOME kept it is not, and root must not run what a user could write.
// Windows' per-user directories are closed to others as they come.
inline bool make_private_dir(const std::filesystem::path& dir) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) return false;
#ifndef _WIN32
  struct stat st;
  if (::stat(dir.c_str(), &st) != 0 || st.st_uid != ::geteuid()) return false;
  // A umask that leaves the group its write bit is no one's decision to share
  // this directory.
  if (st.st_mode & (S_IWGRP | S_IWOTH))
    return ::chmod(dir.c_str(), S_IRWXU) == 0;
#endif
  return true;
}

}  // namespace culebra
