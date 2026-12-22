// The canonical encoding's value forms (ADR 0016 ruling D-2): signed integers, option strings and
// per-seat arrays, which title options and the per-seat fields use.
#include "canonical_io.h"

#include <doctest/doctest.h>

#include <limits>
#include <ostream>

namespace mpt {

using namespace mpt::canonical_io;

namespace {

std::optional<std::int64_t> int_of(std::string_view s) {
  Reader r(s);
  std::optional<std::int64_t> v = r.integer();
  return v && r.at_end() ? v : std::nullopt;
}

std::optional<Seats> seats_of(std::string_view s) {
  Reader r(s);
  std::optional<Seats> v = r.seats();
  return v && r.at_end() ? v : std::nullopt;
}

std::optional<std::string> option_string_of(std::string_view s) {
  Reader r(s);
  std::optional<std::string> v = r.string(kMaxOptionStringChars);
  return v && r.at_end() ? v : std::nullopt;
}

}  // namespace

TEST_CASE("integers: sign, no leading zeros, a digit cap") {
  CHECK(int_of("0") == 0);
  CHECK(int_of("7") == 7);
  CHECK(int_of("-7") == -7);
  CHECK(int_of("999999999999999999") == 999'999'999'999'999'999);
  CHECK(int_of("-999999999999999999") == -999'999'999'999'999'999);
  for (const char* bad : {"", "-", "-0", "00", "07", "-07", "+7", "1000000000000000000", "1.0", "1e3", " 1", "0x1"})
    CHECK_MESSAGE(!int_of(bad), bad);
  for (std::int64_t v : {std::int64_t{0}, std::int64_t{-1}, std::int64_t{42}, std::int64_t{-999'999'999'999'999'999}}) {
    std::string s;
    CHECK(write_int(s, v));
    CHECK(int_of(s) == v);
    CHECK(int_in_range(v));
  }
  CHECK_FALSE(int_in_range(1'000'000'000'000'000'000));
  for (std::int64_t v : {std::int64_t{1'000'000'000'000'000'000}, std::int64_t{-1'000'000'000'000'000'000},
                         std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::max()}) {
    std::string s;
    CHECK_FALSE(write_int(s, v));
    CHECK(s.empty());
    CHECK_FALSE(write_seats(s, Seats{0, v, 0, 0}));
  }
}

TEST_CASE("option strings are [a-z0-9_.]{1,64}") {
  CHECK(option_string_of(R"("on")") == "on");
  CHECK(option_string_of(R"("mp4.option.x_1")") == "mp4.option.x_1");
  CHECK(option_string_of("\"" + std::string(64, 'a') + "\"") == std::string(64, 'a'));
  CHECK_FALSE(option_string_of("\"" + std::string(65, 'a') + "\""));
  for (const char* bad : {R"("")", R"("On")", R"("a b")", R"("a-b")", R"("aA")", R"("a)", R"(a")"})
    CHECK_MESSAGE(!option_string_of(bad), bad);
  CHECK(plain_string("abc", kMaxOptionStringChars));
  CHECK_FALSE(plain_string("", kMaxOptionStringChars));
  CHECK_FALSE(plain_string("ABC", kMaxOptionStringChars));
}

TEST_CASE("per-seat arrays are exactly four integers") {
  CHECK(seats_of("[0,1,2,3]") == Seats{0, 1, 2, 3});
  CHECK(seats_of("[-1,0,0,999]") == Seats{-1, 0, 0, 999});
  for (const char* bad : {"[]", "[1,2,3]", "[1,2,3,4,5]", "[1, 2,3,4]", "[1,2,3,4", "1,2,3,4]", "[1,2,,4]", "[01,2,3,4]",
                          "[\"1\",2,3,4]", "[1,2,3,true]"})
    CHECK_MESSAGE(!seats_of(bad), bad);
  std::string s;
  CHECK(write_seats(s, Seats{5, -5, 0, 12}));
  CHECK(s == "[5,-5,0,12]");
  CHECK(seats_of(s) == Seats{5, -5, 0, 12});
}

TEST_CASE("booleans") {
  Reader t("true");
  CHECK(t.boolean() == true);
  Reader f("false");
  CHECK(f.boolean() == false);
  Reader bad("True");
  CHECK_FALSE(bad.boolean());
}

}  // namespace mpt
