// Canonical bytes of a resolved ruleset (mpt/core/ruleset.h, ADR 0016). Handwritten: no JSON library.
#include "mpt/core/ruleset.h"

#include <algorithm>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "canonical_io.h"
#include "mpt/core/content_id.h"

namespace mpt {
namespace {

using namespace canonical_io;

static_assert(kSeats == kMaxPlayers);

// Error messages never echo more than this much of a peer's input.
constexpr std::size_t kMaxEcho = 64;

std::string echo(std::string_view s) {
  return s.size() <= kMaxEcho ? std::string(s) : std::string(s.substr(0, kMaxEcho)) + "...";
}

void key(std::string& out, const char* k) {
  if (out.size() > 1) out += ',';
  write_string(out, k);
  out += ':';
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

// mp1-mp10, for a TitleId cast from a number.
bool project_title(TitleId t) { return static_cast<unsigned>(t) <= static_cast<unsigned>(TitleId::mp10); }

bool id_of(const ContentId& id, TitleId title, std::string_view kind) {
  return id.title() == title && id.kind() == kind && plain_string(id.str(), kMaxIdChars);
}

bool count_ok(std::int64_t v, std::int64_t min) { return v >= min && v <= kMaxCanonicalCount; }

// Set only when the scalar is not, and only when the seats differ, so one meaning has one encoding.
Result check_per_seat(const std::optional<PerSeat>& seats, const std::optional<std::int32_t>& scalar, const char* what) {
  if (!seats) return Result::success();
  if (scalar) return Result::failure(std::string(what) + " are set both for all seats and per seat");
  for (std::int32_t v : *seats)
    if (!count_ok(v, 0)) return Result::failure(std::string("per-seat ") + what + " are out of range");
  if (std::all_of(seats->begin(), seats->end(), [&](std::int32_t v) { return v == seats->front(); }))
    return Result::failure(std::string("per-seat ") + what + " are equal, which is the all-seats value");
  return Result::success();
}

Result check_title_options(const TitledRuleset& ruleset) {
  const std::vector<TitleOption>& options = ruleset.rules.title_options;
  for (std::size_t i = 0; i < options.size(); ++i) {
    const std::optional<ContentId> id = ContentId::parse(options[i].key);
    if (!id || !id_of(*id, ruleset.title, "option")) return Result::failure("a title option key is not an option of the ruleset's title");
    if (i > 0 && !(options[i - 1].key < options[i].key)) return Result::failure("title options are not sorted without duplicates");
    if (const std::int64_t* v = std::get_if<std::int64_t>(&options[i].value); v && !int_in_range(*v))
      return Result::failure("a title option integer is out of range");
    if (const std::string* s = std::get_if<std::string>(&options[i].value); s && !plain_string(*s, kMaxOptionStringChars))
      return Result::failure("a title option string is not [a-z0-9_.]{1,64}");
  }
  return Result::success();
}

Seats to_seats(const PerSeat& in) {
  Seats out{};
  std::copy(in.begin(), in.end(), out.begin());
  return out;
}

bool write_option_value(std::string& out, const TitleOption& option) {
  if (const bool* b = std::get_if<bool>(&option.value)) {
    out += *b ? "true" : "false";
    return true;
  }
  if (const std::int64_t* v = std::get_if<std::int64_t>(&option.value)) return write_int(out, *v);
  write_string(out, std::get<std::string>(option.value));
  return true;
}

// '{' key ':' value (',' key ':' value)* '}'. Order, duplicates and the empty object are left to the
// re-encode in decode_canonical_ruleset.
std::optional<std::vector<TitleOption>> read_title_options(Reader& in) {
  if (!in.eat('{')) return std::nullopt;
  std::vector<TitleOption> out;
  if (in.eat('}')) return out;
  do {
    std::optional<std::string> k = in.string(kMaxIdChars);
    if (!k || !in.eat(':')) return std::nullopt;
    TitleOption option;
    option.key = std::move(*k);
    if (in.peek('"')) {
      std::optional<std::string> s = in.string(kMaxOptionStringChars);
      if (!s) return std::nullopt;
      option.value = std::move(*s);
    } else if (const std::optional<bool> b = in.boolean()) {
      option.value = *b;
    } else if (const std::optional<std::int64_t> v = in.integer()) {
      option.value = *v;
    } else {
      return std::nullopt;
    }
    out.push_back(std::move(option));
  } while (in.eat(','));
  if (!in.eat('}')) return std::nullopt;
  return out;
}

}  // namespace

std::variant<std::string, Result> encode_canonical_ruleset(const TitledRuleset& ruleset) {
  const ResolvedRuleset& r = ruleset.rules;
  if (!project_title(ruleset.title)) return Result::failure("not a project title (mp1-mp10)");
  if (r.board && !id_of(*r.board, ruleset.title, "board")) return Result::failure("board is not a board of the ruleset's title");
  for (std::size_t i = 0; i < r.minigame_pool.size(); ++i) {
    if (!id_of(r.minigame_pool[i], ruleset.title, "minigame"))
      return Result::failure("minigame pool holds an ID that is not a minigame of the ruleset's title");
    if (i > 0 && !(r.minigame_pool[i - 1].str() < r.minigame_pool[i].str()))
      return Result::failure("minigame pool is not sorted without duplicates");
  }
  if (r.minigame_time_limit_frames && !count_ok(*r.minigame_time_limit_frames, 1))
    return Result::failure("minigame time limit is out of range");
  if (r.turn_count && !count_ok(*r.turn_count, 1)) return Result::failure("turn count is out of range");
  if (r.star_cost && !count_ok(*r.star_cost, 0)) return Result::failure("star cost is out of range");
  if (r.starting_coins && !count_ok(*r.starting_coins, 0)) return Result::failure("starting coins are out of range");
  if (r.starting_stars && !count_ok(*r.starting_stars, 0)) return Result::failure("starting stars are out of range");
  if (Result r1 = check_per_seat(r.starting_coins_per_seat, r.starting_coins, "starting coins"); !r1) return r1;
  if (Result r2 = check_per_seat(r.starting_stars_per_seat, r.starting_stars, "starting stars"); !r2) return r2;
  if (Result r3 = check_title_options(ruleset); !r3) return r3;

  // Keys in byte order. The checks above keep every integer in range, so `ok` stays true.
  bool ok = true;
  std::string out = "{";
  if (r.board) {
    key(out, "board");
    write_string(out, r.board->str());
  }
  if (r.bonus_stars) {
    key(out, "bonus_stars");
    out += *r.bonus_stars ? "true" : "false";
  }
  key(out, "format");
  write_string(out, "mpt.resolved_ruleset");
  if (!r.minigame_pool.empty()) {
    key(out, "minigame_pool");
    out += '[';
    for (std::size_t i = 0; i < r.minigame_pool.size(); ++i) {
      if (i > 0) out += ',';
      write_string(out, r.minigame_pool[i].str());
    }
    out += ']';
  }
  if (r.minigame_time_limit_frames) {
    key(out, "minigame_time_limit_frames");
    ok = write_int(out, *r.minigame_time_limit_frames) && ok;
  }
  key(out, "seed");
  write_string(out, hex16(r.seed));
  if (r.star_cost) {
    key(out, "star_cost");
    ok = write_int(out, *r.star_cost) && ok;
  }
  if (r.starting_coins) {
    key(out, "starting_coins");
    ok = write_int(out, *r.starting_coins) && ok;
  }
  if (r.starting_coins_per_seat) {
    key(out, "starting_coins_per_seat");
    ok = write_seats(out, to_seats(*r.starting_coins_per_seat)) && ok;
  }
  if (r.starting_stars) {
    key(out, "starting_stars");
    ok = write_int(out, *r.starting_stars) && ok;
  }
  if (r.starting_stars_per_seat) {
    key(out, "starting_stars_per_seat");
    ok = write_seats(out, to_seats(*r.starting_stars_per_seat)) && ok;
  }
  key(out, "title");
  write_string(out, to_string(ruleset.title));
  if (!r.title_options.empty()) {
    key(out, "title_options");
    for (std::size_t i = 0; i < r.title_options.size(); ++i) {
      out += i == 0 ? '{' : ',';
      write_string(out, r.title_options[i].key);
      out += ':';
      ok = write_option_value(out, r.title_options[i]) && ok;
    }
    out += '}';
  }
  if (r.turn_count) {
    key(out, "turn_count");
    ok = write_int(out, *r.turn_count) && ok;
  }
  key(out, "version");
  ok = write_int(out, kResolvedRulesetVersion) && ok;
  out += '}';
  if (!ok) return Result::failure("resolved ruleset holds an integer out of range");
  if (out.size() > kMaxCanonicalRulesetBytes) return Result::failure("resolved ruleset is too large");
  return out;
}

Sha256Digest canonical_ruleset_digest(std::string_view canonical_bytes) {
  return Sha256::of(std::as_bytes(std::span<const char>(canonical_bytes.data(), canonical_bytes.size())));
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
  std::optional<Seats> coins_per_seat, stars_per_seat;
  std::optional<std::vector<TitleOption>> title_options;
  bool first = true;
  while (!in.peek('}')) {
    if (!first && !in.eat(',')) return Result::failure("resolved ruleset is malformed");
    first = false;
    const std::optional<std::string> k = in.string(kMaxIdChars);
    if (!k || !in.eat(':')) return Result::failure("resolved ruleset is malformed");
    bool ok = true;
    if (*k == "board" && !board) ok = (board = in.string(kMaxIdChars)).has_value();
    else if (*k == "bonus_stars" && !bonus_stars) ok = (bonus_stars = in.boolean()).has_value();
    else if (*k == "format" && !format) ok = (format = in.string(kMaxIdChars)).has_value();
    else if (*k == "minigame_pool" && !pool) ok = (pool = in.strings(kMaxIdChars)).has_value();
    else if (*k == "minigame_time_limit_frames" && !time_limit) ok = (time_limit = in.integer()).has_value();
    else if (*k == "seed" && !seed) ok = (seed = in.string(16)).has_value();
    else if (*k == "star_cost" && !star_cost) ok = (star_cost = in.integer()).has_value();
    else if (*k == "starting_coins" && !starting_coins) ok = (starting_coins = in.integer()).has_value();
    else if (*k == "starting_stars" && !starting_stars) ok = (starting_stars = in.integer()).has_value();
    else if (*k == "starting_coins_per_seat" && !coins_per_seat) ok = (coins_per_seat = in.seats()).has_value();
    else if (*k == "starting_stars_per_seat" && !stars_per_seat) ok = (stars_per_seat = in.seats()).has_value();
    else if (*k == "title_options" && !title_options) ok = (title_options = read_title_options(in)).has_value();
    else if (*k == "title" && !title) ok = (title = in.string(kMaxIdChars)).has_value();
    else if (*k == "turn_count" && !turn_count) ok = (turn_count = in.integer()).has_value();
    else if (*k == "version" && !version) ok = (version = in.integer()).has_value();
    else return Result::failure("resolved ruleset has an unknown or repeated key '" + echo(*k) + "'");
    if (!ok) return Result::failure("resolved ruleset has a bad value for '" + echo(*k) + "'");
  }
  if (!in.eat('}') || !in.at_end()) return Result::failure("resolved ruleset is malformed");

  if (format != "mpt.resolved_ruleset") return Result::failure("not a resolved ruleset");
  if (!version || *version != kResolvedRulesetVersion) return Result::failure("unsupported resolved ruleset version");
  if (!title) return Result::failure("resolved ruleset names no title");
  const std::optional<TitleId> t = parse_title_id(*title);
  if (!t || !project_title(*t)) return Result::failure("resolved ruleset names an unknown title");
  TitledRuleset out;
  out.title = *t;

  if (!seed || seed->size() != 16) return Result::failure("resolved ruleset seed is not 16 hex digits");
  for (char c : *seed) {
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!hex) return Result::failure("resolved ruleset seed is not 16 lowercase hex digits");
    out.rules.seed = (out.rules.seed << 4) | static_cast<std::uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
  }
  if (board) {
    out.rules.board = ContentId::parse(*board);
    if (!out.rules.board) return Result::failure("resolved ruleset has a bad board");
  }
  out.rules.bonus_stars = bonus_stars;
  if (pool) {
    for (const std::string& m : *pool) {
      std::optional<ContentId> id = ContentId::parse(m);
      if (!id) return Result::failure("resolved ruleset has a bad minigame");
      out.rules.minigame_pool.push_back(*id);
    }
  }
  // Out-of-range values are refused by the re-encode below; only the narrowing needs a check here.
  auto narrow = [](const std::optional<std::int64_t>& v) -> std::optional<std::int32_t> {
    if (!v) return std::nullopt;
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(*v, -1, kMaxCanonicalCount + 1));
  };
  if (time_limit) out.rules.minigame_time_limit_frames = static_cast<std::uint32_t>(std::max<std::int32_t>(*narrow(time_limit), 0));
  out.rules.star_cost = narrow(star_cost);
  out.rules.starting_coins = narrow(starting_coins);
  out.rules.starting_stars = narrow(starting_stars);
  out.rules.turn_count = narrow(turn_count);
  auto narrow_seats = [&](const std::optional<Seats>& v) -> std::optional<PerSeat> {
    if (!v) return std::nullopt;
    PerSeat seats{};
    for (std::size_t i = 0; i < seats.size(); ++i) seats[i] = *narrow((*v)[i]);
    return seats;
  };
  out.rules.starting_coins_per_seat = narrow_seats(coins_per_seat);
  out.rules.starting_stars_per_seat = narrow_seats(stars_per_seat);
  if (title_options) out.rules.title_options = std::move(*title_options);

  // Every rule of form and range: the struct must encode, and to exactly these bytes.
  std::variant<std::string, Result> again = encode_canonical_ruleset(out);
  if (const Result* bad = std::get_if<Result>(&again)) return Result::failure("resolved ruleset refused: " + bad->error());
  if (std::get<std::string>(again) != bytes) return Result::failure("resolved ruleset is not in canonical form");
  return out;
}

}  // namespace mpt
