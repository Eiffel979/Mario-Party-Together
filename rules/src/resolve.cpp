// Resolving a ruleset against title rules (mpt/rules/resolve.h).
#include "mpt/rules/resolve.h"

#include <algorithm>
#include <set>
#include <string>
#include <variant>

#include "mpt/core/content_id.h"
#include "mpt/core/rng.h"

namespace mpt::rules {
namespace {

// Separates the board draw from every other use of the session seed ("rulesbrd").
constexpr std::uint64_t kBoardStream = 0x72756c6573627264ull;

// Diagnostic messages are shown to players (the ruleset editor): plain words, display names, and
// no task, phase, ADR or hook references (tests/test_player_text.cpp).
std::string name_of(TitleId t) { return std::string(title_name(t)); }

template <typename T>
bool contains(const std::vector<T>& v, const T& x) {
  return std::find(v.begin(), v.end(), x) != v.end();
}

bool contains(std::span<const TitleId> v, TitleId x) { return std::find(v.begin(), v.end(), x) != v.end(); }

const TitleRules* rules_for(std::span<const TitleRules> titles, TitleId t) {
  for (const TitleRules& r : titles)
    if (r.title == t) return &r;
  return nullptr;
}

std::string at(const std::string& base, std::size_t i) { return base + "/" + std::to_string(i); }

class Resolver {
 public:
  Resolver(const Ruleset& r, std::span<const TitleRules> titles, std::span<const TitleId> installed, std::uint64_t seed,
           Diagnostics& d)
      : r_(r), titles_(titles), installed_(installed), seed_(seed), d_(d) {}

  std::optional<Resolution> run() {
    // The editor (P2-61) builds Ruleset values directly, so the limits the schema states for files
    // are checked again here.
    check_struct();
    if (has_errors(d_)) return std::nullopt;
    if (!pick_title()) return std::nullopt;
    res_.title = t_->title;
    res_.rules.seed = seed_;
    boards();
    length();
    time_limit();
    coins();
    stars();
    bonus_stars();
    items_and_spaces();
    cpu();
    minigames();
    title_options();
    if (has_errors(d_)) return std::nullopt;
    // Whatever is resolved must encode (ADR 0016 ruling D-1); a failure here is a bug in a title's
    // data or in the resolver, and is refused rather than sent to peers.
    std::variant<std::string, Result> bytes = encode_canonical_ruleset(res_);
    if (std::holds_alternative<Result>(bytes)) {
      // A bug in a title's data or in the resolver. The core text names internals, so it stays out.
      error("contract", "", "this ruleset cannot be shared with the other players because of an internal error; please report it");
      return std::nullopt;
    }
    return res_;
  }

 private:
  void error(const char* code, std::string path, std::string message) {
    d_.push_back({Severity::error, code, std::move(path), std::move(message)});
  }
  void warn(const char* code, std::string path, std::string message) {
    d_.push_back({Severity::warning, code, std::move(path), std::move(message)});
  }

  void limit(const std::optional<std::int32_t>& v, std::int32_t min, std::int32_t max, const char* path) {
    if (v && (*v < min || *v > max))
      error("schema", path, "must be from " + std::to_string(min) + " to " + std::to_string(max));
  }

  template <typename T>
  void distinct(const std::vector<T>& v, const std::string& path) {
    for (std::size_t i = 0; i < v.size(); ++i)
      for (std::size_t j = 0; j < i; ++j)
        if (v[i] == v[j]) {
          error("schema", at(path, i), "is listed twice");
          break;
        }
  }

  static bool snake(const std::string& s) {
    if (s.empty() || s.size() > 64 || s.front() < 'a' || s.front() > 'z' || s.back() == '_') return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
      const char c = s[i];
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
      if (c == '_' && i > 0 && s[i - 1] == '_') return false;
    }
    return true;
  }

  void check_filter_struct(const MinigameFilter& f, const std::string& path) {
    if (f.titles.empty() && f.types.empty() && f.tags.empty() && f.ids.empty()) error("schema", path, "is empty");
    distinct(f.titles, path + "/titles");
    distinct(f.types, path + "/types");
    distinct(f.tags, path + "/tags");
    distinct(f.ids, path + "/ids");
    for (std::size_t i = 0; i < f.tags.size(); ++i)
      if (!snake(f.tags[i])) error("schema", at(path + "/tags", i), "is not a snake_case name");
  }

