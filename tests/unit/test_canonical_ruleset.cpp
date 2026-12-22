// Canonical bytes and digest of a resolved ruleset: pinned, so a change on any machine or compiler is
// caught; strict on input; and the encoder refuses what it cannot encode (ADR 0016 ruling D-1).
#include "mpt/core/ruleset.h"

#include <doctest/doctest.h>

#include <limits>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mpt/core/rng.h"

namespace mpt {
namespace {

using Resolution = TitledRuleset;  // the name rules/ uses

bool same(const TitledRuleset& a, const TitledRuleset& b) { return a == b; }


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

void check_round_trip(const Resolution& r) {
  std::variant<TitledRuleset, Result> back = decode_canonical_ruleset(encode(r));
  if (const Result* bad = std::get_if<Result>(&back)) FAIL(bad->error());
  CHECK(std::get<TitledRuleset>(back) == r);
}

// Every form the fields added by P2-03 can take.
Resolution v1_sample() {
  Resolution r;
  r.title = TitleId::mp5;
  r.rules.seed = 255;
  r.rules.starting_coins_per_seat = PerSeat{10, 20, 30, 40};
  r.rules.starting_stars_per_seat = PerSeat{0, 1, 0, 2};
  r.rules.title_options = {{"mp5.option.alpha", std::int64_t{-5}}, {"mp5.option.beta", std::string("slow")}, {"mp5.option.gamma", true}};
  return r;
}

constexpr std::string_view kV1Bytes =
    R"({"format":"mpt.resolved_ruleset","seed":"00000000000000ff","starting_coins_per_seat":[10,20,30,40],)"
    R"("starting_stars_per_seat":[0,1,0,2],"title":"mp5",)"
    R"("title_options":{"mp5.option.alpha":-5,"mp5.option.beta":"slow","mp5.option.gamma":true},"version":1})";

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

// ---- The fields P2-03 added -------------------------------------------------------------

TEST_CASE("per-seat values and title options are pinned") {
  const Resolution r = v1_sample();
  CHECK(encode(r) == kV1Bytes);
  CHECK(to_hex(canonical_ruleset_digest(kV1Bytes)) == "2f022331159260a012b227c333ead0a417fdce731458270cbba58a511ab7dfb3");
  check_round_trip(r);

  // The extremes the encoding can carry.
  Resolution edge;
  edge.title = TitleId::mp10;
  edge.rules.starting_coins_per_seat = PerSeat{0, 0, 0, static_cast<std::int32_t>(kMaxCanonicalCount)};
  edge.rules.title_options = {{"mp10.option.a", std::int64_t{999'999'999'999'999'999}},
                              {"mp10.option.b", std::int64_t{-999'999'999'999'999'999}},
                              {"mp10.option.c", std::string(64, 'z')},
                              {"mp10.option.d", false}};
  check_round_trip(edge);
}

TEST_CASE("encode refuses per-seat values and title options that are not canonical") {
  const auto changed = [](auto f) {
    Resolution r = v1_sample();
    f(r.rules);
    return refusal(r);
  };
  const auto says = [](const std::string& text, const char* part) { return text.find(part) != std::string::npos; };
  CHECK(says(changed([](ResolvedRuleset& r) { r.starting_stars = 1; }), "both"));
  CHECK(says(changed([](ResolvedRuleset& r) { r.starting_coins = 1; }), "both"));
  CHECK(says(changed([](ResolvedRuleset& r) { r.starting_stars_per_seat = PerSeat{2, 2, 2, 2}; }), "equal"));
  CHECK(says(changed([](ResolvedRuleset& r) { r.starting_coins_per_seat = PerSeat{0, 0, 0, 0}; }), "equal"));
  CHECK(says(changed([](ResolvedRuleset& r) { r.starting_stars_per_seat = PerSeat{0, -1, 0, 0}; }), "range"));
  CHECK(says(changed([](ResolvedRuleset& r) { (*r.starting_coins_per_seat)[3] = static_cast<std::int32_t>(kMaxCanonicalCount + 1); }), "range"));
  CHECK(says(changed([](ResolvedRuleset& r) { std::swap(r.title_options[0], r.title_options[1]); }), "sorted"));
  CHECK(says(changed([](ResolvedRuleset& r) { r.title_options[1].key = r.title_options[0].key; }), "duplicates"));
  for (const char* key : {"mp6.option.alpha", "mp5.board.alpha", "mp5.option", "mp5.option.Alpha", "", "mp5.option.a\"b"}) {
    CAPTURE(std::string(key));
    CHECK(says(changed([&](ResolvedRuleset& r) { r.title_options = {{key, true}}; }), "not an option"));
  }
  CHECK(says(changed([](ResolvedRuleset& r) { r.title_options[0].value = std::int64_t{1'000'000'000'000'000'000}; }), "range"));
  CHECK(says(changed([](ResolvedRuleset& r) { r.title_options[0].value = std::numeric_limits<std::int64_t>::min(); }), "range"));
  for (const std::string& value : {std::string(), std::string(65, 'a'), std::string("a b"), std::string("a\"b"), std::string("A")}) {
    CAPTURE(value);
    CHECK(says(changed([&](ResolvedRuleset& r) { r.title_options[0].value = value; }), "string"));
  }
}

TEST_CASE("decode refuses per-seat values and title options in any other form") {
  const auto refused_with = [](std::string_view from, std::string_view to) {
    std::string s(kV1Bytes);
    const std::size_t at = s.find(from);
    REQUIRE(at != std::string::npos);
    s.replace(at, from.size(), to);
    CAPTURE(s);
    CHECK(std::holds_alternative<Result>(decode_canonical_ruleset(s)));
  };
  constexpr std::string_view seats = "[0,1,0,2]";
  for (const char* bad : {"[0,1,0]", "[0,1,0,2,3]", "[1,1,1,1]", "[0,1,0,-2]", "[0,1,0,99999999]", "[0,1,0,4294967298]",
                          "[0, 1,0,2]", "[0,1,0,02]", "[]", "2", "null", "[0,1,0,2"})
    refused_with(seats, bad);
  refused_with(R"("starting_stars_per_seat")", R"("starting_stars":1,"starting_stars_per_seat")");
  constexpr std::string_view options = R"({"mp5.option.alpha":-5,"mp5.option.beta":"slow","mp5.option.gamma":true})";
  for (const char* bad :
       {"{}", "[]", "{", R"({"mp5.option.beta":1,"mp5.option.alpha":1})", R"({"mp5.option.alpha":1,"mp5.option.alpha":1})",
        R"({"mp5.option.alpha":1,})", R"({"mp5.option.alpha":-0})", R"({"mp5.option.alpha":1000000000000000000})",
        R"({"mp5.option.alpha":1.5})", R"({"mp5.option.alpha":null})", R"({"mp5.option.alpha":{}})",
        R"({"mp5.option.alpha":""})", R"({"mp5.option.alpha":"A"})", R"({"mp4.option.alpha":1})", R"({"mp5.board.alpha":1})",
        R"({"alpha":1})", R"({"mp5.option.alpha" :1})"})
    refused_with(options, bad);
}

TEST_CASE("hostile bytes never crash the decoder, and what it accepts re-encodes identically") {
  DeterministicRng rng(2026);
  const auto check = [](const std::string& bytes) {
    const std::variant<TitledRuleset, Result> out = decode_canonical_ruleset(bytes);
    if (const TitledRuleset* r = std::get_if<TitledRuleset>(&out)) CHECK(encode(*r) == bytes);
  };
  for (std::string_view good : {kSampleBytes, kV1Bytes}) {
    for (std::size_t n = 0; n < good.size(); ++n) {
      CAPTURE(n);
      CHECK(std::holds_alternative<Result>(decode_canonical_ruleset(good.substr(0, n))));
    }
    constexpr std::string_view alphabet = R"({}[]:,"-0123456789abcdeftrumps._ )";
    for (int trial = 0; trial < 20000; ++trial) {
      std::string s(good);
      const int edits = 1 + static_cast<int>(rng.below(4));
      for (int i = 0; i < edits; ++i) {
        const std::size_t at = static_cast<std::size_t>(rng.below(s.size()));
        const char c = rng.below(2) == 0 ? alphabet[static_cast<std::size_t>(rng.below(alphabet.size()))]
                                         : static_cast<char>(static_cast<unsigned char>(rng.below(256)));
        switch (rng.below(3)) {
          case 0: s[at] = c; break;
          case 1: s.insert(at, 1, c); break;
          default: s.erase(at, 1); break;
        }
      }
      check(s);
    }
  }
  // Nesting has no meaning here, so depth cannot recurse.
  for (char c : {'{', '[', '"', '-', '9', 'a', '\0', '\xff'}) {
    CHECK(std::holds_alternative<Result>(decode_canonical_ruleset(std::string(kMaxCanonicalRulesetBytes, c))));
    CHECK(std::holds_alternative<Result>(decode_canonical_ruleset("{" + std::string(kMaxCanonicalRulesetBytes - 1, c))));
  }
}

}  // namespace
}  // namespace mpt
