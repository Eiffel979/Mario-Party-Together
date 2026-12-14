// Canonical bytes of a resolved ruleset (mpt/rules/canonical.h). Handwritten and dependent on core
// only, so it can move into core unchanged (ADR 0016).
#include "mpt/rules/canonical.h"

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "mpt/core/content_id.h"

namespace mpt {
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

// A reader for the subset of JSON the encoder writes: an object of string keys whose values are
// strings of [a-z0-9_.], non-negative integers, true/false, or arrays of such strings. Anything else
// fails. Canonical form (order, sorting, no duplicates) is checked afterwards by re-encoding.
class Reader {
 public:
  explicit Reader(std::string_view in) : in_(in) {}

  bool eat(char c) {
    if (pos_ < in_.size() && in_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }
  bool at_end() const { return pos_ == in_.size(); }
  bool peek(char c) const { return pos_ < in_.size() && in_[pos_] == c; }

  std::optional<std::string> string() {
    if (!eat('"')) return std::nullopt;
    const std::size_t start = pos_;
    while (pos_ < in_.size() && in_[pos_] != '"') {
      const char c = in_[pos_];
      const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
      if (!ok) return std::nullopt;
      ++pos_;
    }
    if (!eat('"')) return std::nullopt;
    return std::string(in_.substr(start, pos_ - start - 1));
  }

  // 0 to 9999999 (seven digits), no sign, no leading zero.
  std::optional<std::int64_t> integer() {
    const std::size_t start = pos_;
    std::int64_t v = 0;
    while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
      if (pos_ - start == 7) return std::nullopt;
      v = v * 10 + (in_[pos_] - '0');
      ++pos_;
    }
    if (pos_ == start || (in_[start] == '0' && pos_ - start > 1)) return std::nullopt;
    return v;
  }

  std::optional<bool> boolean() {
    if (in_.substr(pos_, 4) == "true") {
      pos_ += 4;
      return true;
    }
    if (in_.substr(pos_, 5) == "false") {
      pos_ += 5;
      return false;
    }
    return std::nullopt;
  }

  std::optional<std::vector<std::string>> strings() {
    if (!eat('[')) return std::nullopt;
    std::vector<std::string> out;
    if (eat(']')) return out;
    do {
      std::optional<std::string> s = string();
      if (!s) return std::nullopt;
      out.push_back(std::move(*s));
    } while (eat(','));
    if (!eat(']')) return std::nullopt;
    return out;
  }

 private:
  std::string_view in_;
  std::size_t pos_ = 0;
};

std::optional<std::int32_t> small(const std::optional<std::int64_t>& v) {
  if (!v || *v > 1000000) return std::nullopt;
  return static_cast<std::int32_t>(*v);
}

std::optional<ContentId> content(const std::optional<std::string>& text, TitleId title, std::string_view kind) {
  if (!text) return std::nullopt;
  std::optional<ContentId> id = ContentId::parse(*text);
  if (!id || id->title() != title || id->kind() != kind) return std::nullopt;
  return id;
}

}  // namespace

std::string encode_canonical_ruleset(const TitledRuleset& ruleset) {
  const ResolvedRuleset& r = ruleset.rules;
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
  str(out, to_string(ruleset.title));
  if (r.turn_count) {
    key(out, "turn_count");
    out += std::to_string(*r.turn_count);
  }
  key(out, "version");
  out += std::to_string(kResolvedRulesetVersion);
  out += '}';
  return out;
}

Sha256Digest canonical_ruleset_digest(const TitledRuleset& ruleset) {
  const std::string bytes = encode_canonical_ruleset(ruleset);
  return Sha256::of(std::as_bytes(std::span<const char>(bytes.data(), bytes.size())));
}