  void check_struct() {
    if (r_.name.empty()) error("schema", "/name", "must not be empty");
    if (r_.titles.empty()) error("schema", "/titles", "must name at least one title");
    distinct(r_.titles, "/titles");
    if (r_.boards) {
      if (r_.boards->pool.empty()) error("schema", "/boards/pool", "must name at least one board");
      distinct(r_.boards->pool, "/boards/pool");
    }
    if (r_.minigames_include) check_filter_struct(*r_.minigames_include, "/minigames/include");
    if (r_.minigames_exclude) check_filter_struct(*r_.minigames_exclude, "/minigames/exclude");
    if (r_.turns && r_.rounds) error("schema", "/length", "set turns or rounds, not both");
    limit(r_.turns, 1, 99, "/length/turns");
    limit(r_.rounds, 1, 99, "/length/rounds");
    limit(r_.minigame_time_limit_seconds, 5, 600, "/minigame_time_limit_seconds");
    limit(r_.starting_coins, 0, 999, "/coins/starting");
    limit(r_.star_cost, 0, 999, "/stars/cost");
    limit(r_.starting_stars, 0, 99, "/stars/starting");
    limit(r_.stars_to_win, 1, 99, "/stars/to_win");
    if (r_.bonus_stars && r_.bonus_stars->awards) {
      const std::vector<std::string>& a = *r_.bonus_stars->awards;
      if (a.empty()) error("schema", "/bonus_stars/awards", "must name at least one award");
      distinct(a, "/bonus_stars/awards");
      for (std::size_t i = 0; i < a.size(); ++i)
        if (!snake(a[i])) error("schema", at("/bonus_stars/awards", i), "is not a snake_case name");
    }
    distinct(r_.excluded_items, "/items/exclude");
    distinct(r_.excluded_spaces, "/spaces/exclude");
    auto seats = [&](const std::optional<PerSeat>& s, std::int32_t max, const char* path) {
      if (!s) return;
      for (std::size_t i = 0; i < s->size(); ++i)
        if ((*s)[i] < 0 || (*s)[i] > max) error("schema", at(path, i), "must be from 0 to " + std::to_string(max));
    };
    seats(r_.handicap_starting_stars, 99, "/handicaps/starting_stars");
    seats(r_.handicap_starting_coins, 999, "/handicaps/starting_coins");
    for (std::size_t i = 0; i < r_.title_options.size(); ++i) {
      const TitleOption& o = r_.title_options[i];
      const std::string path = "/title_options/" + o.key;
      if (i > 0 && !(r_.title_options[i - 1].key < o.key)) error("schema", path, "keys must be sorted and unique");
      const std::optional<ContentId> id = ContentId::parse(o.key);
      if (!id || id->kind() != "option" || o.key.size() > kMaxTitleOptionKeyChars)
        error("schema", path, "is not a <title>.option.<snake_name> key");
      if (!title_option_value_ok(o.value))
        error("schema", path, "must be true, false, an integer of at most 18 digits or a [a-z0-9_.] string");
    }
  }

  bool capable(std::string_view option, const std::string& path) {
    const Capability& c = t_->capability(option);
    if (c.supported) return true;
    error("unsupported", path, c.reason);
    return false;
  }

  void contract(std::string_view option, const std::string& path) {
    // No ResolvedRuleset v1 field carries `option` (deferred, ADR 0016 ruling E-2).
    static_cast<void>(option);
    error("contract", path, "this version of Mario Party Together cannot apply this option to any game");
  }

