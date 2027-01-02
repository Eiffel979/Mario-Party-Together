#include "online_screens.h"

#include <algorithm>
#include <utility>

#include "ruleset_screens.h"

namespace mpt::ui {
namespace {

const char* tone_name(OnlinePages::Tone tone) {
  switch (tone) {
    case OnlinePages::Tone::normal: return "normal";
    case OnlinePages::Tone::muted: return "muted";
    case OnlinePages::Tone::heading: return "heading";
    case OnlinePages::Tone::good: return "good";
    case OnlinePages::Tone::notice: return "notice";
    case OnlinePages::Tone::error: return "error";
  }
  return "normal";
}

constexpr std::string_view kRoomKey = "room:";

}  // namespace

const char* OnlineScreens::document_for(Screen screen) {
  switch (screen) {
    case Screen::online_menu:
    case Screen::online_host:
    case Screen::online_connection:
    case Screen::online_lobby: return "online_page";
    case Screen::online_rooms: return "online_rooms";
    case Screen::online_joining:
    case Screen::online_player:
    case Screen::online_starting:
    case Screen::online_start_failed:
    case Screen::online_over:
    case Screen::online_rebuild: return "online_panel";
    default: return nullptr;
  }
}

void OnlineScreens::bind(Rml::DataModelConstructor& c) {
  if (auto s = c.RegisterStruct<Line>()) {
    s.RegisterMember("text", &Line::text);
    s.RegisterMember("tone", &Line::tone);
  }
  if (auto s = c.RegisterStruct<Item>()) {
    s.RegisterMember("label", &Item::label);
    s.RegisterMember("detail", &Item::detail);
    s.RegisterMember("note", &Item::note);
    s.RegisterMember("tone", &Item::tone);
  }
  if (auto s = c.RegisterStruct<Seat>()) {
    s.RegisterMember("label", &Seat::label);
    s.RegisterMember("who", &Seat::who);
    s.RegisterMember("note", &Seat::note);
    s.RegisterMember("taken", &Seat::taken);
  }
  c.RegisterArray<std::vector<Line>>();
  c.RegisterArray<std::vector<Item>>();
  c.RegisterArray<std::vector<Seat>>();
  c.Bind("op_title", &view_.title);
  c.Bind("op_lines", &view_.lines);
  c.Bind("op_side", &view_.side);
  c.Bind("op_items", &view_.items);
  c.Bind("op_cards", &view_.cards);
  c.Bind("op_seats", &view_.seats);
  c.Bind("op_seated", &view_.seated);
  c.Bind("op_has_side", &view_.has_side);
  const auto on_index = [&c](const char* name, std::function<void(std::size_t)> fn) {
    c.BindEventCallback(name, [fn = std::move(fn)](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
      const int i = args.empty() ? -1 : args[0].Get<int>(-1);
      if (i >= 0) fn(static_cast<std::size_t>(i));
    });
  };
  on_index("op_press", [this](std::size_t i) { pages_.press(i); });
  on_index("op_card", [this](std::size_t i) { pages_.press(first_card_ + i); });
}

std::vector<OnlineScreens::Line> OnlineScreens::lines_of(const std::vector<OnlinePages::Line>& lines) {
  std::vector<Line> out;
  for (const OnlinePages::Line& l : lines) out.push_back({plain_text(l.text), tone_name(l.tone)});
  return out;
}

void OnlineScreens::refresh(Rml::DataModelHandle model) {
  model_ = model;
  const OnlinePages::View& v = pages_.view();
  std::vector<Item> items, cards;
  for (const OnlinePages::Item& i : v.items) {
    const bool card = i.key.starts_with(kRoomKey);
    (card ? cards : items).push_back({plain_text(i.label), plain_text(i.detail), plain_text(i.note), i.bad ? "error" : "good"});
  }
  first_card_ = items.size();
  std::vector<Seat> seats;
  for (const OnlinePages::Seat& s : v.seats) seats.push_back({plain_text(s.label), plain_text(s.who), plain_text(s.note), s.taken});
  set("op_title", view_.title, plain_text(v.title));
  set("op_lines", view_.lines, lines_of(v.lines));
  set("op_side", view_.side, lines_of(v.side));
  set("op_has_side", view_.has_side, !v.side.empty());
  set("op_items", view_.items, std::move(items));
  set("op_cards", view_.cards, std::move(cards));
  set("op_seated", view_.seated, !seats.empty());
  set("op_seats", view_.seats, std::move(seats));
}

void OnlineScreens::note_focus(Rml::Element* focus, Screen screen) {
  focused_.clear();
  if (!focus || !document_for(screen)) return;
  int item = focus->GetAttribute<int>("item", -1);
  if (const int card = focus->GetAttribute<int>("card", -1); card >= 0) item = static_cast<int>(first_card_) + card;
  const std::vector<OnlinePages::Item>& items = pages_.view().items;
  if (item < 0 || static_cast<std::size_t>(item) >= items.size()) return;
  focused_ = items[static_cast<std::size_t>(item)].key;
  if (moved_) memory_[screen] = focused_;
}

void OnlineScreens::new_page(Screen screen, bool returning) {
  focused_.clear();
  if (!returning) memory_.erase(screen);
  const auto at = memory_.find(screen);
  moved_ = at != memory_.end();
  if (moved_) focused_ = at->second;
}

void OnlineScreens::follow_focus(Rml::ElementDocument* doc) {
  std::string key = std::exchange(focused_, {});
  if (key.empty() || !doc || !pages_.takes_focus()) return;
  const std::vector<OnlinePages::Item>& items = pages_.view().items;
  if (!moved_ && !items.empty() && items.front().key != key) {
    pages_.guard();
    key = items.front().key;
  }
  const auto at = std::find_if(items.begin(), items.end(), [&](const OnlinePages::Item& i) { return i.key == key; });
  if (at == items.end()) {
    pages_.guard();  // whatever gets the focus now is not what the player was about to press
    return;
  }
  const std::size_t index = static_cast<std::size_t>(at - items.begin());
  const std::string selector = index < first_card_ ? ".btn[item=\"" + std::to_string(index) + "\"]" : ".btn[card=\"" + std::to_string(index - first_card_) + "\"]";
  Rml::Element* el = doc->QuerySelector(selector);
  if (!el || el == doc->GetContext()->GetFocusElement() || !el->Focus(true)) return;
  el->ScrollIntoView(Rml::ScrollIntoViewOptions(Rml::ScrollAlignment::Nearest));
}

}  // namespace mpt::ui
