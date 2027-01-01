#include "ruleset_screens.h"

#include <cstdio>
#include <span>
#include <system_error>
#include <utility>

#include "durable_file.h"
#include "mpt/rules/presets.h"
#include "mpt/rules/title_rules.h"
#include "mpt/ui/model/ruleset_text.h"

namespace mpt::ui {
namespace {

// Durable and atomic, as for the library list: a failure leaves the old file.
Result write_ruleset(const std::filesystem::path& file, std::string_view text) {
  const auto* bytes = reinterpret_cast<const std::byte*>(text.data());
  Result written = shell::write_file_atomic(file, std::span<const std::byte>(bytes, text.size()));
  if (!written) std::fprintf(stderr, "ui: ruleset: %s\n", written.error().c_str());
  return written;
}

std::string joined(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) out += (out.empty() ? "" : " ") + line;
  return out;
}

const std::string kNotListed =
    "it is not listed: your rulesets folder holds more than " + std::to_string(kMaxRulesetFiles) + " files.";

std::string counted(std::size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); }

const char* state_name(RulesetEntry::State state) {
  switch (state) {
    case RulesetEntry::State::ready: return "ready";
    case RulesetEntry::State::needs_game: return "needs_game";
    case RulesetEntry::State::draft: return "draft";
    case RulesetEntry::State::unreadable: return "unreadable";
  }
  return "unreadable";
}

}  // namespace

Rml::String plain_text(std::string_view text) {
  Rml::String out;
  for (char c : text) {
    if (c == '&') {
      out += "&amp;";
    } else {
      out += c;
    }
  }
  return out;
}

RulesetScreens::RulesetScreens(LauncherFlow& flow, const std::filesystem::path& user_dir, FolderOpener open_folder)
    : flow_(flow),
      open_folder_(std::move(open_folder)),
      store_(user_dir / "rulesets", user_dir / "ruleset_choice.json", rules::builtin_title_rules(), rules::builtin_presets(), write_ruleset),
      editor_(rules::builtin_title_rules()) {}

const char* RulesetScreens::document_for(Screen screen) {
  switch (screen) {
    case Screen::rulesets: return "rulesets";
    case Screen::ruleset_detail: return "ruleset_detail";
    case Screen::ruleset_editor: return "ruleset_editor";
    case Screen::ruleset_minigames: return "ruleset_minigames";
    case Screen::text_entry: return "text_entry";
    case Screen::confirm: return "confirm";
    default: return nullptr;
  }
}

bool RulesetScreens::owns(Screen screen) { return document_for(screen) != nullptr; }

// ---- Actions -----------------------------------------------------------------------

void RulesetScreens::clear_messages() {
  message_.clear();
  error_.clear();
}

void RulesetScreens::reload() {
  stale_ = false;
  store_.reload();
}

void RulesetScreens::follow_files() {
  const Screen screen = flow_.screen();
  if (screen != Screen::rulesets && screen != Screen::ruleset_detail) return;
  if (stale_) reload();
  if (screen != Screen::ruleset_detail) return;
  if (const RulesetEntry* e = shown()) {
    shown_name_ = e->name();
    return;
  }
  clear_messages();
  error_ = "\"" + shown_name_ + "\" is no longer in your rulesets folder.";
  if (store_.is_left_out(shown_id_)) error_ = "\"" + shown_name_ + "\" is still in your rulesets folder, but " + kNotListed;
  flow_.back_to(Screen::rulesets);
}

void RulesetScreens::open() {
  clear_messages();
  reload();
  flow_.go(Screen::rulesets);
}

void RulesetScreens::show_detail(const std::string& id, std::string message) {
  shown_id_ = id;
  if (const RulesetEntry* e = shown()) shown_name_ = e->name();
  clear_messages();
  flow_.back_to(Screen::rulesets);
  reload();  // with very many files, what was just saved may not be listed
  if (store_.is_left_out(id)) {
    message_ = "\"" + shown_name_ + "\" was saved, but " + kNotListed;
    return;
  }
  message_ = std::move(message);
  flow_.go(Screen::ruleset_detail);
}