  // ADR 0016 option 2: each key must be one the title declares, with a value of its type and range.
  void title_options() {
    for (const TitleOption& o : r_.title_options) {
      const std::string path = "/title_options/" + o.key;
      if (!content(o.key, path)) continue;
      const TitleOptionRule* rule = t_->option(o.key);
      if (rule == nullptr) {
        error("unsupported", path, name_of(t_->title) + " has no option called " + o.key);
        continue;
      }
      switch (rule->kind) {
        case TitleOptionRule::Kind::boolean:
          if (!std::holds_alternative<bool>(o.value)) error("option_type", path, rule->name + " must be on or off");
          break;
        case TitleOptionRule::Kind::integer:
          if (const std::int64_t* v = std::get_if<std::int64_t>(&o.value)) {
            if (*v < rule->min || *v > rule->max)
              error("out_of_range", path,
                    name_of(t_->title) + " allows " + rule->name + " from " + std::to_string(rule->min) + " to " + std::to_string(rule->max));
          } else {
            error("option_type", path, rule->name + " must be a whole number");
          }
          break;
        case TitleOptionRule::Kind::string:
          if (const std::string* v = std::get_if<std::string>(&o.value)) {
            if (!contains(rule->values, *v)) {
              std::string allowed;
              for (const std::string& a : rule->values) allowed += (allowed.empty() ? "" : ", ") + a;
              error("out_of_range", path, name_of(t_->title) + " allows " + rule->name + " to be one of " + allowed);
            }
          } else {
            error("option_type", path, rule->name + " must be one of its listed values");
          }
          break;
      }
      res_.rules.title_options.push_back(o);  // sorted: the ruleset's keys are
    }
  }

  bool pick_title() {
    std::vector<TitleId> active;
    for (std::size_t i = 0; i < r_.titles.size(); ++i) {
      const TitleId t = r_.titles[i];
      if (!contains(installed_, t)) {
        warn("not_installed", at("/titles", i), name_of(t) + " is not installed, so its content is left out");
        continue;
      }
      if (rules_for(titles_, t) == nullptr) {
        error("no_title_rules", at("/titles", i), "this version of Mario Party Together cannot play " + name_of(t));
        continue;
      }
      active.push_back(t);
    }
    if (has_errors(d_)) return false;
    if (active.empty()) {
      error("no_title", "/titles", "none of the ruleset's titles is installed");
      return false;
    }
    if (active.size() > 1) {
      error("cross_title", "/titles",
            "a party cannot mix content from more than one game in this version of Mario Party Together");
      return false;
    }
    t_ = rules_for(titles_, active[0]);
    return true;
  }

  // nullopt: not usable (an error, or a warning when its title is not installed).
  std::optional<ContentId> content(const std::string& text, const std::string& path) {
    std::optional<ContentId> id = ContentId::parse(text);
    if (!id) {
      error("unknown_content", path, "'" + text + "' is not a content ID");
      return std::nullopt;
    }
    if (!contains(r_.titles, id->title())) {
      error("wrong_title", path, text + " belongs to " + name_of(id->title()) + ", which is not one of the ruleset's games");
      return std::nullopt;
    }
    if (id->title() != t_->title) {
      warn("not_installed", path, text + " is left out: " + name_of(id->title()) + " is not installed");
      return std::nullopt;
    }
    return id;
  }

  void range(std::int32_t v, IntRange limits, const std::string& what, const std::string& path) {
    if (v < limits.min || v > limits.max)
      error("out_of_range", path,
            name_of(t_->title) + " allows " + what + " from " + std::to_string(limits.min) + " to " + std::to_string(limits.max));
  }

  void boards() {
    if (!r_.boards || !capable("board", "/boards")) return;
    const std::size_t before = d_.size();
    if (r_.boards->selection == BoardSelection::fixed && r_.boards->pool.size() != 1)
      error("board", "/boards/pool", "a fixed board needs exactly one board in the pool");
    std::vector<std::string> usable;
    for (std::size_t i = 0; i < r_.boards->pool.size(); ++i) {
      const std::string& text = r_.boards->pool[i];
      std::optional<ContentId> id = content(text, at("/boards/pool", i));
      if (!id) continue;
      const BoardRule* b = t_->board(text);
      if (b == nullptr) {
        error("unknown_content", at("/boards/pool", i), name_of(t_->title) + " has no board " + text);
      } else if (!b->party) {
        error("board", at("/boards/pool", i), b->name + " cannot host a regular party");
      } else {
        usable.push_back(text);
      }
    }
    if (has_errors(Diagnostics(d_.begin() + static_cast<std::ptrdiff_t>(before), d_.end()))) return;
    if (usable.empty()) {
      error("board", "/boards/pool", "none of the boards in the pool is available");
      return;
    }
    std::sort(usable.begin(), usable.end());  // the draw must not depend on the order the file lists them in
    std::size_t pick = 0;
    if (usable.size() > 1) {
      DeterministicRng rng(seed_ ^ kBoardStream);
      pick = static_cast<std::size_t>(rng.below(usable.size()));
    }
    res_.rules.board = *ContentId::parse(usable[pick]);
  }

