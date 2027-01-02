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
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include <RmlUi/Core.h>

#include "mpt/core/title_id.h"
#include "mpt/ui/model/launcher_flow.h"
#include "mpt/ui/model/nav_repeat.h"
#include "mpt/ui/model/prompts.h"
#include "mpt/ui/model/ruleset_choice.h"
#include "mpt/ui/model/ruleset_editor.h"
#include "mpt/ui/model/ruleset_store.h"
#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {

// `text` for a {{...}} binding. RmlUi shows bound text without parsing tags, but still turns
// "&lt;" into "<", so an ampersand is escaped to show the text exactly as it is.
Rml::String plain_text(std::string_view text);

class RulesetScreens final : public Prompts {
 public:
  // Opens a folder (folder_target) in the system's file manager; false when it could not.
  using FolderOpener = std::function<bool(const std::string&)>;

  // Saved rulesets are in <user_dir>/rulesets/, the choice in <user_dir>/ruleset_choice.json.
  RulesetScreens(LauncherFlow& flow, const std::filesystem::path& user_dir, FolderOpener open_folder);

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
  void on_paste(std::string_view text);
  const std::string& typed() const { return entry_.text(); }  // for tests
  // A file dropped on the picker. False when the screen does not take files.
  bool on_file(const std::filesystem::path& file);
  void on_window_focus();  // files may have been added or changed meanwhile
  // Before each update: reads the folder again when it may have changed and the picker or a
  // ruleset is on screen, and leaves a ruleset whose file is gone.
  void follow_files();
  // The text and question screens are for the whole launcher.
  void prompt(TextPrompt prompt) override;
  void question(Question question) override { ask(std::move(question.title), std::move(question.text), std::move(question.options), question.back); }
  // Counts the questions and the texts to type, so that one after another on the same screen gets a fresh focus.
  std::size_t questions() const { return questions_; }
  // The heading of the list part on screen, shown above the list (backend focus_rml.h).
  void set_group(const Rml::String& group) { set("list_group", view_.group, group); }

 private:
  struct Card {
    Rml::String name, description, status, state;
    Rml::String heading;  // on the first card of a group
    bool chosen = false;
    bool operator==(const Card&) const = default;
  };
  struct Row {
    Rml::String label, value, hint, error, warning;
    bool section = false, disabled = false, adjustable = false, set = false, start = false;
    bool operator==(const Row&) const = default;
  };
  using Option = QuestionOption;
  struct View {
    std::vector<Card> cards;
    std::vector<Rml::String> new_titles;
    Rml::String notice, message, error, lost, left_out, group;
    Rml::String name, description, status, state, problem;
    std::vector<Rml::String> lines, problems, notes;
    bool builtin = false, readable = false, ready = false, chosen = false;
    Rml::String ed_title, ed_status, ed_note, ed_save;
    std::vector<Rml::String> ed_general;
    std::vector<Row> ed_rows, pool_rows;
    bool ed_bad = false;
    Rml::String pool_error, pool_note;
    Rml::String text_title, text_hint, text_value, text_count, text_error;
    bool text_paste = false;
    Rml::String use_label, chosen_label;
    std::vector<Rml::String> text_keys;
    Rml::String ask_title, ask_text;
    std::vector<Rml::String> ask_options;
  };

  const RulesetEntry* shown() const { return store_.find(shown_id_); }
  static Row row_of(const EditorRow& row);

  void clear_messages();
  void show_detail(const std::string& id, std::string message);
  void edit(rules::Ruleset ruleset, std::string saved_id);
  void reload();
  std::string edited_name() const;
  // Asks first when the file was changed outside; `over` is the version that may be replaced.
  void save(const std::optional<FileVersion>& over = std::nullopt);
  void save_new();  // asks for the name first
  void ask_text(std::string title, std::string_view text, std::size_t max_chars, std::function<std::string(const std::string&)> done);
  void submit_text();
  // The first option has the focus; `back` is the one that "back" means.
  void ask(std::string title, std::string text, std::vector<Option> options, std::size_t back = 0);
  void answer(std::size_t option);
  void editor_row(std::size_t row);
  void rename_shown();
  void duplicate_shown();
  void delete_shown(bool again = false);
  void open_folder();

  template <typename T>
  void set(const char* name, T& field, std::type_identity_t<T> value) {
    if (field == value) return;
    field = std::move(value);
    model_.DirtyVariable(name);
  }

  LauncherFlow& flow_;
  FolderOpener open_folder_;
  RulesetStore store_;
  RulesetEditor editor_;
  TextEntry entry_;
  std::string shown_id_;
  std::string shown_name_;  // to name it when it is gone
  bool stale_ = false;      // the folder may have changed since it was read
  std::string message_;
  std::string error_;
  TextPrompt text_;  // `text` is in entry_
  std::string text_error_;
  std::string ask_title_;
  std::string ask_text_;
  std::vector<Option> ask_options_;
  std::size_t ask_back_ = 0;
  std::size_t questions_ = 0;
  Rml::DataModelHandle model_;
  View view_;
};

}  // namespace mpt::ui