void RulesetScreens::edit(rules::Ruleset ruleset, std::string saved_id) {
  clear_messages();
  editor_.open(std::move(ruleset), std::move(saved_id));
  flow_.go(Screen::ruleset_editor);
}

void RulesetScreens::save(const std::optional<FileVersion>& over) {
  clear_messages();
  if (editor_.saved_id().empty()) {
    save_new();
    return;
  }
  std::optional<FileVersion> changed;
  if (Result saved = store_.save(editor_.saved_id(), editor_.ruleset(), &changed, over); !saved) {
    if (changed) {
      stale_ = true;  // the list is read again once the editor is left
      ask("This ruleset was changed outside the game.", "Replacing it loses those changes. A copy keeps both versions.",
          {{"Save as a copy", [this] { save_new(); }}, {"Replace it", [this, changed] { save(changed); }}, {"Keep editing", {}}},
          /*back=*/2);
    } else {
      error_ = saved.error();
    }
    return;
  }
  show_detail(editor_.saved_id(), "Saved.");
}

void RulesetScreens::save_new() {
  ask_text("Name your ruleset", store_.free_name(editor_.ruleset().name), kMaxRulesetName, [this](const std::string& name) {
    if (std::string problem = store_.name_problem(name); !problem.empty()) return problem;
    rules::Ruleset named = editor_.ruleset();  // the editor keeps its own until this worked
    named.name = trimmed(name);
    std::string id;
    if (Result made = store_.create(named, id); !made) return made.error();
    show_detail(id, "Saved.");
    return std::string();
  });
}

void RulesetScreens::ask_text(std::string title, std::string_view text, std::size_t max_chars,
                              std::function<std::string(const std::string&)> done) {
  TextPrompt p;
  p.title = std::move(title);
  p.text = text;
  p.max_chars = max_chars;
  p.done = std::move(done);
  prompt(std::move(p));
}

void RulesetScreens::prompt(TextPrompt prompt) {
  ++questions_;
  text_error_.clear();
  entry_.open(prompt.text, prompt.max_chars);
  text_ = std::move(prompt);
  flow_.go(Screen::text_entry);
}

void RulesetScreens::submit_text() {
  const auto done = text_.done;  // it may ask for another text
  if (done) text_error_ = done(entry_.text());
}

void RulesetScreens::ask(std::string title, std::string text, std::vector<Option> options, std::size_t back) {
  ++questions_;
  ask_back_ = back;
  ask_title_ = std::move(title);
  ask_text_ = std::move(text);
  ask_options_ = std::move(options);
  flow_.go(Screen::confirm);
}

void RulesetScreens::answer(std::size_t option) {
  if (option >= ask_options_.size()) return;
  const std::function<void()> run = ask_options_[option].run;
  flow_.back();
  if (run) run();
}

void RulesetScreens::editor_row(std::size_t row) {
  if (row >= editor_.rows().size()) return;
  clear_messages();
  const EditorRow& r = editor_.rows()[row];
  if (r.id == "name") {
    ask_text("Name", one_line(editor_.ruleset().name, kMaxRulesetName), kMaxRulesetName, [this](const std::string& name) {
      std::string problem = store_.name_problem(name, editor_.saved_id());
      if (!problem.empty()) return problem;
      editor_.set_name(trimmed(name));
      flow_.back();
      return problem;
    });
  } else if (r.id == "description") {
    ask_text("Description", one_line(editor_.ruleset().description, kMaxRulesetDescription), kMaxRulesetDescription, [this](const std::string& text) {
      editor_.set_description(trimmed(text));
      flow_.back();
      return std::string();
    });
  } else if (r.id == "minigames" && !r.disabled) {
    flow_.go(Screen::ruleset_minigames);
  } else {
    editor_.activate(row);
  }
}

void RulesetScreens::rename_shown() {
  const RulesetEntry* e = shown();
  if (!e || e->builtin || !e->ruleset) return;
  clear_messages();
  ask_text("New name", e->name(), kMaxRulesetName, [this, id = e->id](const std::string& name) {
    if (Result renamed = store_.rename(id, name); !renamed) return renamed.error();
    flow_.back();
    message_ = "Renamed.";
    return std::string();
  });
}