  void length() {
    const LengthRule& l = t_->length;
    auto check = [&](std::int32_t v, const char* option, const char* unit, const std::string& path) {
      if (!capable(option, path)) return;
      if (l.unit != unit) {
        error("unsupported", path, name_of(t_->title) + " counts a party in " + l.unit + ", not " + unit);
        return;
      }
      if (v < l.min || v > l.max || (v - l.min) % l.step != 0) {
        error("out_of_range", path,
              name_of(t_->title) + " allows " + std::to_string(l.min) + " to " + std::to_string(l.max) + " " + l.unit +
                  (l.step > 1 ? " in steps of " + std::to_string(l.step) : std::string()));
        return;
      }
      res_.rules.turn_count = v;  // the field counts the title's own unit (ADR 0016)
    };
    if (r_.turns) check(*r_.turns, "turn_count", "turns", "/length/turns");
    if (r_.rounds) check(*r_.rounds, "rounds", "rounds", "/length/rounds");
  }

  void time_limit() {
    if (!r_.minigame_time_limit_seconds || !capable("minigame_time_limit", "/minigame_time_limit_seconds")) return;
    res_.rules.minigame_time_limit_frames =
        static_cast<std::uint32_t>(*r_.minigame_time_limit_seconds) * static_cast<std::uint32_t>(t_->frame_rate);
  }

  // One option that a ruleset sets either for every player (`plain`) or per seat (`seats`). Four
  // equal seats are the plain option; unequal seats go to the per-seat field, which needs the
  // per-seat capability. ResolvedRuleset never holds both (ADR 0016 option 1, ruling E-1).
  struct SeatedOption {
    const std::optional<std::int32_t>& plain;
    const std::optional<PerSeat>& seats;
    const char* plain_path;
    const char* seats_path;
    const char* plain_option;     // capability key of the plain option
    const char* per_seat_option;  // capability key of the per-seat option
    IntRange limits;
    const char* what;
    std::optional<std::int32_t>& plain_out;
    std::optional<PerSeat>& seats_out;
  };

  void seated(const SeatedOption& o) {
    if (o.seats && o.plain) {
      error("conflict", o.seats_path, std::string("set ") + o.plain_path + " or " + o.seats_path + ", not both");
      return;
    }
    if (o.seats) {
      const PerSeat& s = *o.seats;
      if (std::all_of(s.begin(), s.end(), [&](std::int32_t v) { return v == s[0]; })) {
        if (!capable(o.plain_option, o.seats_path)) return;
        range(s[0], o.limits, o.what, o.seats_path);
        o.plain_out = s[0];
        return;
      }
      if (!capable(o.per_seat_option, o.seats_path)) return;
      for (std::size_t i = 0; i < s.size(); ++i) range(s[i], o.limits, o.what, at(o.seats_path, i));
      o.seats_out = s;
      return;
    }
    if (!o.plain || !capable(o.plain_option, o.plain_path)) return;
    range(*o.plain, o.limits, o.what, o.plain_path);
    o.plain_out = *o.plain;
  }

  void coins() {
    seated({r_.starting_coins, r_.handicap_starting_coins, "/coins/starting", "/handicaps/starting_coins", "starting_coins",
            "per_seat_starting_coins", t_->starting_coins, "starting coins", res_.rules.starting_coins,
            res_.rules.starting_coins_per_seat});
  }

