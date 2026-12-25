#include "mpt/net/text.h"

#include <algorithm>
#include <array>

namespace mpt::net {

namespace {

struct Range {
  char32_t first, last;
};

#include "unicode_refused.inc"  // server/tools/gen_unicode.py

}  // namespace

std::u32string decodeUtf8(std::string_view s) {
  std::u32string out;
  for (std::size_t i = 0; i < s.size();) {
    const auto b = static_cast<unsigned char>(s[i]);
    const std::size_t len = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
    char32_t cp = len == 1 ? b : static_cast<char32_t>(b & (0x7F >> len));
    for (std::size_t k = 1; k < len && i + k < s.size(); ++k) {
      cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    }
    out += cp;
    i += len;
  }
  return out;
}

bool isRefusedCodePoint(char32_t c) {
  const auto it = std::lower_bound(kRefused.begin(), kRefused.end(), c, [](const Range& r, char32_t x) { return r.last < x; });
  return it != kRefused.end() && it->first <= c;
}

}  // namespace mpt::net
