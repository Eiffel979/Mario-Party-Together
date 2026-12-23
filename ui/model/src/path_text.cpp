#include "mpt/ui/model/path_text.h"

#include <cstddef>

#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

constexpr const char* kReplacement = "\xEF\xBF\xBD";

// `text` with U+FFFD for each byte that is not part of valid UTF-8. `valid`: there was none.
std::string repaired(std::string_view text, bool& valid) {
  std::string out;
  valid = true;
  for (std::size_t i = 0; i < text.size();) {
    const Utf8Char c = utf8_at(text, i);
    if (c.valid) {
      out += text.substr(i, c.size);
    } else {
      out += kReplacement;
      valid = false;
    }
    i += c.size;
  }
  return out;
}

std::string convert(const std::filesystem::path& path, bool& valid) {
#ifdef _WIN32
  const std::wstring& wide = path.native();
  std::string out;
  valid = true;
  for (std::size_t i = 0; i < wide.size(); ++i) {
    char32_t c = wide[i];
    if (c >= 0xD800 && c < 0xE000) {
      const char32_t next = i + 1 < wide.size() ? wide[i + 1] : 0;
      if (c >= 0xDC00 || next < 0xDC00 || next >= 0xE000) {
        out += kReplacement;
        valid = false;
        continue;
      }
      c = 0x10000 + ((c - 0xD800) << 10) + (next - 0xDC00);
      ++i;
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += {static_cast<char>(0xC0 | (c >> 6)), static_cast<char>(0x80 | (c & 0x3F))};
    } else if (c < 0x10000) {
      out += {static_cast<char>(0xE0 | (c >> 12)), static_cast<char>(0x80 | ((c >> 6) & 0x3F)), static_cast<char>(0x80 | (c & 0x3F))};
    } else {
      out += {static_cast<char>(0xF0 | (c >> 18)), static_cast<char>(0x80 | ((c >> 12) & 0x3F)),
              static_cast<char>(0x80 | ((c >> 6) & 0x3F)), static_cast<char>(0x80 | (c & 0x3F))};
    }
  }
  return out;
#else
  return repaired(path.native(), valid);
#endif
}

}  // namespace

std::optional<std::string> path_text(const std::filesystem::path& path) {
  bool valid = false;
  std::string text = convert(path, valid);
  if (!valid) return std::nullopt;
  return text;
}

std::string to_utf8(const std::filesystem::path& path) {
  bool valid = false;
  return convert(path, valid);
}

std::filesystem::path from_utf8(const std::string& text) {
#ifdef _WIN32
  bool valid = false;
  const std::string clean = repaired(text, valid);
  return std::filesystem::path(std::u8string(clean.begin(), clean.end()));
#else
  return std::filesystem::path(text);
#endif
}

}  // namespace mpt::ui