  void stars() {
    seated({r_.starting_stars, r_.handicap_starting_stars, "/stars/starting", "/handicaps/starting_stars", "starting_stars",
            "per_seat_starting_stars", t_->starting_stars, "starting stars", res_.rules.starting_stars,
            res_.rules.starting_stars_per_seat});
    if (r_.star_cost && capable("star_cost", "/stars/cost")) {
      range(*r_.star_cost, t_->star_cost, "a star cost", "/stars/cost");
      res_.rules.star_cost = *r_.star_cost;
    }
    if (r_.stars_to_win && capable("stars_to_win", "/stars/to_win")) contract("stars_to_win", "/stars/to_win");
  }

  void bonus_stars() {
    if (!r_.bonus_stars || !capable("bonus_stars", "/bonus_stars")) return;
    res_.rules.bonus_stars = r_.bonus_stars->enabled;
    if (!r_.bonus_stars->awards) return;
    const std::vector<std::string>& awards = *r_.bonus_stars->awards;
    if (!r_.bonus_stars->enabled) {
      error("conflict", "/bonus_stars/awards", "awards can only be chosen when bonus stars are enabled");
      return;
    }
    bool unknown = false;
    for (std::size_t i = 0; i < awards.size(); ++i) {
      if (!contains(t_->bonus_star_awards, awards[i])) {
        std::string known;
        for (const std::string& a : t_->bonus_star_awards) known += (known.empty() ? "" : ", ") + a;
        error("unknown_content", at("/bonus_stars/awards", i),
              name_of(t_->title) + " has no bonus star '" + awards[i] + "' (it has " + known + ")");
        unknown = true;
      }
    }
    if (unknown || awards.size() == t_->bonus_star_awards.size()) return;  // all of them: the plain switch
    if (capable("bonus_star_awards", "/bonus_stars/awards")) contract("bonus_star_awards", "/bonus_stars/awards");
  }

  void items_and_spaces() {
    if (!r_.excluded_items.empty() && capable("items", "/items")) contract("items", "/items");
    if (!r_.excluded_spaces.empty() && capable("spaces", "/spaces")) contract("spaces", "/spaces");
  }

  void cpu() {
    if (r_.cpu && capable("cpu_difficulty", "/cpu")) contract("cpu_difficulty", "/cpu");
  }

  // Tags known for any of the ruleset's titles that have rules, so a tag of a title that is not
  // installed is not a typo.
  bool known_tag(const std::string& tag) const {
    for (TitleId t : r_.titles) {
      const TitleRules* tr = rules_for(titles_, t);
      if (tr == nullptr) continue;
      for (const MinigameRule& m : tr->minigames)
        if (contains(m.tags, tag)) return true;
    }
    return false;
  }

  void check_filter(const MinigameFilter& f, const std::string& path, bool include) {
    if (!include) {
      for (std::size_t i = 0; i < f.types.size(); ++i) {
        const MinigameType type = f.types[i];
        if (std::none_of(t_->minigames.begin(), t_->minigames.end(),
                         [&](const MinigameRule& m) { return m.party_eligible && m.type == type; }))
          warn("no_such_type", at(path + "/types", i),
               name_of(t_->title) + " has no " + std::string(to_string(type)) + " minigame, so excluding it changes nothing");
      }
    }
    for (std::size_t i = 0; i < f.titles.size(); ++i)
      if (!contains(r_.titles, f.titles[i]))
        error("wrong_title", at(path + "/titles", i), name_of(f.titles[i]) + " is not one of the ruleset's games");
    for (std::size_t i = 0; i < f.tags.size(); ++i)
      if (!known_tag(f.tags[i])) error("unknown_tag", at(path + "/tags", i), "no minigame of these titles has the tag '" + f.tags[i] + "'");
    for (std::size_t i = 0; i < f.ids.size(); ++i) {
      std::optional<ContentId> id = content(f.ids[i], at(path + "/ids", i));
      if (!id) continue;
      const MinigameRule* m = t_->minigame(f.ids[i]);
      if (m == nullptr) {
        error("unknown_content", at(path + "/ids", i), name_of(t_->title) + " has no minigame " + f.ids[i]);
      } else if (include && !m->party_eligible) {
        error("not_eligible", at(path + "/ids", i), m->name + " cannot be played in a regular party");
      }
    }
  }

