#include <doctest/doctest.h>

#include <ostream>
#include <string>

#include "mpt/ui/model/text_entry.h"

using namespace mpt::ui;

TEST_CASE("text entry counts characters, not bytes, and never splits one") {
  TextEntry entry;
  entry.open("caf\xC3\xA9", 5);
  CHECK(entry.length() == 4);
  entry.insert("\xC3\xA9\xC3\xA9");
  CHECK(entry.text() == "caf\xC3\xA9\xC3\xA9");  // one fitted
  entry.erase();
  entry.erase();
  CHECK(entry.text() == "caf");
  for (int i = 0; i < 5; ++i) entry.erase();
  CHECK(entry.text().empty());
}

TEST_CASE("text entry drops control characters") {
  TextEntry entry;
  entry.open("a\nb\x7f" "c\t", 48);
  CHECK(entry.text() == "abc");
}

TEST_CASE("the on-screen keyboard types, shifts, spaces and deletes") {
  TextEntry entry;
  entry.open("", 10);
  const auto press = [&](const std::string& label) {
    const auto keys = entry.keys();
    for (std::size_t i = 0; i < keys.size(); ++i) {
      if (keys[i].label == label) {
        entry.press(i);
        return;
      }
    }
    FAIL("no key " << label);
  };
  press("ABC");
  press("M");
  press("abc");
  press("y");
  press("Space");
  press("7");
  CHECK(entry.text() == "My 7");
  press("Delete");
  CHECK(entry.text() == "My ");
  CHECK(trimmed(entry.text()) == "My");
  CHECK(trimmed("   ").empty());
  entry.press(1000);  // no such key
  CHECK(entry.text() == "My ");
}
