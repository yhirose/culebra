// The resources `culebra build` links into a Windows executable: an icon
// (--icon) and what keeps a double click from opening a console window
// (--no-console). Written as a .res, the form lld's COFF driver takes beside
// the objects, so no resource compiler is needed.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "base/shared.h"

namespace culebra::win_resource {

// Windows 11 24H2 on makes no console for a console program whose manifest
// says this, unless it is started from one; an older Windows ignores it.
constexpr std::string_view kNoConsoleManifest =
    R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <application>
    <windowsSettings>
      <consoleAllocationPolicy xmlns="http://schemas.microsoft.com/SMI/2024/WindowsSettings">detached</consoleAllocationPolicy>
    </windowsSettings>
  </application>
</assembly>
)";

class Res {
 public:
  Res() { add(0, 0, {}, 0, 0); }  // the empty entry every .res starts with

  // `ico` is a whole .ico file. False, with why, when it is not one.
  bool icon(std::string_view ico, std::string& err) {
    constexpr size_t kHead = 6, kEntry = 16;
    auto bad = [&](const char* why) { err = why; return false; };
    if (ico.size() < kHead || u16_at(ico, 0) != 0 || u16_at(ico, 2) != 1)
      return bad("not a .ico file");
    size_t n = u16_at(ico, 4);
    if (n == 0 || ico.size() < kHead + n * kEntry)
      return bad("a .ico file with no images, or cut short");
    // The group is the file's directory with each image's offset replaced by
    // the id of the RT_ICON that holds it.
    std::string group(ico.substr(0, kHead));
    for (size_t i = 0; i < n; i++) {
      auto entry = ico.substr(kHead + i * kEntry, kEntry);
      size_t size = u32_at(entry, 8), at = u32_at(entry, 12);
      if (at > ico.size() || size > ico.size() - at)
        return bad("a .ico file cut short");
      auto id = static_cast<uint16_t>(i + 1);
      add(kIcon, id, ico.substr(at, size), kNeutral, kMoveable);
      group.append(entry.substr(0, 12));
      put16(group, id);
    }
    add(kGroupIcon, 1, group, kNeutral, kMoveable);
    return true;
  }

  void no_console() {
    add(kManifest, 1, kNoConsoleManifest, kEnglishUS, kMoveable);
    add(kRcData, kNoConsoleResource, "1", kNeutral, kMoveable);
  }

  const std::string& bytes() const { return out_; }

 private:
  static constexpr uint16_t kIcon = 3, kRcData = 10, kGroupIcon = 14, kManifest = 24;
  static constexpr uint16_t kNeutral = 0, kEnglishUS = 0x409;
  static constexpr uint16_t kMoveable = 0x1030;  // what rc.exe marks them

  static uint16_t u16_at(std::string_view s, size_t i) {
    return static_cast<uint16_t>(static_cast<uint8_t>(s[i]) |
                                 static_cast<uint8_t>(s[i + 1]) << 8);
  }
  static uint32_t u32_at(std::string_view s, size_t i) {
    return u16_at(s, i) | static_cast<uint32_t>(u16_at(s, i + 2)) << 16;
  }
  static void put16(std::string& s, uint16_t v) {
    s.push_back(static_cast<char>(v & 0xff));
    s.push_back(static_cast<char>(v >> 8));
  }
  static void put32(std::string& s, uint32_t v) {
    put16(s, static_cast<uint16_t>(v & 0xffff));
    put16(s, static_cast<uint16_t>(v >> 16));
  }

  void add(uint16_t type, uint16_t name, std::string_view data, uint16_t lang,
           uint16_t flags) {
    put32(out_, static_cast<uint32_t>(data.size()));
    put32(out_, 32);  // this header, its type and name both numbers
    put16(out_, 0xffff);
    put16(out_, type);
    put16(out_, 0xffff);
    put16(out_, name);
    put32(out_, 0);  // data version
    put16(out_, flags);
    put16(out_, lang);
    put32(out_, 0);  // version
    put32(out_, 0);  // characteristics
    out_.append(data);
    while (out_.size() % 4) out_.push_back('\0');
  }

  std::string out_;
};

}  // namespace culebra::win_resource
