#include <doctest/doctest.h>

#include <string>

#include "mpt/server/names.h"

using namespace mpt::server;

TEST_CASE("normalization: canonical order, composition, exclusions, Hangul, compatibility") {
  CHECK(toNfc("e\xCC\x81") == "\xC3\xA9");
  CHECK(toNfc("a\xCC\x81\xCC\xA3") == "\xE1\xBA\xA1\xCC\x81");              // reordered, then composed
  CHECK(toNfc("\xE2\x84\xAB") == "\xC3\x85");                              // ANGSTROM SIGN is a singleton
  CHECK(toNfc("\xE0\xA5\x98") == "\xE0\xA4\x95\xE0\xA4\xBC");              // composition exclusion
  CHECK(toNfc("\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB") == "\xED\x95\x9C");  // Hangul jamo
  CHECK(toNfkd("\xED\x95\x9C") == "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB");
  CHECK(toNfkd("\xEF\xBC\xA1\xEF\xAC\x81") == "Afi");
  CHECK(toNfc("plain ASCII") == "plain ASCII");
}

TEST_CASE("names: trimmed, 1 to 32 scalar values, no invisible or control characters") {
  CHECK(cleanName("  Friday  party ", 32) == "Friday  party");
  CHECK(cleanName(std::string(32, 'x'), 32));
  CHECK_FALSE(cleanName(std::string(33, 'x'), 32));
  CHECK_FALSE(cleanName("", 32));
  CHECK_FALSE(cleanName(" \xE3\x80\x80 ", 32));
  for (const char* bad : {"a\nb", "a\x7F", "a\xE2\x80\x8B", "a\xE2\x80\xAE", "a\xE2\x81\xA6", "a\xEF\xB8\x8F", "\xEE\x80\x80",
                          "\xF0\x9F\xBF\xBF"}) {
    CHECK_FALSE(cleanName(bad, 32));
  }
}

TEST_CASE("word filter: separators, look-alikes and whole words") {
  for (const char* bad : {"fuck", "F U C K", "f.u.c.k", "fu\xD1\x81k", "sh1t", "a$$", "b!tch", "f\xC3\xBC" "ck"}) {
    CHECK_MESSAGE(isBlocked(bad), bad);
  }
  for (const char* fine : {"Friday party", "Grape", "Scunthorpe", "Room 455", "Pass it on", "\xE6\x9D\xB1\xE4\xBA\xAC"}) {
    CHECK_MESSAGE(!isBlocked(fine), fine);
  }
}
