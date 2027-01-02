// EBML headers for tests of the Matroska and WebM sniff.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace grparse_test::ebml {

inline const std::string kMagic("\x1A\x45\xDF\xA3", 4);
inline const std::string kDocType("\x42\x82", 2);
inline const std::string kVoid("\xEC", 1);
inline const std::string kSegment("\x18\x53\x80\x67", 4);

// A size VINT of `width` bytes.
inline std::string size(uint64_t value, size_t width = 1) {
  const uint64_t raw = value | (uint64_t{1} << (7 * width));
  std::string out;
  for (size_t i = width; i-- > 0;) out.push_back(static_cast<char>((raw >> (8 * i)) & 0xFF));
  return out;
}

inline std::string unknown_size(size_t width = 1) {
  return size((uint64_t{1} << (7 * width)) - 1, width);
}

inline std::string element(std::string_view id, std::string_view data, size_t width = 1) {
  return std::string(id) + size(data.size(), width) + std::string(data);
}

inline std::string header(std::string_view children, size_t width = 1) {
  return element(kMagic, children, width);
}

// The layout ffmpeg writes: four version elements ahead of DocType.
inline std::string muxed(std::string_view doctype) {
  const auto byte = [](std::string_view id, char value) {
    return element(id, std::string_view(&value, 1));
  };
  return header(byte("\x42\x86", 1) + byte("\x42\xF7", 1) + byte("\x42\xF2", 4) +
                byte("\x42\xF3", 8) + element(kDocType, doctype) + byte("\x42\x87", 4) +
                byte("\x42\x85", 2)) +
         kSegment + unknown_size(8);
}

}  // namespace grparse_test::ebml
