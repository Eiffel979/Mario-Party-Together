#pragma once

// A text to type and a question to answer, on the launcher's two screens for them
// (Screen::text_entry and Screen::confirm). Plain C++: no RmlUi, no SDL.

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mpt::ui {

struct TextPrompt {
  std::string title{};
  std::string hint{};  // a line under the field
  std::string text{};  // what the field starts with
  std::size_t max_chars = 0;
  bool secret = false;  // shown as stars
  bool paste = false;   // offers the clipboard
  // Why `typed` can't go into the field, or empty. With it, a text that is too long is refused too, not cut.
  std::function<std::string(std::string_view typed)> refuse{};
  // Takes the text. Why it can't be used, or empty: then the screen is left, and `done` may have
  // opened the next one.
  std::function<std::string(const std::string&)> done{};
  std::function<void()> cancelled{};  // after the screen was left by "back"
};

struct QuestionOption {
  std::string label{};
  std::function<void()> run{};  // after the question was left; empty: nothing
};
struct Question {
  std::string title{};
  std::string text{};
  std::vector<QuestionOption> options{};  // the first has the focus
  std::size_t back = 0;                   // the one that "back" means
};

class Prompts {
 public:
  virtual ~Prompts() = default;
  virtual void prompt(TextPrompt prompt) = 0;
  virtual void question(Question question) = 0;
};

}  // namespace mpt::ui
