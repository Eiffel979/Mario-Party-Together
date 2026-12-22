#pragma once

// The ruleset picker and editor screens (P2-61): RmlUi bindings over ui/model's
// RulesetStore, RulesetEditor and TextEntry. The launcher owns one and passes it the
// events of its screens.
//
// Text from a ruleset file may come from anyone. It reaches a document only through
// {{...}} text bindings, which never parse markup, and through plain_text().

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <RmlUi/Core.h>

#include "mpt/core/title_id.h"
#include "mpt/ui/model/launcher_flow.h"
#include "mpt/ui/model/nav_repeat.h"
#include "mpt/ui/model/ruleset_choice.h"
#include "mpt/ui/model/ruleset_editor.h"
#include "mpt/ui/model/ruleset_store.h"
#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {

// `text` for a {{...}} binding. RmlUi shows bound text without parsing tags, but still turns
// "&lt;" into "<", so an ampersand is escaped to show the text exactly as it is.
Rml::String plain_text(std::string_view text);

class RulesetScreens {
 public:
  RulesetScreens(LauncherFlow& flow, std::filesystem::path folder);

  static bool owns(Screen screen);
  static const char* document_for(Screen screen);  // null for the launcher's own screens

  // The ruleset picked for the next room (P2-60).
  const RulesetChoice& choice() const { return store_; }

  void bind(Rml::DataModelConstructor& constructor);
  void refresh(Rml::DataModelHandle model, const std::vector<TitleId>& installed);

  void open();  // the picker, from the library (or, later, from a room)
  void on_back();
  void on_finish();  // Start or Ctrl+S: save in the editor, done with the minigames
  // Left and right on an editor row change its value. False: move the focus instead.
  bool adjust(Rml::Element* focus, std::int64_t steps);
  void on_text(std::string_view typed);
  void on_erase();
  // A file dropped on the picker. False when the screen does not take files.
  bool on_file(const std::filesystem::path& file);

 private:
  struct Card {
    Rml::String name, description, status, state;
    bool chosen = false, first_own = false, first_builtin = false;
    bool operator==(const Card&) const = default;
  };
  struct Row {
    Rml::String label, value, hint, error, warning;
    bool section = false, disabled = false, adjustable = false, set = false;
    bool operator==(const Row&) const = default;
  };
  struct Option {  // a button of the confirm screen
    std::string label;
    std::function<void()> run;
  };
  struct View {
    std::vector<Card> cards;
    std::vector<Rml::String> new_titles;
    Rml::String notice, message, error;
    Rml::String name, description, status, state, problem;
    std::vector<Rml::String> lines, problems, notes;
    bool builtin = false, readable = false, ready = false, chosen = false;
    Rml::String ed_title, ed_status, ed_note, ed_save;
    std::vector<Rml::String> ed_general;
    std::vector<Row> ed_rows, pool_rows;
    bool ed_bad = false;
    Rml::String pool_error;
    Rml::String text_title, text_value, text_count, text_error;
    std::vector<Rml::String> text_keys;
    Rml::String ask_title, ask_text;
    std::vector<Rml::String> ask_options;
  };

  const RulesetEntry* shown() const { return store_.find(shown_id_); }
  static Row row_of(const EditorRow& row);

  void clear_messages();
  void show_detail(const std::string& id, std::string message);
  void edit(rules::Ruleset ruleset, std::string saved_id);
  void save();
  void save_new();  // asks for the name first
  void ask_text(std::string title, std::string_view text, std::size_t max_chars, std::function<std::string(const std::string&)> done);
  void submit_text();
  void ask(std::string title, std::string text, std::vector<Option> options);
  void answer(std::size_t option);
  void editor_row(std::size_t row);
  void rename_shown();
  void duplicate_shown();
  void delete_shown();

  template <typename T>
  void set(const char* name, T& field, T value) {
    if (field == value) return;
    field = std::move(value);
    model_.DirtyVariable(name);
  }

  LauncherFlow& flow_;
  RulesetStore store_;
  RulesetEditor editor_;
  TextEntry entry_;
  std::string shown_id_;
  std::string message_;
  std::string error_;
  std::string text_title_;
  std::string text_error_;
  // Takes the text; returns why it can't be used, or empty when it moved on.
  std::function<std::string(const std::string&)> text_done_;
  std::string ask_title_;
  std::string ask_text_;
  std::vector<Option> ask_options_;  // the first is the safe one, and what "back" means
  Rml::DataModelHandle model_;
  View view_;
};

}  // namespace mpt::ui
