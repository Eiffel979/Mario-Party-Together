#include "focus_rml.h"

#include <algorithm>
#include <map>

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ScrollTypes.h>

namespace mpt::ui {
namespace {

bool clips(Rml::Element* element) {
  const Rml::Style::ComputedValues& c = element->GetComputedValues();
  return c.overflow_x() != Rml::Style::Overflow::Visible || c.overflow_y() != Rml::Style::Overflow::Visible;
}

NavBox box_of(Rml::Element* element, Rml::BoxArea area) {
  const Rml::Vector2f at = element->GetAbsoluteOffset(area);
  const Rml::Vector2f size = element->GetBox().GetSize(area);
  return NavBox{at.x, at.y, at.x + size.x, at.y + size.y};
}

NavBox intersect(const NavBox& a, const NavBox& b) {
  return NavBox{std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

bool focusable(Rml::Element* element) {
  const Rml::Style::ComputedValues& c = element->GetComputedValues();
  return c.tab_index() == Rml::Style::TabIndex::Auto && c.focus() != Rml::Style::Focus::None &&
         element->IsVisible(/*include_ancestors=*/true);
}

void collect(Rml::Element* element, Rml::Element* root, FocusTargets& out, std::map<Rml::Element*, int>& containers) {
  for (int i = 0; i < element->GetNumChildren(); ++i) {
    Rml::Element* child = element->GetChild(i);
    if (!child->IsVisible()) continue;  // hidden subtrees hold nothing to focus
    if (focusable(child)) {
      NavTarget t;
      t.box = box_of(child, Rml::BoxArea::Border);
      for (Rml::Element* up = child->GetParentNode(); up && up != root; up = up->GetParentNode()) {
        if (!clips(up)) continue;
        t.clip = intersect(t.clip, box_of(up, Rml::BoxArea::Padding));
        if (t.container < 0) {
          const auto [it, added] = containers.emplace(up, static_cast<int>(containers.size()));
          t.container = it->second;
        }
      }
      out.elements.push_back(child);
      out.targets.push_back(t);
    }
    collect(child, root, out, containers);
  }
}

// Where the margin box of `item` starts and ends in the content of `list`.
struct Span {
  float top = 0;
  float bottom = 0;
};
Span span_in(Rml::Element* list, Rml::Element* item) {
  const Rml::Box& box = item->GetBox();
  const float top = item->GetAbsoluteTop() - list->GetAbsoluteTop() + list->GetScrollTop();
  return Span{top - box.GetEdge(Rml::BoxArea::Margin, Rml::BoxEdge::Top),
              top + box.GetSize(Rml::BoxArea::Border).y + box.GetEdge(Rml::BoxArea::Margin, Rml::BoxEdge::Bottom)};
}

constexpr float kHalfPixel = 0.5f;

// Scrolls `box`, whose content ends at `end`, to `start`. Its "tail" makes up the room that
// is missing when `start` is near the end.
void scroll_to(Rml::Element* box, float start, float end) {
  if (Rml::Element* tail = box->QuerySelector(".tail")) {
    const float room = start > kHalfPixel ? std::max(0.0f, start + box->GetClientHeight() - end) : 0.0f;
    tail->SetProperty(Rml::PropertyId::Height, Rml::Property(room, Rml::Unit::PX));
    if (Rml::ElementDocument* doc = box->GetOwnerDocument()) doc->UpdateDocument();
  }
  box->SetScrollTop(start);
}

}  // namespace

FocusTargets collect_focus_targets(Rml::Element* root) {
  FocusTargets out;
  if (!root) return out;
  std::map<Rml::Element*, int> containers;
  collect(root, root, out, containers);
  return out;
}

bool step_focus(Rml::Element* doc, NavDir dir) {
  if (!doc || !doc->GetContext()) return false;
  const FocusTargets found = collect_focus_targets(doc);
  Rml::Element* focus = doc->GetContext()->GetFocusElement();
  const auto it = std::find(found.elements.begin(), found.elements.end(), focus);
  if (it == found.elements.end()) return false;
  const auto current = static_cast<std::size_t>(it - found.elements.begin());
  const std::optional<std::size_t> next = next_focus(found.targets, current, dir);
  if (!next) return false;
  Rml::Element* element = found.elements[*next];
  if (!element->Focus(/*focus_visible=*/true)) return false;
  element->ScrollIntoView(Rml::ScrollIntoViewOptions(Rml::ScrollAlignment::Nearest));
  return true;
}

void snap_list(Rml::Element* focus) {
  Rml::Element* list = focus ? focus->Closest(".snap") : nullptr;
  if (!list || !focus->GetOwnerDocument()) return;
  const float height = list->GetClientHeight();
  const Span focused = span_in(list, focus);
  // The first whole row at or below the top, as long as the focused row stays in view.
  const float lowest = std::max(list->GetScrollTop(), focused.bottom - height);
  float start = focused.top;
  float end = 0;
  Rml::ElementList items;
  list->QuerySelectorAll(items, ".row, .btn");
  for (Rml::Element* item : items) {
    if (!item->IsVisible()) continue;
    const Span span = span_in(list, item);
    end = std::max(end, span.bottom);
    if (!item->IsClassSet("section") && span.top >= lowest - kHalfPixel) start = std::min(start, span.top);
  }
  scroll_to(list, start, end);
}

void scroll_text(Rml::Element* text, NavDir dir, float step) {
  const float now = text->GetScrollTop();
  Rml::ElementList paragraphs;
  text->QuerySelectorAll(paragraphs, "p");
  std::erase_if(paragraphs, [](Rml::Element* p) { return !p->IsVisible(true); });
  if (paragraphs.empty()) return;
  const float end = span_in(text, paragraphs.back()).bottom;
  if (dir == NavDir::down && now + text->GetClientHeight() >= end - kHalfPixel) return;  // all of it is read
  float start = dir == NavDir::down ? now : 0.0f;
  for (Rml::Element* p : paragraphs) {
    const float top = span_in(text, p).top;
    if (dir == NavDir::up && top <= now - step && p != paragraphs.front()) start = top;
    if (dir == NavDir::down && top >= now + step) {
      start = top;
      break;
    }
  }
  scroll_to(text, start, end);
}

void reset_text(Rml::Element* text) { scroll_to(text, 0, 0); }

Rml::String top_group(Rml::ElementDocument* doc) {
  Rml::Element* list = doc ? doc->QuerySelector(".snap") : nullptr;
  if (!list) return {};
  Rml::ElementList sections;
  list->QuerySelectorAll(sections, ".section");
  Rml::String group;
  for (Rml::Element* section : sections) {
    // The first heading is not drawn in the list, so it has no place there.
    if (section != sections.front() && span_in(list, section).top > list->GetScrollTop() + kHalfPixel) break;
    group = section->GetAttribute<Rml::String>("group", "");
  }
  return group;
}

}  // namespace mpt::ui
