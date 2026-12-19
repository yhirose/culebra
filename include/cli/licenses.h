#pragma once

#include <cstddef>
#include <ostream>
#include <string_view>

// The notices the third-party code in this binary asks to be handed on with
// it: cmake/licenses.cmake's, embedded by gen_licenses.cmake. `culebra licenses` prints them
// all; `culebra build --licenses` writes those of the program it made.
namespace culebra::licenses {

struct Component {
  const char* name;      // "SDL"
  const char* license;   // "Zlib"
  const char* carriers;  // "core", "compiler" or feature axes: "Scene,Canvas"
  const char* text;
};

extern const Component kComponents[];
extern const size_t kComponentCount;

// Print each component `carried(carrier)` holds for, by any of its carriers.
template <typename F>
void print(std::ostream& os, F carried) {
  const std::string_view rule =
      "================================================================\n";
  bool any = false;
  for (size_t i = 0; i < kComponentCount; i++) {
    const auto& c = kComponents[i];
    // Every carrier is asked, not the first that holds: a caller's check of
    // the names sees them all.
    bool mine = false;
    for (std::string_view rest = c.carriers; !rest.empty();) {
      auto n = rest.find(',');
      if (carried(rest.substr(0, n))) mine = true;
      rest = n == std::string_view::npos ? "" : rest.substr(n + 1);
    }
    if (!mine) continue;
    if (any) os << "\n";
    any = true;
    os << rule << c.name << " (" << c.license << ")\n" << rule << "\n"
       << c.text << "\n";
  }
}

}  // namespace culebra::licenses
