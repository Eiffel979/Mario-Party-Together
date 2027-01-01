#pragma once

// A one-line text field with an on-screen keyboard, so a controller can name a ruleset.
// The physical keyboard types into the same text. Plain C++: no RmlUi, no SDL.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace mpt::ui {

// The character that starts at `at`. One that is not valid UTF-8 has size 1.
struct Utf8Char {
  char32_t code = 0;
  std::size_t size = 1;
  bool valid = false;
};
Utf8Char utf8_at(std::string_view text, std::size_t at);

// Text of unknown origin on one line, as a player may see it: control, direction and line
// separator characters, blanks of every kind and broken UTF-8 become single spaces, characters
// without a shape of their own go, and after `max_chars` characters it ends in "...". Empty
// when there is nothing to see.
std::string one_line(std::string_view text, std::size_t max_chars);

// Characters (code points) in a UTF-8 text, and the start of it that holds at most `max`.
std::size_t utf8_length(std::string_view text);
std::string utf8_prefix(std::string_view text, std::size_t max);
// Without the spaces at both ends.
std::string trimmed(std::string_view text);

class TextEntry {
 public:
  struct Key {
    enum class Kind { character, shift, symbols, space, erase };
    Kind kind = Kind::character;
    std::string label{};
  };

  void open(std::string_view text, std::size_t max_chars);
  const std::string& text() const { return text_; }
  std::size_t length() const { return utf8_length(text_); }
  std::size_t max_chars() const { return max_; }

  // Adds typed text. Control characters are dropped (a ruleset file may not hold them), and
  // what does not fit is left out.
  void insert(std::string_view typed);
  void erase();  // the last character

  // The on-screen keyboard: rows of ten keys, then shift, signs, space and delete.
  static constexpr std::size_t kKeysPerRow = 10;
  std::vector<Key> keys() const;
  bool shifted() const { return shift_; }
  void press(std::size_t key);

 private:
  std::string text_;
  std::size_t max_ = 0;
  bool shift_ = false;
  bool symbols_ = false;
};

}  // namespace mpt::ui
