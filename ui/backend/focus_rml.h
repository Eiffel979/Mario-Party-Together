#pragma once

// RmlUi side of the launcher's directional focus (ui/model focus_nav.h): reads the
// focusable elements of a shown document and moves its focus. Arrow keys, the D-pad
// and the left stick all step through here, never through RmlUi's own `nav` search,
// which cannot leave or enter a scroll container (see focus_nav.h).

#include <vector>

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include "mpt/ui/model/focus_nav.h"

namespace mpt::ui {

struct FocusTargets {
  std::vector<Rml::Element*> elements;  // document order
  std::vector<NavTarget> targets;       // same order
};

// Every visible element under `root` that can take focus (tab-index: auto), with its
// box, its on-screen part and its nearest scrolling ancestor.
FocusTargets collect_focus_targets(Rml::Element* root);

// Moves the focus of `doc` one step in `dir`, scrolling the new element into view.
// Returns false when the focus is not on one of the document's targets, or nothing lies
// that way (the focus stays put).
bool step_focus(Rml::Element* doc, NavDir dir);

// Lists with the class "snap": rows (.row, .btn) under headings (.section, which carry their
// text in the attribute "group").

// Scrolls the list around `focus`, if it is in one, by less than a row, so that the list
// starts with a whole row. The list's last element, class "tail", grows when the end of the
// list needs the room.
void snap_list(Rml::Element* focus);

// Scrolls a text box one step (`step` pixels or a little more), so that it starts with a
// whole paragraph. It has a "tail" as well.
void scroll_text(Rml::Element* text, NavDir dir, float step);
// Back to the start, for a new text.
void reset_text(Rml::Element* text);

// The heading of the rows at the top of the document's list, which may itself be scrolled
// out of sight; empty when there is none.
Rml::String top_group(Rml::ElementDocument* doc);

}  // namespace mpt::ui