void RulesetScreens::duplicate_shown() {
  const RulesetEntry* e = shown();
  if (!e || !e->ruleset) return;
  clear_messages();
  ask_text("Name the copy", store_.free_name(e->name()), kMaxRulesetName, [this, copy = *e->ruleset, builtin = e->builtin](const std::string& name) {
    rules::Ruleset named = copy;
    named.name = name;
    if (builtin) named.description.clear();  // it describes the preset, not what the player makes of it
    std::string id;
    if (Result made = store_.create(named, id); !made) return made.error();
    show_detail(id, "Copied.");
    return std::string();
  });
}

std::string RulesetScreens::edited_name() const {
  std::string name = one_line(editor_.ruleset().name, kMaxRulesetName);
  const RulesetEntry* saved = store_.find(editor_.saved_id());
  return name.empty() && saved ? saved->name() : name;
}

void RulesetScreens::delete_shown(bool again) {
  const RulesetEntry* e = shown();
  if (!e || e->builtin) return;
  clear_messages();
  ask("Delete this ruleset?", std::string(again ? "This ruleset was changed outside the game. " : "") + "\"" + e->name() + "\" will be deleted from this computer. This can't be undone.",
      {{"Keep it", {}}, {"Delete it", [this, id = e->id, name = e->name()] {
                           std::optional<FileVersion> changed;
                           if (Result removed = store_.remove(id, &changed); !removed) {
                             error_ = removed.error();
                             if (changed) {  // ask about what is there now
                               reload();
                               delete_shown(/*again=*/true);
                             }
                             return;
                           }
                           flow_.back_to(Screen::rulesets);
                           message_ = "Deleted \"" + name + "\".";
                         }}});
}

void RulesetScreens::on_back() {
  switch (flow_.screen()) {
    case Screen::confirm: answer(ask_back_); return;
    case Screen::ruleset_editor:
      if (editor_.changed()) {
        ask("Leave without saving?", "The changes to \"" + edited_name() + "\" are not saved yet.",
            {{"Keep editing", {}}, {"Save", [this] { save(); }}, {"Leave without saving", [this] {
                                                                   clear_messages();
                                                                   flow_.back();
                                                                 }}});
        return;
      }
      break;
    default: break;
  }
  const std::function<void()> cancelled = flow_.screen() == Screen::text_entry ? text_.cancelled : std::function<void()>();
  clear_messages();
  flow_.back();
  if (cancelled) cancelled();
}

void RulesetScreens::on_finish() {
  if (flow_.screen() == Screen::ruleset_editor) {
    save();
  } else if (flow_.screen() == Screen::ruleset_minigames) {
    on_back();
  }
}

bool RulesetScreens::adjust(Rml::Element* focus, std::int64_t steps) {
  if (flow_.screen() != Screen::ruleset_editor || !focus) return false;
  const int row = focus->GetAttribute<int>("row", -1);
  if (row < 0 || static_cast<std::size_t>(row) >= editor_.rows().size()) return false;
  if (editor_.rows()[static_cast<std::size_t>(row)].adjust) {
    clear_messages();
    editor_.adjust(static_cast<std::size_t>(row), steps);
  }
  return true;  // the rows are as wide as the screen: there is nothing beside them
}

void RulesetScreens::on_text(std::string_view typed) {
  if (flow_.screen() != Screen::text_entry) return;
  text_error_ = text_.refuse ? text_.refuse(typed) : std::string();
  if (text_error_.empty()) entry_.insert(typed);
}

// All of it or nothing: half an invite or password is of no use.
void RulesetScreens::on_paste(std::string_view pasted) {
  if (flow_.screen() != Screen::text_entry) return;
  TextEntry clean;  // without line ends and other characters that the field can't hold
  clean.open(pasted, pasted.size());
  const std::string text = trimmed(clean.text());
  if (text.empty()) {
    text_error_ = "There is no text to paste. Copy it first.";
  } else if (utf8_length(text) + entry_.length() > entry_.max_chars()) {
    text_error_ = "The copied text is too long.";
  } else {
    on_text(text);
  }
}

