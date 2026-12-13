#pragma once

// What is left of a stream, whole, as bytes: the one way the runtime and the
// tools read a file or stdin to its end. A stream that can seek (a file) is
// sized first and read in one call; one that cannot (a pipe, stdin) in
// blocks. `std::istreambuf_iterator` reads a byte a call, some ten times
// slower than the OS hands a file over (tools/checks/check_read_rest_door.sh).

#include <istream>
#include <string>

namespace culebra {

// Replace `out` with the rest of `in`, from where it stands to its end; false
// when the stream went bad on the way.
inline bool read_rest(std::istream& in, std::string& out) {
  out.clear();
  const auto here = in.tellg();
  if (here == std::istream::pos_type(-1) || !in.seekg(0, std::ios::end)) {
    in.clear();  // no size to be had (a pipe): read it all in blocks
  } else {
    const auto end = in.tellg();
    in.seekg(here);
    if (end != std::istream::pos_type(-1) && end > here) {
      out.resize(static_cast<std::size_t>(end - here));
      in.read(out.data(), static_cast<std::streamsize>(out.size()));
      out.resize(static_cast<std::size_t>(in.gcount()));
    }
  }
  // what is left past the size (a file that grew), or all of an unsized one
  char block[1 << 16];
  while (in.read(block, sizeof block) || in.gcount() > 0)
    out.append(block, static_cast<std::size_t>(in.gcount()));
  return !in.bad();
}

}  // namespace culebra
