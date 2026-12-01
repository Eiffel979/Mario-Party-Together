// The shell's command line (core/shell/app.h parse_args). Its own executable, because
// parse_args lives in mpt::shell_app, which mpt_unit_tests does not link.

#include <doctest/doctest.h>

#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include "app.h"

namespace {

struct Parsed {
  std::optional<mpt::shell::AppOptions> options;
  std::string message;
  int exit_code = -1;
};

Parsed parse(std::initializer_list<const char*> args) {
  std::vector<std::string> storage{"mario-party-together"};
  for (const char* a : args) storage.emplace_back(a);
  std::vector<char*> argv;
  for (std::string& s : storage) argv.push_back(s.data());
  Parsed p;
  p.options = mpt::shell::parse_args(static_cast<int>(argv.size()), argv.data(), p.message, p.exit_code);
  return p;
}

}  // namespace

TEST_CASE("--test-unlock-all is off unless asked for") {
  const Parsed p = parse({"--title", "mp4"});
  REQUIRE(p.options);
  CHECK_FALSE(p.options->test_unlock_all);
}

TEST_CASE("--test-unlock-all is accepted alone and with a live session") {
  const Parsed alone = parse({"--test-unlock-all"});
  REQUIRE(alone.options);
  CHECK(alone.options->test_unlock_all);

  const Parsed live = parse({"--test-unlock-all", "--title", "mp4", "--user-dir", "u", "--seed", "3"});
  REQUIRE(live.options);
  CHECK(live.options->test_unlock_all);
  CHECK(live.options->title.has_value());
}

TEST_CASE("--test-unlock-all is refused with the replay options") {
  for (const Parsed& p : {parse({"--test-unlock-all", "--title", "mp4", "--record", "r.mptr"}),
                          parse({"--title", "mp4", "--record", "r.mptr", "--test-unlock-all"}),
                          parse({"--test-unlock-all", "--replay", "r.mptr"}),
                          parse({"--verify-replay", "r.mptr", "--test-unlock-all"})}) {
    CHECK_FALSE(p.options);
    CHECK(p.exit_code == 2);
    CHECK(p.message.find("--test-unlock-all is for testing only") != std::string::npos);
  }
}

TEST_CASE("--help says --test-unlock-all is for testing, not recorded and keeps no saves") {
  const Parsed p = parse({"--help"});
  CHECK_FALSE(p.options);
  CHECK(p.exit_code == 0);
  const std::size_t at = p.message.find("--test-unlock-all");
  REQUIRE(at != std::string::npos);
  CHECK(p.message.find("Testing only", at) != std::string::npos);
  CHECK(p.message.find("not recorded", at) != std::string::npos);
  CHECK(p.message.find("Saves are not kept", at) != std::string::npos);
}
