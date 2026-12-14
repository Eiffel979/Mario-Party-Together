// Canonical bytes and hash of a resolved ruleset: pinned, so a change on any machine or compiler is
// caught, and strict on input.
#include "mpt/rules/canonical.h"

#include "support.h"

namespace mpt::rules::test {
namespace {

Resolution sample() {
  Resolution r;
  r.title = TitleId::mp5;
  r.rules.seed = 0x0123456789abcdefull;
  r.rules.board = *ContentId::parse("mp5.board.north");
  r.rules.turn_count = 25;
  r.rules.starting_coins = 30;
  r.rules.star_cost = 30;
  r.rules.starting_stars = 0;
  r.rules.bonus_stars = false;
  r.rules.minigame_time_limit_frames = 3600;
  // Out of order and with a duplicate: the canonical form sorts and deduplicates.
  r.rules.minigame_pool = {*ContentId::parse("mp5.minigame.delta"), *ContentId::parse("mp5.minigame.alpha"),
                           *ContentId::parse("mp5.minigame.delta")};
  return r;
}

constexpr std::string_view kSampleBytes =
    R"({"board":"mp5.board.north","bonus_stars":false,"format":"mpt.resolved_ruleset",)"
    R"("minigame_pool":["mp5.minigame.alpha","mp5.minigame.delta"],"minigame_time_limit_frames":3600,)"
    R"("seed":"0123456789abcdef","star_cost":30,"starting_coins":30,"starting_stars":0,"title":"mp5",)"
    R"("turn_count":25,"version":0})";

}  // namespace

TEST_CASE("canonical bytes are pinned") {
  CHECK(canonical_bytes(sample()) == kSampleBytes);
  CHECK(to_hex(ruleset_hash(sample())) == "6a81d7db148cef01d773cdbd7d1d025668b4bb99a5ddb392968c6e644c4934ad");

  Resolution empty;
  empty.title = TitleId::mp4;
  CHECK(canonical_bytes(empty) == R"({"format":"mpt.resolved_ruleset","seed":"0000000000000000","title":"mp4","version":0})");
  CHECK(to_hex(ruleset_hash(empty)) == "408189527905195bd447f0cf4da5f2bffcfe3b874bfa510c5c14ff7b27f504a3");
}

TEST_CASE("the hash covers every field") {
  const Sha256Digest base = ruleset_hash(sample());
  auto differs = [&](auto change) {
    Resolution r = sample();
    change(r);
    return ruleset_hash(r) != base;
  };
  CHECK(differs([](Resolution& r) { r.title = TitleId::mp6; }));
  CHECK(differs([](Resolution& r) { r.rules.seed ^= 1; }));
  CHECK(differs([](Resolution& r) { r.rules.board.reset(); }));
  CHECK(differs([](Resolution& r) { r.rules.turn_count = 20; }));
  CHECK(differs([](Resolution& r) { r.rules.starting_coins.reset(); }));
  CHECK(differs([](Resolution& r) { r.rules.star_cost = 31; }));
  CHECK(differs([](Resolution& r) { r.rules.starting_stars = 1; }));
  CHECK(differs([](Resolution& r) { r.rules.bonus_stars = true; }));
  CHECK(differs([](Resolution& r) { r.rules.minigame_time_limit_frames.reset(); }));
  CHECK(differs([](Resolution& r) { r.rules.minigame_pool.pop_back(); r.rules.minigame_pool.pop_back(); }));
  CHECK_FALSE(differs([](Resolution& r) { std::swap(r.rules.minigame_pool[0], r.rules.minigame_pool[1]); }));
}

TEST_CASE("parse_canonical round-trips and refuses anything else") {
  auto parsed = parse_canonical(kSampleBytes);
  REQUIRE(std::holds_alternative<Resolution>(parsed));
  CHECK(canonical_bytes(std::get<Resolution>(parsed)) == kSampleBytes);
  CHECK(std::get<Resolution>(parsed).rules.seed == 0x0123456789abcdefull);

  const std::string good(kSampleBytes);
  auto refused = [](std::string bytes) { return std::holds_alternative<Result>(parse_canonical(bytes)); };
  auto with = [&](std::string_view from, std::string_view to) {
    std::string s = good;
    s.replace(s.find(from), from.size(), to);
    return s;
  };
  CHECK(refused(""));
  CHECK(refused("[]"));
  CHECK(refused(good + " "));
  CHECK(refused(with(R"("board":)", R"("board" :)")));
  CHECK(refused(with("0123456789abcdef", "0123456789ABCDEF")));
  CHECK(refused(with("0123456789abcdef", "123")));
  CHECK(refused(with(R"("mp5.minigame.alpha","mp5.minigame.delta")", R"("mp5.minigame.delta","mp5.minigame.alpha")")));
  CHECK(refused(with(R"("mp5.minigame.alpha","mp5.minigame.delta")", R"("mp5.minigame.alpha","mp5.minigame.alpha")")));
  CHECK(refused(with(R"("mp5.minigame.alpha")", R"("mp4.minigame.alpha")")));
  CHECK(refused(with(R"("mp5.board.north")", R"("mp5.minigame.north")")));
  CHECK(refused(with(R"("version":0)", R"("version":1)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":25,"x":1)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":25.0)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":"25")")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":-1)")));
  CHECK(refused(with(R"("title":"mp5")", R"("title":"smp")")));
  CHECK(refused(with(R"("minigame_time_limit_frames":3600)", R"("minigame_time_limit_frames":0)")));
  CHECK(refused(std::string(70000, ' ')));
}

TEST_CASE("resolving the same ruleset with the same seed gives the same hash") {
  std::vector<TitleRules> titles = {synthetic_title()};
  std::vector<TitleId> installed = {TitleId::mp5};
  const Ruleset r = parse_ok(ruleset_json(
      R"(,"boards":{"pool":["mp5.board.north","mp5.board.south"],"selection":"random"},"length":{"turns":30},
          "minigames":{"exclude":{"tags":["mash"]}})"));
  ResolveOutcome a = resolve_ruleset(r, titles, installed, 99);
  ResolveOutcome b = resolve_ruleset(parse_ok(to_json(r)), titles, installed, 99);
  REQUIRE(a.resolution);
  REQUIRE(b.resolution);
  CHECK(canonical_bytes(*a.resolution) == canonical_bytes(*b.resolution));
  auto back = parse_canonical(canonical_bytes(*a.resolution));
  REQUIRE(std::holds_alternative<Resolution>(back));
  CHECK(ruleset_hash(std::get<Resolution>(back)) == ruleset_hash(*a.resolution));
}

}  // namespace mpt::rules::test