std::variant<TitledRuleset, Result> decode_canonical_ruleset(std::string_view bytes) {
  if (bytes.size() > kMaxCanonicalRulesetBytes) return Result::failure("resolved ruleset is too large");
  Reader in(bytes);
  if (!in.eat('{')) return Result::failure("resolved ruleset is not an object");

  // Values first, by key; checked against the title once it is known (it comes late in key order).
  std::optional<std::string> board, format, seed, title;
  std::optional<bool> bonus_stars;
  std::optional<std::vector<std::string>> pool;
  std::optional<std::int64_t> time_limit, star_cost, starting_coins, starting_stars, turn_count, version;
  bool first = true;
  while (!in.peek('}')) {
    if (!first && !in.eat(',')) return Result::failure("resolved ruleset is malformed");
    first = false;
    const std::optional<std::string> k = in.string();
    if (!k || !in.eat(':')) return Result::failure("resolved ruleset is malformed");
    bool ok = true;
    if (*k == "board" && !board) ok = (board = in.string()).has_value();
    else if (*k == "bonus_stars" && !bonus_stars) ok = (bonus_stars = in.boolean()).has_value();
    else if (*k == "format" && !format) ok = (format = in.string()).has_value();
    else if (*k == "minigame_pool" && !pool) ok = (pool = in.strings()).has_value();
    else if (*k == "minigame_time_limit_frames" && !time_limit) ok = (time_limit = in.integer()).has_value();
    else if (*k == "seed" && !seed) ok = (seed = in.string()).has_value();
    else if (*k == "star_cost" && !star_cost) ok = (star_cost = in.integer()).has_value();
    else if (*k == "starting_coins" && !starting_coins) ok = (starting_coins = in.integer()).has_value();
    else if (*k == "starting_stars" && !starting_stars) ok = (starting_stars = in.integer()).has_value();
    else if (*k == "title" && !title) ok = (title = in.string()).has_value();
    else if (*k == "turn_count" && !turn_count) ok = (turn_count = in.integer()).has_value();
    else if (*k == "version" && !version) ok = (version = in.integer()).has_value();
    else return Result::failure("resolved ruleset has an unknown or repeated key '" + *k + "'");
    if (!ok) return Result::failure("resolved ruleset has a bad value for '" + *k + "'");
  }
  if (!in.eat('}') || !in.at_end()) return Result::failure("resolved ruleset is malformed");

  if (format != "mpt.resolved_ruleset") return Result::failure("not a resolved ruleset");
  if (!version || *version != kResolvedRulesetVersion) return Result::failure("unsupported resolved ruleset version");
  if (!title) return Result::failure("resolved ruleset names no title");
  const std::optional<TitleId> t = parse_title_id(*title);
  if (!t) return Result::failure("resolved ruleset names an unknown title");
  TitledRuleset out;
  out.title = *t;

  if (!seed || seed->size() != 16) return Result::failure("resolved ruleset seed is not 16 hex digits");
  for (char c : *seed) {
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!hex) return Result::failure("resolved ruleset seed is not 16 lowercase hex digits");
    out.rules.seed = (out.rules.seed << 4) | static_cast<std::uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
  }
  if (board) {
    out.rules.board = content(board, out.title, "board");
    if (!out.rules.board) return Result::failure("resolved ruleset has a bad board");
  }
  out.rules.bonus_stars = bonus_stars;
  if (pool) {
    for (const std::string& m : *pool) {
      std::optional<ContentId> id = content(m, out.title, "minigame");
      if (!id) return Result::failure("resolved ruleset has a bad minigame");
      out.rules.minigame_pool.push_back(*id);
    }
  }
  if (time_limit) {
    const std::optional<std::int32_t> v = small(time_limit);
    if (!v || *v == 0) return Result::failure("resolved ruleset has a bad time limit");
    out.rules.minigame_time_limit_frames = static_cast<std::uint32_t>(*v);
  }
  const std::pair<const std::optional<std::int64_t>*, std::optional<std::int32_t> ResolvedRuleset::*> ints[] = {
      {&star_cost, &ResolvedRuleset::star_cost},
      {&starting_coins, &ResolvedRuleset::starting_coins},
      {&starting_stars, &ResolvedRuleset::starting_stars},
      {&turn_count, &ResolvedRuleset::turn_count},
  };
  for (const auto& [value, field] : ints) {
    if (!*value) continue;
    out.rules.*field = small(*value);
    if (!(out.rules.*field)) return Result::failure("resolved ruleset has an integer out of range");
  }
  // Order of keys, sorting and uniqueness of the pool, and every other detail of form.
  if (encode_canonical_ruleset(out) != bytes) return Result::failure("resolved ruleset is not in canonical form");
  return out;
}

}  // namespace mpt