void RulesetScreens::on_erase() {
  text_error_.clear();
  entry_.erase();
}

bool RulesetScreens::on_file(const std::filesystem::path& file) {
  if (flow_.screen() != Screen::rulesets) return false;
  clear_messages();
  std::string id;
  if (Result added = store_.import_file(file, id); !added) {
    error_ = added.error();
  } else {
    const std::string added_name = "Added \"" + store_.find(id)->name() + "\"";
    reload();
    message_ = store_.is_left_out(id) ? added_name + ", but " + kNotListed : added_name + ".";
  }
  return true;
}

void RulesetScreens::on_window_focus() {
  // Not under the editor, a name or a question: they go on with the version they began with,
  // and saving compares it with the file.
  stale_ = true;
}

// Always the store's own folder: no path from a file or from the player comes here.
void RulesetScreens::open_folder() {
  clear_messages();
  std::error_code ec;
  std::filesystem::create_directories(store_.folder(), ec);  // nothing may be saved yet
  const std::string target = folder_target(store_.folder());
  if (target.empty() || !std::filesystem::is_directory(store_.folder(), ec) || !open_folder_(target))
    error_ = "The rulesets folder could not be opened.";
}

// ---- Bindings ------------------------------------------------------------------------

void RulesetScreens::bind(Rml::DataModelConstructor& c) {
  if (auto s = c.RegisterStruct<Card>()) {
    s.RegisterMember("name", &Card::name);
    s.RegisterMember("description", &Card::description);
    s.RegisterMember("status", &Card::status);
    s.RegisterMember("state", &Card::state);
    s.RegisterMember("chosen", &Card::chosen);
    s.RegisterMember("heading", &Card::heading);
  }
  if (auto s = c.RegisterStruct<Row>()) {
    s.RegisterMember("label", &Row::label);
    s.RegisterMember("value", &Row::value);
    s.RegisterMember("hint", &Row::hint);
    s.RegisterMember("error", &Row::error);
    s.RegisterMember("warning", &Row::warning);
    s.RegisterMember("section", &Row::section);
    s.RegisterMember("disabled", &Row::disabled);
    s.RegisterMember("adjustable", &Row::adjustable);
    s.RegisterMember("set", &Row::set);
    s.RegisterMember("start", &Row::start);
  }
  c.RegisterArray<std::vector<Card>>();
  c.RegisterArray<std::vector<Row>>();
  c.RegisterArray<std::vector<Rml::String>>();

  c.Bind("rs_cards", &view_.cards);
  c.Bind("rs_new_titles", &view_.new_titles);
  c.Bind("rs_notice", &view_.notice);
  c.Bind("rs_message", &view_.message);
  c.Bind("rs_error", &view_.error);
  c.Bind("rs_lost", &view_.lost);
  c.Bind("rs_left_out", &view_.left_out);
  c.Bind("list_group", &view_.group);
  c.Bind("rs_name", &view_.name);
  c.Bind("rs_description", &view_.description);
  c.Bind("rs_status", &view_.status);
  c.Bind("rs_state", &view_.state);
  c.Bind("rs_problem", &view_.problem);
  c.Bind("rs_lines", &view_.lines);
  c.Bind("rs_problems", &view_.problems);
  c.Bind("rs_notes", &view_.notes);
  c.Bind("rs_builtin", &view_.builtin);
  c.Bind("rs_readable", &view_.readable);
  c.Bind("rs_ready", &view_.ready);
  c.Bind("rs_chosen", &view_.chosen);
  c.Bind("ed_title", &view_.ed_title);
  c.Bind("ed_status", &view_.ed_status);
  c.Bind("ed_bad", &view_.ed_bad);
  c.Bind("ed_note", &view_.ed_note);
  c.Bind("ed_save", &view_.ed_save);
  c.Bind("ed_general", &view_.ed_general);
  c.Bind("ed_rows", &view_.ed_rows);
  c.Bind("pool_rows", &view_.pool_rows);
  c.Bind("pool_error", &view_.pool_error);
  c.Bind("pool_note", &view_.pool_note);
  c.Bind("text_title", &view_.text_title);
  c.Bind("text_hint", &view_.text_hint);
  c.Bind("text_paste", &view_.text_paste);
  c.Bind("rs_use_label", &view_.use_label);
  c.Bind("rs_chosen_label", &view_.chosen_label);
  c.Bind("text_value", &view_.text_value);
  c.Bind("text_count", &view_.text_count);
  c.Bind("text_error", &view_.text_error);
  c.Bind("text_keys", &view_.text_keys);
  c.Bind("ask_title", &view_.ask_title);
  c.Bind("ask_text", &view_.ask_text);
  c.Bind("ask_options", &view_.ask_options);

  using Args = Rml::VariantList;
  const auto on = [&c](const char* name, std::function<void()> fn) {
    c.BindEventCallback(name, [fn = std::move(fn)](Rml::DataModelHandle, Rml::Event&, const Args&) { fn(); });
  };
  const auto on_index = [&c](const char* name, std::function<void(std::size_t)> fn) {
    c.BindEventCallback(name, [fn = std::move(fn)](Rml::DataModelHandle, Rml::Event&, const Args& args) {
      const int i = args.empty() ? -1 : args[0].Get<int>(-1);
      if (i >= 0) fn(static_cast<std::size_t>(i));
    });
  };
  on("rulesets", [this] { open(); });
  on_index("rs_open", [this](std::size_t i) {
    if (i >= store_.entries().size()) return;
    clear_messages();
    shown_id_ = store_.entries()[i].id;
    flow_.go(Screen::ruleset_detail);
  });
  on_index("rs_new", [this](std::size_t i) {
    if (i >= store_.titles().size()) return;
    clear_messages();
    editor_.open_defaults(store_.titles()[i].title, store_.free_name("My ruleset"));
    flow_.go(Screen::ruleset_editor);
  });
  on("rs_choose", [this] {
    clear_messages();
    if (Result chosen = store_.choose(shown_id_); !chosen) {
      error_ = chosen.error();
    } else {
      if (flow_.has(Screen::online_lobby)) {
        message_ = "This ruleset will be used once you are back in the room.";
        return;
      }
      message_ = store_.choice_kept() ? "This ruleset will be used for your next room."
                                      : "This ruleset will be used for your next room, until you close the launcher: the choice "
                                        "could not be saved.";
    }
  });
  on("rs_folder", [this] { open_folder(); });
  on("rs_edit", [this] {
    const RulesetEntry* e = shown();
    if (!e || !e->ruleset) return;
    rules::Ruleset ruleset = *e->ruleset;
    if (e->builtin) {  // presets are read-only: this is a copy
      ruleset.name = store_.free_name(ruleset.name);
      ruleset.description.clear();
    }
    edit(std::move(ruleset), e->builtin ? std::string() : e->id);
  });
  on("rs_duplicate", [this] { duplicate_shown(); });
  on("rs_rename", [this] { rename_shown(); });
  on("rs_delete", [this] { delete_shown(); });
  on_index("ed_activate", [this](std::size_t i) { editor_row(i); });
  c.BindEventCallback("ed_adjust", [this](Rml::DataModelHandle, Rml::Event& event, const Args& args) {
    // The - and + of a row, for the mouse. The row keeps the focus.
    event.StopPropagation();
    if (args.size() < 2) return;
    Rml::Element* row = event.GetCurrentElement() ? event.GetCurrentElement()->Closest(".row") : nullptr;
    if (row) row->Focus();
    const int i = args[0].Get<int>(-1);
    if (i < 0) return;
    clear_messages();
    editor_.adjust(static_cast<std::size_t>(i), args[1].Get<int>(0));
  });
  on("ed_save", [this] { save(); });
  on_index("pool_activate", [this](std::size_t i) { editor_.activate_pool(i); });
  on_index("text_key", [this](std::size_t i) {
    const std::vector<TextEntry::Key> keys = entry_.keys();
    if (i >= keys.size()) return;
    text_error_.clear();
    if (keys[i].kind == TextEntry::Key::Kind::character) {
      on_text(keys[i].label);
    } else if (keys[i].kind == TextEntry::Key::Kind::space) {
      on_text(" ");
    } else {
      entry_.press(i);
    }
  });
  on("text_done", [this] { submit_text(); });
  on_index("ask_answer", [this](std::size_t i) { answer(i); });
}

