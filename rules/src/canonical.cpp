// Canonical bytes of a resolved ruleset (mpt/rules/canonical.h).
#include "mpt/rules/canonical.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <span>

namespace mpt::rules {
namespace {

// Content IDs and title IDs are [a-z0-9_.] only (ContentId::parse), so no string needs escaping.
void key(std::string& out, const char* k) {
  if (out.size() > 1) out += ',';
  out += '"';
  out += k;
  out += "\":";
}

void str(std::string& out, std::string_view s) {
  out += '"';
  out += s;
  out += '"';
}

std::string hex16(std::uint64_t v) {
  static const char* digits = "0123456789abcdef";
  std::string s(16, '0');
  for (int i = 15; i >= 0; --i) {
    s[static_cast<std::size_t>(i)] = digits[v & 0xf];
    v >>= 4;
  }
  return s;
}

}  // namespace

std::string canonical_bytes(const Resolution& resolution) {
  const ResolvedRuleset& r = resolution.rules;
  std::vector<std::string> pool;
  for (const MinigameId& m : r.minigame_pool) pool.push_back(m.str());
  std::sort(pool.begin(), pool.end());
  pool.erase(std::unique(pool.begin(), pool.end()), pool.end());

  // Keys in byte order.
  std::string out = "{";
  if (r.board) {
    key(out, "board");
    str(out, r.board->str());
  }
  if (r.bonus_stars) {
    key(out, "bonus_stars");
    out += *r.bonus_stars ? "true" : "false";
  }
  key(out, "format");
  str(out, "mpt.resolved_ruleset");
  if (!pool.empty()) {
    key(out, "minigame_pool");
    out += '[';
    for (std::size_t i = 0; i < pool.size(); ++i) {
      if (i > 0) out += ',';
      str(out, pool[i]);
    }
    out += ']';
  }
  if (r.minigame_time_limit_frames) {
    key(out, "minigame_time_limit_frames");
    out += std::to_string(*r.minigame_time_limit_frames);
  }
  key(out, "seed");
  str(out, hex16(r.seed));
  if (r.star_cost) {
    key(out, "star_cost");
    out += std::to_string(*r.star_cost);
  }
  if (r.starting_coins) {
    key(out, "starting_coins");
    out += std::to_string(*r.starting_coins);
  }
  if (r.starting_stars) {
    key(out, "starting_stars");
    out += std::to_string(*r.starting_stars);
  }
  key(out, "title");
  str(out, to_string(resolution.title));
  if (r.turn_count) {
    key(out, "turn_count");
    out += std::to_string(*r.turn_count);
  }
  key(out, "version");
  out += std::to_string(kCanonicalResolvedVersion);
  out += '}';
  return out;
}

Sha256Digest ruleset_hash(const Resolution& resolution) {
  const std::string bytes = canonical_bytes(resolution);
  return Sha256::of(std::as_bytes(std::span<const char>(bytes.data(), bytes.size())));
}

std::variant<Resolution, Result> parse_canonical(std::string_view bytes) {
  using nlohmann::json;
  constexpr std::size_t kMaxBytes = 64 * 1024;  // a v0 resolution is a few KiB at most
  if (bytes.size() > kMaxBytes) return Result::failure("resolved ruleset is too large");
  json j;
  try {
    j = json::parse(bytes.begin(), bytes.end());
  } catch (const json::parse_error&) {
    return Result::failure("resolved ruleset is not valid JSON");
  }
  Resolution out;
  try {
    if (!j.is_object()) return Result::failure("resolved ruleset is not an object");
    for (const auto& [k, v] : j.items()) {
      static const char* const known[] = {"board", "bonus_stars", "format", "minigame_pool", "minigame_time_limit_frames",
                                          "seed",  "star_cost",   "starting_coins", "starting_stars", "title", "turn_count",
                                          "version"};
      if (std::find_if(std::begin(known), std::end(known), [&](const char* n) { return k == n; }) == std::end(known))
        return Result::failure("resolved ruleset has an unknown key '" + k + "'");
    }
    if (j.at("format") != "mpt.resolved_ruleset") return Result::failure("not a resolved ruleset");
    if (j.at("version") != kCanonicalResolvedVersion) return Result::failure("unsupported resolved ruleset version");
    const std::optional<TitleId> title = parse_title_id(j.at("title").get<std::string>());
    if (!title) return Result::failure("resolved ruleset names an unknown title");
    out.title = *title;
    const std::string seed = j.at("seed").get<std::string>();
    if (seed.size() != 16) return Result::failure("resolved ruleset seed is not 16 hex digits");
    for (char c : seed) {
      const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      if (!hex) return Result::failure("resolved ruleset seed is not 16 lowercase hex digits");
      out.rules.seed = (out.rules.seed << 4) | static_cast<std::uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    auto content = [&](const json& v, std::string_view kind) -> std::optional<ContentId> {
      std::optional<ContentId> id = ContentId::parse(v.get<std::string>());
      if (!id || id->title() != out.title || id->kind() != kind) return std::nullopt;
      return id;
    };
    auto int32 = [](const json& v) -> std::optional<std::int32_t> {
      if (!v.is_number_integer()) return std::nullopt;
      const auto x = v.get<std::int64_t>();
      if (x < 0 || x > 1000000) return std::nullopt;
      return static_cast<std::int32_t>(x);
    };
    if (j.contains("board")) {
      out.rules.board = content(j["board"], "board");
      if (!out.rules.board) return Result::failure("resolved ruleset has a bad board");
    }
    if (j.contains("bonus_stars")) out.rules.bonus_stars = j["bonus_stars"].get<bool>();
    if (j.contains("minigame_pool")) {
      for (const json& m : j["minigame_pool"]) {
        std::optional<ContentId> id = content(m, "minigame");
        if (!id) return Result::failure("resolved ruleset has a bad minigame");
        out.rules.minigame_pool.push_back(*id);
      }
    }
    if (j.contains("minigame_time_limit_frames")) {
      const std::optional<std::int32_t> v = int32(j["minigame_time_limit_frames"]);
      if (!v || *v == 0) return Result::failure("resolved ruleset has a bad time limit");
      out.rules.minigame_time_limit_frames = static_cast<std::uint32_t>(*v);
    }
    const std::pair<const char*, std::optional<std::int32_t> ResolvedRuleset::*> ints[] = {
        {"star_cost", &ResolvedRuleset::star_cost},
        {"starting_coins", &ResolvedRuleset::starting_coins},
        {"starting_stars", &ResolvedRuleset::starting_stars},
        {"turn_count", &ResolvedRuleset::turn_count},
    };
    for (const auto& [name, field] : ints) {
      if (!j.contains(name)) continue;
      out.rules.*field = int32(j[name]);
      if (!(out.rules.*field)) return Result::failure(std::string("resolved ruleset has a bad ") + name);
    }
  } catch (const json::exception&) {
    return Result::failure("resolved ruleset has a value of the wrong type");
  }
  if (canonical_bytes(out) != bytes) return Result::failure("resolved ruleset is not in canonical form");
  return out;
}

}  // namespace mpt::rules
