// Resolving a ruleset against title rules (mpt/rules/resolve.h).
#include "mpt/rules/resolve.h"

#include <algorithm>
#include <set>
#include <string>

#include "mpt/core/content_id.h"
#include "mpt/core/rng.h"

namespace mpt::rules {
namespace {

// Separates the board draw from every other use of the session seed ("rulesbrd").
constexpr std::uint64_t kBoardStream = 0x72756c6573627264ull;

std::string name_of(TitleId t) { return std::string(to_string(t)); }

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
    if (has_errors(d_)) return std::nullopt;
    return res_;
  }

 private:
  void error(const char* code, std::string path, std::string message) {
    d_.push_back({Severity::error, code, std::move(path), std::move(message)});
  }
  void warn(const char* code, std::string path, std::string message) {
    d_.push_back({Severity::warning, code, std::move(path), std::move(message)});
  }

  bool capable(std::string_view option, const std::string& path) {
    const Capability& c = t_->capability(option);
    if (c.supported) return true;
    error("unsupported", path, name_of(t_->title) + " cannot honour " + std::string(option) + ": " + c.note);
    return false;
  }

  void contract(std::string_view option, const std::string& path) {
    error("contract", path,
          std::string(option) + " has no field in ResolvedRuleset v0, so no title can receive it yet (proposed for v1 in ADR 0016)");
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
        error("no_title_rules", at("/titles", i), "this version has no rules for " + name_of(t) + ", so it cannot be played yet");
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
            "a party with content from more than one title needs cross-title parties (capability cross_title, Phase 5)");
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
      error("wrong_title", path, text + " belongs to " + name_of(id->title()) + ", which is not in titles");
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
        error("board", at("/boards/pool", i), text + " cannot host a regular party");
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
      res_.rules.turn_count = v;  // the field counts the title's own unit (ADR 0016 draft)
    };
    if (r_.turns) check(*r_.turns, "turn_count", "turns", "/length/turns");
    if (r_.rounds) check(*r_.rounds, "rounds", "rounds", "/length/rounds");
  }

  void time_limit() {
    if (!r_.minigame_time_limit_seconds || !capable("minigame_time_limit", "/minigame_time_limit_seconds")) return;
    res_.rules.minigame_time_limit_frames =
        static_cast<std::uint32_t>(*r_.minigame_time_limit_seconds) * static_cast<std::uint32_t>(t_->frame_rate);
  }

  // A per-seat handicap whose four values are equal is the plain option; otherwise it needs the
  // per-seat capability and a ResolvedRuleset v1 field.
  std::optional<std::int32_t> merge_per_seat(const std::optional<std::int32_t>& plain, const std::optional<PerSeat>& seats,
                                             const char* plain_path, const char* seats_path, const char* per_seat_option,
                                             std::string& path_out) {
    path_out = plain_path;
    if (!seats) return plain;
    if (plain) {
      error("conflict", seats_path, std::string("set ") + plain_path + " or " + seats_path + ", not both");
      return std::nullopt;
    }
    const PerSeat& s = *seats;
    if (std::all_of(s.begin(), s.end(), [&](std::int32_t v) { return v == s[0]; })) {
      path_out = seats_path;
      return s[0];
    }
    if (capable(per_seat_option, seats_path)) contract(per_seat_option, seats_path);
    return std::nullopt;
  }

  void coins() {
    std::string path;
    const std::optional<std::int32_t> v = merge_per_seat(r_.starting_coins, r_.handicap_starting_coins, "/coins/starting",
                                                         "/handicaps/starting_coins", "per_seat_starting_coins", path);
    if (!v || !capable("starting_coins", path)) return;
    range(*v, t_->starting_coins, "starting coins", path);
    res_.rules.starting_coins = *v;
  }

  void stars() {
    std::string path;
    const std::optional<std::int32_t> v = merge_per_seat(r_.starting_stars, r_.handicap_starting_stars, "/stars/starting",
                                                         "/handicaps/starting_stars", "per_seat_starting_stars", path);
    if (v && capable("starting_stars", path)) {
      range(*v, t_->starting_stars, "starting stars", path);
      res_.rules.starting_stars = *v;
    }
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
    for (std::size_t i = 0; i < f.titles.size(); ++i)
      if (!contains(r_.titles, f.titles[i]))
        error("wrong_title", at(path + "/titles", i), name_of(f.titles[i]) + " is not in titles");
    for (std::size_t i = 0; i < f.tags.size(); ++i)
      if (!known_tag(f.tags[i])) error("unknown_tag", at(path + "/tags", i), "no minigame of these titles has the tag '" + f.tags[i] + "'");
    for (std::size_t i = 0; i < f.ids.size(); ++i) {
      std::optional<ContentId> id = content(f.ids[i], at(path + "/ids", i));
      if (!id) continue;
      const MinigameRule* m = t_->minigame(f.ids[i]);
      if (m == nullptr) {
        error("unknown_content", at(path + "/ids", i), name_of(t_->title) + " has no minigame " + f.ids[i]);
      } else if (include && !m->party_eligible) {
        error("not_eligible", at(path + "/ids", i), f.ids[i] + " cannot be launched in a regular party");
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
              m->id.str() + " is launched by a board event by name, so " + name_of(t_->title) + " cannot leave it out of the pool");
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
      d.message = "this version has no rules for it: " + d.message;
    }
  }
  return out.diagnostics;
}

}  // namespace mpt::rules
