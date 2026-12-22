#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

bool starts_character(char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }

constexpr std::string_view kLower = "1234567890qwertyuiopasdfghjkl'zxcvbnm-.!";
constexpr std::string_view kUpper = "1234567890QWERTYUIOPASDFGHJKL\"ZXCVBNM&,?";
static_assert(kLower.size() == kUpper.size() && kLower.size() % TextEntry::kKeysPerRow == 0);

}  // namespace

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
  text_.clear();
  insert(text);
}

void TextEntry::insert(std::string_view typed) {
  std::string clean;
  for (char c : typed) {
    const auto u = static_cast<unsigned char>(c);
    if (u >= 0x20 && u != 0x7f) clean += c;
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
  for (char c : shift_ ? kUpper : kLower) out.push_back({Key::Kind::character, std::string(1, c)});
  out.push_back({Key::Kind::shift, shift_ ? "abc" : "ABC"});
  out.push_back({Key::Kind::space, "Space"});
  out.push_back({Key::Kind::erase, "Delete"});
  return out;
}

void TextEntry::press(std::size_t key) {
  const std::vector<Key> all = keys();
  if (key >= all.size()) return;
  switch (all[key].kind) {
    case Key::Kind::character: insert(all[key].label); break;
    case Key::Kind::shift: shift_ = !shift_; break;
    case Key::Kind::space: insert(" "); break;
    case Key::Kind::erase: erase(); break;
  }
}

}  // namespace mpt::ui
