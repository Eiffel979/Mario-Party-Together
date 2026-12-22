// Canonical bytes and digest of a resolved ruleset: pinned, so a change on any machine or compiler is
// caught; strict on input; and the encoder refuses what it cannot encode (ADR 0016 ruling D-1).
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
  r.rules.minigame_pool = {*ContentId::parse("mp5.minigame.alpha"), *ContentId::parse("mp5.minigame.delta")};
  return r;
}

constexpr std::string_view kSampleBytes =
    R"({"board":"mp5.board.north","bonus_stars":false,"format":"mpt.resolved_ruleset",)"
    R"("minigame_pool":["mp5.minigame.alpha","mp5.minigame.delta"],"minigame_time_limit_frames":3600,)"
    R"("seed":"0123456789abcdef","star_cost":30,"starting_coins":30,"starting_stars":0,"title":"mp5",)"
    R"("turn_count":25,"version":1})";

constexpr std::string_view kMinimalBytes = R"({"format":"mpt.resolved_ruleset","seed":"0000000000000000","title":"mp4","version":1})";

std::string encode(const Resolution& r) {
  std::variant<std::string, Result> out = encode_canonical_ruleset(r);
  if (const Result* bad = std::get_if<Result>(&out)) FAIL(bad->error());
  return std::get<std::string>(out);
}

std::string refusal(const Resolution& r) {
  std::variant<std::string, Result> out = encode_canonical_ruleset(r);
  const Result* bad = std::get_if<Result>(&out);
  REQUIRE(bad != nullptr);
  return bad->error();
}

std::string decode_error(std::string_view bytes) {
  std::variant<TitledRuleset, Result> out = decode_canonical_ruleset(bytes);
  const Result* bad = std::get_if<Result>(&out);
  REQUIRE(bad != nullptr);
  return bad->error();
}

// A pool big enough that the encoding passes kMaxCanonicalRulesetBytes.
std::vector<MinigameId> big_pool() {
  std::vector<MinigameId> pool;
  for (int i = 0; i < 3000; ++i) pool.push_back(*ContentId::parse("mp4.minigame.m" + std::to_string(100000 + i)));
  return pool;
}

}  // namespace

TEST_CASE("canonical bytes are pinned") {
  CHECK(encode(sample()) == kSampleBytes);
  CHECK(to_hex(canonical_ruleset_digest(kSampleBytes)) == "9a1b45f801a42fcf1fa6ad67b1c6d16730fd2cbba6050c58c239491e090c6a1f");

  Resolution empty;
  empty.title = TitleId::mp4;
  CHECK(encode(empty) == kMinimalBytes);
  CHECK(to_hex(canonical_ruleset_digest(kMinimalBytes)) == "31bda65df658120819e80b5dc240526a2362550d877e0f4c3605314823c13ce0");
}

TEST_CASE("the digest covers every field") {
  const Sha256Digest base = canonical_ruleset_digest(encode(sample()));
  auto differs = [&](auto change) {
    Resolution r = sample();
    change(r);
    return canonical_ruleset_digest(encode(r)) != base;
  };
  CHECK(differs([](Resolution& r) { r.title = TitleId::mp6; r.rules.board.reset(); r.rules.minigame_pool.clear(); }));
  CHECK(differs([](Resolution& r) { r.rules.seed ^= 1; }));
  CHECK(differs([](Resolution& r) { r.rules.board.reset(); }));
  CHECK(differs([](Resolution& r) { r.rules.turn_count = 20; }));
  CHECK(differs([](Resolution& r) { r.rules.starting_coins.reset(); }));
  CHECK(differs([](Resolution& r) { r.rules.star_cost = 31; }));
  CHECK(differs([](Resolution& r) { r.rules.starting_stars = 1; }));
  CHECK(differs([](Resolution& r) { r.rules.bonus_stars = true; }));
  CHECK(differs([](Resolution& r) { r.rules.minigame_time_limit_frames.reset(); }));
  CHECK(differs([](Resolution& r) { r.rules.minigame_pool.pop_back(); }));
}