  static bool matches(const MinigameRule& m, const MinigameFilter& f) {
    if (contains(f.ids, m.id.str())) return true;
    if (f.titles.empty() && f.types.empty() && f.tags.empty()) return false;
    if (!f.titles.empty() && !contains(f.titles, m.id.title())) return false;
    if (!f.types.empty() && !contains(f.types, m.type)) return false;
    if (!f.tags.empty() && std::none_of(f.tags.begin(), f.tags.end(), [&](const std::string& t) { return contains(m.tags, t); }))
      return false;
    return true;
  }

  void minigames() {
    if (!r_.minigames_include && !r_.minigames_exclude) return;
    if (!capable("minigame_pool", "/minigames")) return;
    const std::size_t before = d_.size();
    if (r_.minigames_include) check_filter(*r_.minigames_include, "/minigames/include", true);
    if (r_.minigames_exclude) check_filter(*r_.minigames_exclude, "/minigames/exclude", false);
    if (has_errors(Diagnostics(d_.begin() + static_cast<std::ptrdiff_t>(before), d_.end()))) return;

    std::vector<const MinigameRule*> eligible;
    std::vector<const MinigameRule*> pool;
    for (const MinigameRule& m : t_->minigames) {
      if (!m.party_eligible) continue;
      eligible.push_back(&m);
      const bool in = !r_.minigames_include || matches(m, *r_.minigames_include);
      const bool out = r_.minigames_exclude && matches(m, *r_.minigames_exclude);
      if (in && !out) pool.push_back(&m);
    }
    for (const MinigameRule* m : eligible) {
      if (!m->excludable && !contains(pool, m))
        error("not_excludable", "/minigames",
              m->name + " is started by a board event, so " + name_of(t_->title) + " cannot leave it out of the pool");
    }
    if (pool.empty()) {
      error("pool", "/minigames", "no minigame is left in the pool");
      return;
    }
    for (MinigameType type : t_->pool_required_types) {
      if (std::none_of(pool.begin(), pool.end(), [&](const MinigameRule* m) { return m->type == type; }))
        error("pool", "/minigames",
              "the pool has no " + std::string(to_string(type)) + " minigame, and " + name_of(t_->title) + " needs at least one");
    }
    if (has_errors(d_) || pool.size() == eligible.size()) return;  // the whole eligible set is the title default
    std::vector<std::string> ids;
    for (const MinigameRule* m : pool) ids.push_back(m->id.str());
    std::sort(ids.begin(), ids.end());
    for (const std::string& id : ids) res_.rules.minigame_pool.push_back(*ContentId::parse(id));
  }

  const Ruleset& r_;
  std::span<const TitleRules> titles_;
  std::span<const TitleId> installed_;
  std::uint64_t seed_;
  Diagnostics& d_;
  const TitleRules* t_ = nullptr;
  Resolution res_{};
};

}  // namespace

ResolveOutcome resolve_ruleset(const Ruleset& ruleset, std::span<const TitleRules> titles, std::span<const TitleId> installed,
                               std::uint64_t seed) {
  ResolveOutcome out;
  Resolver resolver(ruleset, titles, installed, seed, out.diagnostics);
  out.resolution = resolver.run();
  return out;
}

Diagnostics validate_ruleset(const Ruleset& ruleset, std::span<const TitleRules> titles) {
  std::vector<TitleId> all;
  for (const TitleRules& t : titles) all.push_back(t.title);
  // A title without rules is reported as not installed here, which validation must treat as an
  // error: the ruleset could never be played with this version.
  ResolveOutcome out = resolve_ruleset(ruleset, titles, all, 0);
  for (Diagnostic& d : out.diagnostics) {
    if (d.severity == Severity::warning && d.code == "not_installed") {
      d.severity = Severity::error;
      d.code = "no_title_rules";
      d.message = "this version of Mario Party Together cannot play the game this belongs to";
    }
  }
  return out.diagnostics;
}

}  // namespace mpt::rules