RulesetScreens::Row RulesetScreens::row_of(const EditorRow& r) {
  Row row;
  row.label = plain_text(r.label);
  row.value = plain_text(r.value);
  row.hint = plain_text(r.hint);
  row.error = plain_text(joined(r.errors));
  row.warning = plain_text(joined(r.warnings));
  row.section = r.section;
  row.disabled = r.disabled;
  row.adjustable = static_cast<bool>(r.adjust);
  row.set = r.set;
  row.start = r.start;
  return row;
}

void RulesetScreens::refresh(Rml::DataModelHandle model, const std::vector<TitleId>& installed) {
  model_ = model;
  store_.set_installed(installed);
  const Screen screen = flow_.screen();
  if (screen != Screen::text_entry && text_.secret) {  // a password stays no longer than its screen
    entry_.open({}, 0);
    text_ = {};
    set("text_value", view_.text_value, Rml::String());
  }
  if (!owns(screen)) return;
  const bool in_room = flow_.has(Screen::online_lobby);
  set("rs_use_label", view_.use_label, Rml::String(in_room ? "Use for this room" : "Use for my next room"));
  set("rs_chosen_label", view_.chosen_label, Rml::String(in_room ? ". Chosen for this room" : ". Chosen for your next room"));
  const auto plain_list = [](const std::vector<std::string>& lines) {
    std::vector<Rml::String> out;
    for (const std::string& line : lines) out.push_back(plain_text(line));
    return out;
  };
  const std::optional<ChosenRuleset> chosen = store_.chosen();
  set("rs_message", view_.message, plain_text(message_));
  set("rs_error", view_.error, plain_text(error_));
  set("rs_lost", view_.lost, plain_text(store_.problem()));

  std::vector<TitleId> noticed;
  if (screen == Screen::rulesets) {
    std::vector<Card> cards;
    std::vector<Rml::String> fresh;
    for (const RulesetEntry& e : store_.entries()) {
      Card card;
      card.name = plain_text(e.name());
      card.description = plain_text(e.ruleset ? one_line(e.ruleset->description, kMaxRulesetDescription) : e.problem);
      card.status = plain_text(e.status);
      card.state = state_name(e.state);
      card.chosen = chosen && chosen->id == e.id;
      if (cards.empty() || store_.entries()[cards.size() - 1].builtin != e.builtin) card.heading = e.builtin ? "Built in" : "Your own";
      cards.push_back(std::move(card));
    }
    for (const rules::TitleRules& t : store_.titles()) {
      fresh.push_back(plain_text(title_name(t.title)));
      noticed.push_back(t.title);
    }
    std::string left_out;
    if (const std::size_t n = store_.left_out())
      left_out = "Only the first " + std::to_string(kMaxRulesetFiles) + " files of your rulesets folder are listed, by file name. " + std::to_string(n) +
                 (n == 1 ? " more is left out." : " more are left out.");
    set("rs_left_out", view_.left_out, plain_text(left_out));
    set("rs_cards", view_.cards, std::move(cards));
    set("rs_new_titles", view_.new_titles, std::move(fresh));
  }

  if (screen == Screen::ruleset_detail) {
    if (const RulesetEntry* e = shown()) {
      std::vector<std::string> lines;
      std::vector<std::string> problems;
      std::vector<std::string> notes;
      if (e->ruleset) {
        noticed = e->ruleset->titles;
        // The editor's own rows say what is set and what is wrong, so both screens agree.
        RulesetEditor reader(store_.titles());
        reader.open(*e->ruleset, e->id);
        lines = reader.summary();
        if (lines.empty()) lines.push_back("Everything as the game has it.");
        problems = reader.general();
        for (const EditorRow& r : reader.rows()) {
          for (const std::string& text : r.errors) problems.push_back(r.label + ": " + text);
          for (const std::string& text : r.warnings) notes.push_back(r.label + ": " + text);
        }
      }
      set("rs_name", view_.name, plain_text(e->name()));
      set("rs_description", view_.description, plain_text(e->ruleset ? one_line(e->ruleset->description, kMaxRulesetDescription) : std::string()));
      set("rs_status", view_.status, plain_text(e->status));
      set("rs_state", view_.state, Rml::String(state_name(e->state)));
      set("rs_problem", view_.problem, plain_text(e->problem));
      set("rs_lines", view_.lines, plain_list(lines));
      set("rs_problems", view_.problems, plain_list(problems));
      set("rs_notes", view_.notes, plain_list(notes));
      set("rs_builtin", view_.builtin, e->builtin);
      set("rs_readable", view_.readable, e->ruleset.has_value());
      set("rs_ready", view_.ready, e->state == RulesetEntry::State::ready);
      set("rs_chosen", view_.chosen, chosen && chosen->id == e->id);
    }
  }

  if (screen == Screen::ruleset_editor || screen == Screen::ruleset_minigames) {
    noticed = editor_.ruleset().titles;
    std::vector<Row> rows;
    for (const EditorRow& r : editor_.rows()) {
      rows.push_back(row_of(r));
      if (r.id == "minigames") set("pool_error", view_.pool_error, plain_text(joined(r.errors)));
    }
    set("ed_rows", view_.ed_rows, std::move(rows));
    std::vector<Row> pool;
    for (const EditorRow& r : editor_.pool_rows()) pool.push_back(row_of(r));
    set("pool_rows", view_.pool_rows, std::move(pool));
    set("pool_note", view_.pool_note, plain_text(editor_.pool_note()));
    set("ed_title", view_.ed_title, plain_text(edited_name()));
    const std::size_t errors = editor_.error_count();
    const std::size_t warnings = editor_.warning_count();
    std::string status = errors ? counted(errors, "problem", "problems") + " to fix" : "No problems";
    if (warnings) status += ", " + counted(warnings, "note", "notes");
    if (errors) status += ". You can save it as a draft, but not use it in a room.";
    set("ed_status", view_.ed_status, plain_text(status));
    set("ed_bad", view_.ed_bad, errors > 0);
    set("ed_note", view_.ed_note, plain_text(editor_.note()));
    set("ed_save", view_.ed_save, Rml::String(errors ? "Save as a draft" : "Save"));
    set("ed_general", view_.ed_general, plain_list(editor_.general()));
  }
  set("rs_notice", view_.notice, plain_text(not_applied_notice(noticed)));

  if (screen == Screen::text_entry) {
    std::vector<Rml::String> keys;
    for (const TextEntry::Key& k : entry_.keys()) keys.push_back(plain_text(k.label));
    set("text_keys", view_.text_keys, std::move(keys));
    set("text_title", view_.text_title, plain_text(text_.title));
    set("text_hint", view_.text_hint, plain_text(text_.hint));
    set("text_paste", view_.text_paste, text_.paste);
    set("text_value", view_.text_value, text_.secret ? Rml::String(entry_.length(), '*') : plain_text(entry_.text()));
    set("text_count", view_.text_count,
        Rml::String(std::to_string(entry_.length()) + " of " + std::to_string(entry_.max_chars()) + " characters"));
    set("text_error", view_.text_error, plain_text(text_error_));
  }
  if (screen == Screen::confirm) {
    std::vector<Rml::String> options;
    for (const Option& o : ask_options_) options.push_back(plain_text(o.label));
    set("ask_options", view_.ask_options, std::move(options));
    set("ask_title", view_.ask_title, plain_text(ask_title_));
    set("ask_text", view_.ask_text, plain_text(ask_text_));
  }
}

}  // namespace mpt::ui