TEST_CASE("encode refuses a struct that is not canonical (D-1)") {
  auto change = [](auto f) {
    Resolution r = sample();
    f(r);
    return r;
  };
  CHECK(refusal(change([](Resolution& r) { std::swap(r.rules.minigame_pool[0], r.rules.minigame_pool[1]); })).find("sorted") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.minigame_pool[1] = r.rules.minigame_pool[0]; })).find("duplicates") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.minigame_pool.push_back(*ContentId::parse("mp6.minigame.zulu")); })).find("pool") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.minigame_pool.push_back(*ContentId::parse("mp5.board.zulu")); })).find("pool") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.board = *ContentId::parse("mp6.board.north"); })).find("board") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.board = *ContentId::parse("mp5.minigame.north"); })).find("board") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.star_cost = -5; })).find("star cost") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.starting_coins = -1; })).find("coins") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.starting_stars = static_cast<std::int32_t>(kMaxCanonicalCount + 1); })).find("stars") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.turn_count = 0; })).find("turn") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.rules.minigame_time_limit_frames = 0u; })).find("time limit") != std::string::npos);
  CHECK(refusal(change([](Resolution& r) { r.title = static_cast<TitleId>(10); r.rules.board.reset(); r.rules.minigame_pool.clear(); })).find("mp1-mp10") != std::string::npos);
  Resolution big;
  big.title = TitleId::mp4;
  big.rules.minigame_pool = big_pool();
  CHECK(refusal(big).find("too large") != std::string::npos);
}

TEST_CASE("decode round-trips and refuses anything else") {
  auto parsed = decode_canonical_ruleset(kSampleBytes);
  REQUIRE(std::holds_alternative<Resolution>(parsed));
  CHECK(same(std::get<Resolution>(parsed), sample()));
  check_round_trip(sample());

  const std::string good(kSampleBytes);
  auto refused = [](std::string bytes) { return std::holds_alternative<Result>(decode_canonical_ruleset(bytes)); };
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
  CHECK(refused(with(R"("version":1)", R"("version":0)")));
  CHECK(refused(with(R"("version":1)", R"("version":2)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":025)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":25,"turn_count":25)")));
  CHECK(refused(with(R"("mp5.board.north")", R"("mp5.board.nor\u0074h")")));
  CHECK(refused(with(R"("title":"mp5")", R"("title":"mp5","zzz":1)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":99999999)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":25.0)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":"25")")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":-1)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":-0)")));
  CHECK(refused(with(R"("turn_count":25)", R"("turn_count":0)")));
  CHECK(refused(with(R"("star_cost":30)", R"("star_cost":-30)")));
  CHECK(refused(with(R"("minigame_time_limit_frames":3600)", R"("minigame_time_limit_frames":0)")));
  CHECK(refused(std::string(70000, ' ')));
}

TEST_CASE("decode refuses titles outside mp1-mp10") {
  std::string bytes(kMinimalBytes);
  for (const char* t : {"smp", "mpss", "mp11", "mp0"}) {
    INFO(t);
    std::string s = bytes;
    s.replace(s.find("mp4"), 3, t);
    CHECK(decode_error(s).find("unknown title") != std::string::npos);
  }
}

TEST_CASE("decode refuses a well-formed encoding over the size limit") {
  // Built by hand: the encoder refuses to produce it.
  std::string bytes = R"({"format":"mpt.resolved_ruleset","minigame_pool":[)";
  const std::vector<MinigameId> pool = big_pool();
  for (std::size_t i = 0; i < pool.size(); ++i) bytes += (i > 0 ? ",\"" : "\"") + pool[i].str() + "\"";
  bytes += R"(],"seed":"0000000000000000","title":"mp4","version":1})";
  REQUIRE(bytes.size() > kMaxCanonicalRulesetBytes);
  CHECK(decode_error(bytes) == "resolved ruleset is too large");
}

TEST_CASE("error messages echo at most 64 characters of a peer's key") {
  const std::string long_key(100, 'k');
  const std::string message = decode_error(R"({")" + long_key + R"(":1})");
  CHECK(message.find(std::string(64, 'k')) != std::string::npos);
  CHECK(message.find(std::string(65, 'k')) == std::string::npos);
}

TEST_CASE("resolving the same ruleset with the same seed gives the same bytes") {
  std::vector<TitleRules> titles = {synthetic_title()};
  std::vector<TitleId> installed = {TitleId::mp5};
  const Ruleset r = parse_ok(ruleset_json(
      R"(,"boards":{"pool":["mp5.board.north","mp5.board.south"],"selection":"random"},"length":{"turns":30},
          "minigames":{"exclude":{"tags":["mash"]}})"));
  ResolveOutcome a = resolve_ruleset(r, titles, installed, 99);
  ResolveOutcome b = resolve_ruleset(parse_ok(to_json(r)), titles, installed, 99);
  REQUIRE(a.resolution);
  REQUIRE(b.resolution);
  CHECK(encode(*a.resolution) == encode(*b.resolution));
  check_round_trip(*a.resolution);
}

}  // namespace mpt::rules::test
