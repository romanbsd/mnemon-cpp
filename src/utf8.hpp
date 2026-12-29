#pragma once

#include <cstddef>
#include <string>

namespace mnemon {

// Count Unicode codepoints in a UTF-8 string.
inline size_t utf8_len(const std::string& s) {
  size_t n = 0;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t adv = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
    i += adv;
    ++n;
  }
  return n;
}

// Byte-prefix covering the first `count` codepoints (never splits a codepoint).
inline std::string utf8_prefix(const std::string& s, size_t count) {
  size_t i = 0, n = 0;
  while (i < s.size() && n < count) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t adv = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
    i += adv;
    ++n;
  }
  return s.substr(0, i);
}

} // namespace mnemon
