#pragma once

// The online room screens (P2-60): RmlUi bindings over ui/model's OnlinePages, which decides what
// they show and do. The launcher owns one and passes it the events of its screens.
//
// Names and rules from other PCs reach a document only through {{...}} text bindings, which never
// parse markup, and through plain_text().

#include <map>
#include <string>
#include <type_traits>
#include <vector>

#include <RmlUi/Core.h>

#include "mpt/ui/model/online_pages.h"

namespace mpt::ui {

class OnlineScreens {
 public:
  explicit OnlineScreens(OnlinePages& pages) : pages_(pages) {}

  static const char* document_for(Screen screen);  // null for other screens

  void bind(Rml::DataModelConstructor& constructor);
  void refresh(Rml::DataModelHandle model);

  // The focus belongs to a button, not to a place: buttons come, go and move while a room is open.
  // Before the pages update: which button has it. `screen` is the one on display.
  void note_focus(Rml::Element* focus, Screen screen);
  // After the documents took the new data over.
  void follow_focus(Rml::ElementDocument* doc);
  // Another page is up. `returning`: it goes back to the button it was left on.
  void new_page(Screen screen, bool returning);
  // The player chose where the focus is. Until then it stays on the page's first button, also when
  // that one only comes up later.
  void player_moved() { moved_ = true; }

 private:
  struct Line {
    Rml::String text, tone;
    bool operator==(const Line&) const = default;
  };
  struct Item {
    Rml::String label, detail, note, tone;
    bool operator==(const Item&) const = default;
  };
  struct Seat {
    Rml::String label, who, note;
    bool taken = false;
    bool operator==(const Seat&) const = default;
  };
  struct View {
    Rml::String title;
    std::vector<Line> lines, side;
    std::vector<Item> items, cards;
    std::vector<Seat> seats;
    bool seated = false, has_side = false;
  };

  static std::vector<Line> lines_of(const std::vector<OnlinePages::Line>& lines);

  template <typename T>
  void set(const char* name, T& field, std::type_identity_t<T> value) {
    if (field == value) return;
    field = std::move(value);
    model_.DirtyVariable(name);
  }

  OnlinePages& pages_;
  Rml::DataModelHandle model_;
  View view_;
  std::size_t first_card_ = 0;  // the items before it are the page's own buttons
  std::string focused_;         // the key of the button with the focus; empty: another element
  bool moved_ = false;
  std::map<Screen, std::string> memory_;  // of the pages on which the player moved
};

}  // namespace mpt::ui
