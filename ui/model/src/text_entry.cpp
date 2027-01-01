#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

bool starts_character(char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }

constexpr std::string_view kLower = "1234567890qwertyuiopasdfghjkl'zxcvbnm-.!";
constexpr std::string_view kUpper = "1234567890QWERTYUIOPASDFGHJKL\"ZXCVBNM&,?";
// With the other two: every printable ASCII character, for passwords.
constexpr std::string_view kSymbols = "1234567890#$%()*+/:;<=>@[\\]^_`{|}~'\"-.,!";
static_assert(kSymbols.size() == kLower.size());
static_assert(kLower.size() == kUpper.size() && kLower.size() % TextEntry::kKeysPerRow == 0);

enum class Look {
  shown,
  blank,    // a space of some kind
  joined,   // no shape of its own; it may join or vary its neighbours
  control,  // control, text direction, line separator
};

Look look_of(char32_t c) {
  const auto in = [c](char32_t first, char32_t last) { return c >= first && c <= last; };
  if (c < 0x20 || in(0x7F, 0x9F) || c == 0x61C || in(0x200E, 0x200F) || in(0x2028, 0x202E) || in(0x2061, 0x206F) || c == 0xFEFF ||
      in(0xFFF9, 0xFFFB))
    return Look::control;
  if (c == 0xAD || c == 0x34F || in(0x180B, 0x180F) || in(0x200B, 0x200D) || c == 0x2060 || in(0xFE00, 0xFE0F) || in(0xE0000, 0xE0FFF))
    return Look::joined;
  if (c == ' ' || c == 0xA0 || in(0x115F, 0x1160) || c == 0x1680 || in(0x2000, 0x200A) || c == 0x202F || c == 0x205F || c == 0x2800 ||
      c == 0x3000 || c == 0x3164 || c == 0xFFA0)
    return Look::blank;
  return Look::shown;
}

}  // namespace

Utf8Char utf8_at(std::string_view text, std::size_t at) {
  const auto lead = static_cast<unsigned char>(text[at]);
  if (lead < 0x80) return {lead, 1, true};
  const std::size_t size = lead >= 0xC2 && lead < 0xE0 ? 2 : lead >= 0xE0 && lead < 0xF0 ? 3 : lead >= 0xF0 && lead < 0xF5 ? 4 : 0;
  if (size == 0 || at + size > text.size()) return {};
  char32_t c = lead & (0x7Fu >> size);
  for (std::size_t k = 1; k < size; ++k) {
    const auto next = static_cast<unsigned char>(text[at + k]);
    if ((next & 0xC0) != 0x80) return {};
    c = (c << 6) | (next & 0x3Fu);
  }
  if ((size == 3 && c < 0x800) || (size == 4 && (c < 0x10000 || c > 0x10FFFF)) || (c >= 0xD800 && c < 0xE000)) return {};
  return {c, size, true};
}

std::string one_line(std::string_view text, std::size_t max_chars) {
  std::string out;
  std::size_t count = 0;
  bool gap = false;
  for (std::size_t i = 0; i < text.size();) {
    const Utf8Char c = utf8_at(text, i);
    const std::string_view bytes = text.substr(i, c.size);
    i += c.size;
    const Look look = c.valid ? look_of(c.code) : Look::control;
    if (look == Look::joined) continue;
    if (look != Look::shown) {
      gap = !out.empty();
      continue;
    }
    if (count + (gap ? 1 : 0) >= max_chars) return out + "...";
    if (gap) {
      out += ' ';
      ++count;
    }
    gap = false;
    out += bytes;
    ++count;
  }
  return out;
}

std::size_t utf8_length(std::string_view text) {
  std::size_t n = 0;
  for (char c : text) n += starts_character(c) ? 1 : 0;
  return n;
}

std::string utf8_prefix(std::string_view text, std::size_t max) {
  std::size_t n = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (starts_character(text[i]) && n++ == max) return std::string(text.substr(0, i));
  }
  return std::string(text);
}

std::string trimmed(std::string_view text) {
  const std::size_t first = text.find_first_not_of(' ');
  if (first == std::string_view::npos) return {};
  return std::string(text.substr(first, text.find_last_not_of(' ') - first + 1));
}

void TextEntry::open(std::string_view text, std::size_t max_chars) {
  max_ = max_chars;
  shift_ = false;
  symbols_ = false;
  text_.clear();
  insert(text);
}

void TextEntry::insert(std::string_view typed) {
  std::string clean;
  for (std::size_t i = 0; i < typed.size();) {
    const Utf8Char c = utf8_at(typed, i);
    if (c.valid && look_of(c.code) != Look::control) clean += typed.substr(i, c.size);
    i += c.size;
  }
  const std::size_t have = length();
  text_ += utf8_prefix(clean, max_ > have ? max_ - have : 0);
}

void TextEntry::erase() {
  while (!text_.empty()) {
    const char c = text_.back();
    text_.pop_back();
    if (starts_character(c)) return;
  }
}

std::vector<TextEntry::Key> TextEntry::keys() const {
  std::vector<Key> out;
  for (char c : symbols_ ? kSymbols : shift_ ? kUpper : kLower) out.push_back({Key::Kind::character, std::string(1, c)});
  out.push_back({Key::Kind::shift, shift_ && !symbols_ ? "abc" : "ABC"});
  out.push_back({Key::Kind::symbols, symbols_ ? "a-z" : "#+="});
  out.push_back({Key::Kind::space, "Space"});
  out.push_back({Key::Kind::erase, "Delete"});
  return out;
}

void TextEntry::press(std::size_t key) {
  const std::vector<Key> all = keys();
  if (key >= all.size()) return;
  switch (all[key].kind) {
    case Key::Kind::character: insert(all[key].label); break;
    case Key::Kind::shift:
      shift_ = symbols_ || !shift_;
      symbols_ = false;
      break;
    case Key::Kind::symbols: symbols_ = !symbols_; break;
    case Key::Kind::space: insert(" "); break;
    case Key::Kind::erase: erase(); break;
  }
}

}  // namespace mpt::ui
