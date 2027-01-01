#pragma once

// The line of code an error's report shows under the call it was raised in.
// The loader keeps each module's text as it was read, so the line is the one
// that runs, whatever the file holds by then.

#include <base/unicode_str.h>


#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace culebra {

// The byte of `buf` at a node's line and column (1-based, the column in bytes
// as a node counts it), or nullopt past its last line.
inline std::optional<size_t> offset_at(const std::string& buf, size_t line,
                                       size_t column) {
  if (line == 0) return std::nullopt;
  size_t off = 0;
  for (size_t l = 1; l < line; l++) {
    off = buf.find('\n', off);
    if (off == std::string::npos) return std::nullopt;
    off++;
  }
  return std::min(off + std::max<size_t>(column, 1) - 1, buf.size());
}

namespace excerpt_detail {

struct Sources {
  std::mutex mu;
  // By the name a trace gives the file: the last text read under it, and every
  // other a program still holds. With two, a line of it is no longer one line.
  std::unordered_map<std::string,
                     std::vector<std::shared_ptr<const std::string>>>
      by_file;
};
inline Sources& sources() {
  static auto* s = new Sources;
  return *s;
}

// The start of the character `i` falls in.
inline size_t char_start(std::string_view s, size_t i) {
  while (i > 0 && i < s.size() && (s[i] & 0xC0) == 0x80) i--;
  return i;
}

// Blanks as wide as `s` is on a terminal; a tab stays one.
inline std::string blanks(std::string_view s) {
  std::string out;
  while (!s.empty()) {
    const size_t n = std::min(s.find('\t'), s.size());
    out.append(static_cast<size_t>(display_width(s.substr(0, n))), ' ');
    if (n == s.size()) break;
    out += '\t';
    s.remove_prefix(n + 1);
  }
  return out;
}

}  // namespace excerpt_detail

// "\n      3 | code\n        | ^" for a position of `file`, `col` counting
// bytes from 1 as every position does. Empty where the text is not known.
inline std::string source_excerpt(const std::string& file, int64_t line,
                                  int64_t col) {
  using namespace excerpt_detail;
  std::shared_ptr<const std::string> text;
  {
    auto& s = sources();
    std::lock_guard lock(s.mu);
    if (auto it = s.by_file.find(file);
        it != s.by_file.end() && it->second.size() == 1)
      text = it->second.front();
  }
  if (!text || line <= 0) return {};
  const auto start = offset_at(*text, static_cast<size_t>(line), 1);
  if (!start) return {};
  std::string_view code = std::string_view(*text).substr(*start);
  code = code.substr(0, code.find('\n'));
  if (code.find_first_not_of(" \t") == code.npos) return {};  // nothing to see

  const size_t at = char_start(
      code, std::min(static_cast<size_t>(std::max<int64_t>(col, 1) - 1),
                     code.size()));
  // Of a line no terminal shows whole, the part around the position.
  constexpr size_t kLong = 160, kAround = 60;
  size_t from = 0, to = code.size();
  if (code.size() > kLong) {
    if (at > kAround) from = char_start(code, at - kAround);
    if (to - at > kAround) to = char_start(code, at + kAround);
  }
  std::string before(from ? "..." : "");
  before += code.substr(from, at - from);

  auto number = std::to_string(line);
  if (number.size() < 7) number.insert(0, 7 - number.size(), ' ');
  std::string out = "\n" + number + " | " + before;
  out += code.substr(at, to - at);
  if (to < code.size()) out += "...";
  out += "\n" + std::string(number.size(), ' ') + " | " + blanks(before) + "^";
  return out;
}

// Keep `text` as what `file` (a trace's name for it) held when it was read. A
// name in brackets (`(repl)`, `<inline>`) is no file, but whatever was typed.
inline void keep_source(const std::string& file,
                        std::shared_ptr<const std::string> text) {
  if (file.starts_with('(') || file.starts_with('<')) return;
  auto& s = excerpt_detail::sources();
  std::lock_guard lock(s.mu);
  auto& texts = s.by_file[file];
  // The programs of these are gone (an edited file run again), or they are
  // the same text.
  std::erase_if(texts, [&](const auto& t) {
    return t.use_count() == 1 || *t == *text;
  });
  texts.push_back(std::move(text));
  culebra_source_excerpt_hook.store(&source_excerpt,
                                    std::memory_order_relaxed);
}

}  // namespace culebra
