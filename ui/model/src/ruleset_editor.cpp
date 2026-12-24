#include "mpt/ui/model/ruleset_editor.h"

#include <algorithm>
#include <utility>
#include <variant>

#include "mpt/ui/model/ruleset_text.h"

namespace mpt::ui {
namespace {

using rules::BoardSelection;
using rules::Diagnostic;
using rules::MinigameFilter;
using rules::MinigameRule;
using rules::MinigameType;
using rules::Ruleset;
using rules::Severity;
using rules::TitleOptionRule;
using rules::TitleRules;
using IdSet = std::set<std::string, std::less<>>;

constexpr const char* kNotAvailable = "Not available";

template <typename T>
bool contains(const std::vector<T>& v, const T& x) {
  return std::find(v.begin(), v.end(), x) != v.end();
}

std::string names(const std::vector<std::string>& ids, const TitleRules* title) {
  std::string out;
  for (const std::string& id : ids) out += (out.empty() ? "" : ", ") + content_name(id, title);
  return out;
}

// "1 star", "3 stars".
std::string amount(std::int64_t n, std::string_view unit) {
  if (n == 1 && unit.ends_with('s')) unit.remove_suffix(1);
  return std::to_string(n) + (unit.empty() ? "" : " ") + std::string(unit);
}

std::string seats_text(const PerSeat& seats) {
  std::string out;
  for (std::int32_t v : seats) out += (out.empty() ? "" : ", ") + std::to_string(v);
  return out;
}

// As the resolver matches a minigame (rules/README.md, "Minigame pools").
bool matches(const MinigameRule& m, const MinigameFilter& f) {
  if (contains(f.ids, m.id.str())) return true;
  if (f.titles.empty() && f.types.empty() && f.tags.empty()) return false;
  if (!f.titles.empty() && !contains(f.titles, m.id.title())) return false;
  if (!f.types.empty() && !contains(f.types, m.type)) return false;
  return f.tags.empty() || std::any_of(f.tags.begin(), f.tags.end(), [&](const std::string& t) { return contains(m.tags, t); });
}

}  // namespace

RulesetEditor::RulesetEditor(std::vector<TitleRules> titles) : titles_(std::move(titles)) {}

void RulesetEditor::open(Ruleset ruleset, std::string saved_id) {
  ruleset_ = std::move(ruleset);
  saved_id_ = std::move(saved_id);
  original_ = saved_id_.empty() ? std::string() : rules::to_json(ruleset_);
  note_.clear();
  unfolded_ = false;
  rebuild();
}

void RulesetEditor::open_defaults(TitleId title, std::string name) {
  Ruleset r;
  r.name = std::move(name);
  r.titles = {title};
  open(std::move(r));
}

bool RulesetEditor::changed() const { return rules::to_json(ruleset_) != original_; }

void RulesetEditor::set_name(std::string name) {
  ruleset_.name = std::move(name);
  rebuild();
}

void RulesetEditor::set_description(std::string description) {
  ruleset_.description = std::move(description);
  rebuild();
}

void RulesetEditor::run(const std::vector<EditorRow>& rows, std::size_t row, std::optional<std::int64_t> steps) {
  if (row >= rows.size()) return;
  note_.clear();
  // Copies: the action's own row is replaced by rebuild().
  const std::function<void()> activate = rows[row].activate;
  const std::function<void(std::int64_t)> adjust = rows[row].adjust;
  if (steps && adjust) {
    adjust(*steps);
  } else if (!steps && activate) {
    activate();
  } else {
    return;
  }
  rebuild();
}

std::vector<std::string> RulesetEditor::summary() const {
  std::vector<std::string> out;
  for (const EditorRow& r : rows_)
    if (r.summary && r.set) out.push_back(r.label + ": " + r.value);
  return out;
}

// ---- Rows ------------------------------------------------------------------------

EditorRow& RulesetEditor::add(EditorRow row) {
  rows_.push_back(std::move(row));
  return rows_.back();
}

void RulesetEditor::add_section(std::string label) {
  EditorRow row;
  row.id = "section:" + label;
  row.label = std::move(label);
  row.section = true;
  add(std::move(row));
}

void RulesetEditor::add_number(const Number& n, std::optional<std::int64_t> value,
                               std::function<void(std::optional<std::int64_t>)> set) {
  EditorRow row;
  row.id = n.id;
  row.label = n.label;
  row.pointers = {n.pointer};
  row.set = value.has_value();
  row.summary = true;
  if (value) {
    row.value = amount(*value, n.unit);
  } else {
    row.value = n.title_default ? "Game default (" + std::to_string(*n.title_default) + ")" : "Game default";
  }
  row.hint = std::to_string(n.min) + " to " + amount(n.max, n.unit);
  if (n.step > 1) row.hint += ", in steps of " + std::to_string(n.step);
  const auto clamp = [n](std::int64_t v) {
    v = std::clamp(v, n.min, n.max);
    return n.min + (v - n.min) / n.step * n.step;
  };
  const std::int64_t first = clamp(n.title_default.value_or(n.start));
  // Confirm switches between the game's default and a value of the player's own.
  row.activate = [set, value, first] { set(value ? std::nullopt : std::optional(first)); };
  row.adjust = [set, value, first, clamp, n](std::int64_t steps) { set(clamp(value.value_or(first) + steps * n.step)); };
  add(std::move(row));
}

void RulesetEditor::add_choice(const Choice& c, std::function<void(std::size_t)> set) {
  EditorRow row;
  row.id = c.id;
  row.label = c.label;
  row.pointers = {c.pointer};
  row.value = c.values[c.at];
  row.set = c.at != 0;
  row.summary = true;
  const auto count = static_cast<std::int64_t>(c.values.size());
  const auto at = static_cast<std::int64_t>(c.at);
  row.adjust = [set, count, at](std::int64_t steps) {
    set(static_cast<std::size_t>(((at + steps) % count + count) % count));
  };
  row.activate = [adjust = row.adjust] { adjust(1); };
  add(std::move(row));
}

void RulesetEditor::add_blocked(std::string id, std::string label, std::string pointer, std::string reason,
                                std::optional<std::string> value, std::function<void()> remove) {
  EditorRow row;
  row.id = std::move(id);
  row.label = std::move(label);
  row.pointers = {std::move(pointer)};
  row.disabled = true;
  row.set = value.has_value();
  row.summary = true;
  row.value = value.value_or(kNotAvailable);
  row.hint = value ? "Select to remove it. " + reason : reason;
  if (!value) {
    unavailable_.push_back(std::move(row));
    return;
  }
  row.activate = std::move(remove);
  add(std::move(row));
}

std::optional<std::string> RulesetEditor::blocked(std::string_view option) const {
  const rules::Capability& c = title_->capability(option);
  if (c.supported) return std::nullopt;
  return sentence(c.reason);  // never c.note: that is for developers
}

std::string RulesetEditor::not_yet(std::string_view option) const {
  return blocked(option).value_or("This version of Mario Party Together can't apply this yet.");
}

void RulesetEditor::rebuild() {
  title_ = nullptr;
  for (TitleId t : ruleset_.titles) {
    const auto it = std::find_if(titles_.begin(), titles_.end(), [&](const TitleRules& r) { return r.title == t; });
    if (it == titles_.end()) continue;
    title_ = &*it;
    break;
  }
  rows_.clear();
  pool_rows_.clear();
  unavailable_.clear();
  build_rows();
  build_unavailable();
  // A heading is left alone when all its options are in the folded group.
  for (std::size_t i = rows_.size(); i-- > 0;)
    if (rows_[i].section && (i + 1 == rows_.size() || rows_[i + 1].section)) rows_.erase(rows_.begin() + static_cast<std::ptrdiff_t>(i));
  place_messages();
}

void RulesetEditor::build_rows() {
  add_section("Ruleset");
  EditorRow name;
  name.id = "name";
  name.label = "Name";
  name.value = one_line(ruleset_.name, 48);
  if (name.value.empty()) name.value = "None";
  name.pointers = {"/name"};
  add(std::move(name));
  EditorRow description;
  description.id = "description";
  description.label = "Description";
  description.value = one_line(ruleset_.description, 240);
  if (description.value.empty()) description.value = "None";
  description.pointers = {"/description"};
  add(std::move(description));

  EditorRow game;
  game.id = "titles";
  game.label = "Game";
  game.pointers = {"/titles"};
  for (TitleId t : ruleset_.titles) game.value += (game.value.empty() ? "" : ", ") + title_name(t);
  std::size_t next = 0;
  for (std::size_t i = 0; i < titles_.size(); ++i)
    if (title_ == &titles_[i] && ruleset_.titles.size() == 1) next = (i + 1) % titles_.size();
  if (!titles_.empty() && ruleset_.titles != std::vector<TitleId>{titles_[next].title}) {
    game.hint = "Select to use " + title_name(titles_[next].title) + ".";
    game.activate = [this, t = titles_[next].title] { ruleset_.titles = {t}; };
  }
  add(std::move(game));
  if (!title_) return;

  add_section("Party");
  build_boards();
  build_length();
  if (const std::optional<std::string> why = blocked("minigame_time_limit")) {
    const std::optional<std::int32_t>& v = ruleset_.minigame_time_limit_seconds;
    add_blocked("time_limit", "Minigame time limit", "/minigame_time_limit_seconds", *why,
                v ? std::optional(std::to_string(*v) + " seconds") : std::nullopt,
                [this] { ruleset_.minigame_time_limit_seconds.reset(); });
  } else {
    // The bounds are the ruleset format's: a title has none of its own for this.
    add_number({"time_limit", "Minigame time limit", "/minigame_time_limit_seconds", "seconds", 5, 600, 5, std::nullopt, 60},
               ruleset_.minigame_time_limit_seconds,
               [this](std::optional<std::int64_t> v) {
                 ruleset_.minigame_time_limit_seconds = v ? std::optional(static_cast<std::int32_t>(*v)) : std::nullopt;
               });
  }

  add_section("Coins and stars");
  build_seated("coins", "coins.starting", "/coins/starting", "/handicaps/starting_coins", "starting_coins",
               "per_seat_starting_coins", title_->starting_coins, title_->default_starting_coins, &Ruleset::starting_coins,
               &Ruleset::handicap_starting_coins);
  build_seated("stars", "stars.starting", "/stars/starting", "/handicaps/starting_stars", "starting_stars",
               "per_seat_starting_stars", title_->starting_stars, title_->default_starting_stars, &Ruleset::starting_stars,
               &Ruleset::handicap_starting_stars);
  if (const std::optional<std::string> why = blocked("star_cost")) {
    add_blocked("stars.cost", "Star cost", "/stars/cost", *why,
                ruleset_.star_cost ? std::optional(std::to_string(*ruleset_.star_cost)) : std::nullopt,
                [this] { ruleset_.star_cost.reset(); });
  } else {
    add_number({"stars.cost", "Star cost", "/stars/cost", "coins", title_->star_cost.min, title_->star_cost.max, 1,
                title_->default_star_cost},
               ruleset_.star_cost, [this](std::optional<std::int64_t> v) {
                 ruleset_.star_cost = v ? std::optional(static_cast<std::int32_t>(*v)) : std::nullopt;
               });
  }
  add_blocked("stars.to_win", "Stars to win", "/stars/to_win", not_yet("stars_to_win"),
              ruleset_.stars_to_win ? std::optional(std::to_string(*ruleset_.stars_to_win)) : std::nullopt,
              [this] { ruleset_.stars_to_win.reset(); });
  build_bonus_stars();

  add_section(ruleset_.excluded_items.empty() && ruleset_.excluded_spaces.empty() ? "Minigames" : "Minigames, items and spaces");
  build_minigames();
  build_lists();
  build_title_options();
}

void RulesetEditor::build_boards() {
  if (const std::optional<std::string> why = blocked("board")) {
    add_blocked("boards", "Board", "/boards", *why,
                ruleset_.boards ? std::optional(names(ruleset_.boards->pool, title_)) : std::nullopt, [this] { ruleset_.boards.reset(); });
    return;
  }
  std::vector<std::string> all;
  for (const rules::BoardRule& b : title_->boards)
    if (b.party) all.push_back(b.id.str());
  const auto unlock_hint = [this](const std::string& id) {
    const rules::BoardRule* b = title_->board(id);
    return std::string(b && b->unlock_required ? "Has to be unlocked in the game itself on a new save." : "");
  };

  Choice mode{"boards", "Board", "/boards", {"Chosen in the game"}, 0};
  if (!all.empty() || ruleset_.boards) {
    const std::size_t count = ruleset_.boards ? ruleset_.boards->pool.size() : 0;
    mode.values.push_back("One board");
    mode.values.push_back(count > 0 && ruleset_.boards->selection == BoardSelection::random
                              ? "Random, from " + std::to_string(count) + (count == 1 ? " board" : " boards")
                              : "Random");
    if (ruleset_.boards) mode.at = ruleset_.boards->selection == BoardSelection::fixed ? 1 : 2;
  }
  add_choice(mode, [this, all](std::size_t pick) {
    if (pick == 0 || all.empty()) {
      ruleset_.boards.reset();
    } else if (pick == 1) {
      const bool keep = ruleset_.boards && !ruleset_.boards->pool.empty() && contains(all, ruleset_.boards->pool[0]);
      ruleset_.boards = rules::BoardRules{{keep ? ruleset_.boards->pool[0] : all[0]}, BoardSelection::fixed};
    } else {
      ruleset_.boards = rules::BoardRules{all, BoardSelection::random};
    }
  });
  if (!ruleset_.boards) return;
  const std::vector<std::string>& pool = ruleset_.boards->pool;

  if (ruleset_.boards->selection == BoardSelection::fixed) {
    if (pool.empty()) return;
    EditorRow row;
    row.id = "board";
    row.label = "Which board";
    row.value = content_name(pool[0], title_);
    row.hint = unlock_hint(pool[0]);
    row.pointers = {"/boards/pool/0"};
    row.set = true;
    row.summary = true;
    row.adjust = [this, all](std::int64_t steps) {
      if (all.empty()) return;
      const auto it = std::find(all.begin(), all.end(), ruleset_.boards->pool[0]);
      const auto count = static_cast<std::int64_t>(all.size());
      const std::int64_t at = it == all.end() ? 0 : ((it - all.begin()) + steps % count + count) % count;
      ruleset_.boards->pool = {all[static_cast<std::size_t>(at)]};
    };
    row.activate = [adjust = row.adjust] { adjust(1); };
    add(std::move(row));
    return;
  }

  for (const std::string& id : all) {
    EditorRow row;
    row.id = "board:" + id;
    row.label = content_name(id, title_);
    row.hint = unlock_hint(id);
    const auto it = std::find(pool.begin(), pool.end(), id);
    row.set = it != pool.end();
    row.value = row.set ? "In" : "Out";
    if (row.set) row.pointers = {"/boards/pool/" + std::to_string(it - pool.begin())};
    row.activate = [this, id, all] {
      std::vector<std::string>& p = ruleset_.boards->pool;
      if (!contains(p, id)) {
        p.push_back(id);
      } else if (p.size() == 1) {
        note_ = "Keep at least one board, or let the game choose.";
      } else {
        std::erase(p, id);
      }
    };
    row.adjust = [toggle = row.activate](std::int64_t) { toggle(); };
    add(std::move(row));
  }
  // Boards a file names that this title cannot use.
  for (std::size_t i = 0; i < pool.size(); ++i) {
    if (contains(all, pool[i])) continue;
    add_blocked("board:" + pool[i], content_name(pool[i], title_), "/boards/pool/" + std::to_string(i), "", "In",
                [this, id = pool[i]] {
                  std::erase(ruleset_.boards->pool, id);
                  if (ruleset_.boards->pool.empty()) ruleset_.boards.reset();
                });
    rows_.back().summary = false;
  }
}

void RulesetEditor::build_length() {
  const rules::LengthRule& l = title_->length;
  const auto row = [&](const char* unit, const char* option, std::optional<std::int32_t> Ruleset::*field) {
    const std::string label = std::string("Party length in ") + unit;
    const std::string id = std::string("length.") + unit;
    const std::string pointer = std::string("/length/") + unit;
    std::optional<std::string> why = blocked(option);
    if (!why && l.unit != unit) why = title_name(title_->title) + " counts a party in " + l.unit + ".";
    const std::optional<std::int32_t>& v = ruleset_.*field;
    if (why) {
      add_blocked(id, label, pointer, *why, v ? std::optional(std::to_string(*v)) : std::nullopt,
                  [this, field] { (ruleset_.*field).reset(); });
      return;
    }
    add_number({id, label, pointer, unit, l.min, l.max, l.step, l.default_value}, v, [this, field](std::optional<std::int64_t> n) {
      ruleset_.*field = n ? std::optional(static_cast<std::int32_t>(*n)) : std::nullopt;
    });
  };
  row("turns", "turn_count", &Ruleset::turns);
  row("rounds", "rounds", &Ruleset::rounds);
}

void RulesetEditor::build_seated(std::string_view what, const std::string& id, const std::string& pointer,
                                 const std::string& per_seat_pointer, std::string_view option, std::string_view per_seat_option,
                                 rules::IntRange range, std::int32_t title_default, std::optional<std::int32_t> Ruleset::*plain,
                                 std::optional<PerSeat> Ruleset::*seats) {
  const std::string label = "Starting " + std::string(what);
  const std::string per_label = label + " per player";
  const std::optional<std::int32_t>& v = ruleset_.*plain;
  const std::optional<PerSeat>& s = ruleset_.*seats;
  const std::optional<std::string> plain_why = blocked(option);
  if (plain_why) {
    add_blocked(id, label, pointer, *plain_why, v ? std::optional(std::to_string(*v)) : std::nullopt,
                [this, plain] { (ruleset_.*plain).reset(); });
  } else if (s && !v) {
    EditorRow row;
    row.id = id;
    row.label = label;
    row.value = "Set per player";
    row.hint = "Select to use one number for everyone.";
    row.pointers = {pointer};
    row.activate = [this, plain, seats] {
      ruleset_.*plain = (*(ruleset_.*seats))[0];
      (ruleset_.*seats).reset();
    };
    add(std::move(row));
  } else {
    add_number({id, label, pointer, std::string(what), range.min, range.max, 1, title_default}, v,
               [this, plain](std::optional<std::int64_t> n) {
                 ruleset_.*plain = n ? std::optional(static_cast<std::int32_t>(*n)) : std::nullopt;
               });
  }

  if (const std::optional<std::string> why = blocked(per_seat_option)) {
    add_blocked(id + ".per_seat", per_label, per_seat_pointer, *why, s ? std::optional(seats_text(*s)) : std::nullopt,
                [this, seats] { (ruleset_.*seats).reset(); });
    return;
  }
  EditorRow toggle;
  toggle.id = id + ".per_seat";
  toggle.label = per_label;
  toggle.pointers = {per_seat_pointer};
  toggle.set = s.has_value();
  toggle.summary = true;
  toggle.value = s ? seats_text(*s) : "Same for everyone";
  toggle.hint = s ? "" : "Give players a head start.";
  toggle.activate = [this, plain, seats, title_default] {
    if (ruleset_.*seats) {
      (ruleset_.*seats).reset();
      return;
    }
    PerSeat all{};
    all.fill((ruleset_.*plain).value_or(title_default));
    ruleset_.*seats = all;
    (ruleset_.*plain).reset();
  };
  toggle.adjust = [flip = toggle.activate](std::int64_t) { flip(); };
  add(std::move(toggle));
  if (!s) return;
  for (std::size_t seat = 0; seat < s->size(); ++seat) {
    EditorRow row;
    const std::string n = std::to_string(seat);
    row.id = id + ".seat" + n;
    row.label = "Player " + std::to_string(seat + 1);
    row.value = amount((*s)[seat], what);
    row.hint = std::to_string(range.min) + " to " + std::to_string(range.max);
    row.pointers = {per_seat_pointer + "/" + n};
    row.set = true;
    row.adjust = [this, seats, seat, range](std::int64_t steps) {
      std::int32_t& value = (*(ruleset_.*seats))[seat];
      value = static_cast<std::int32_t>(std::clamp<std::int64_t>(value + steps, range.min, range.max));
    };
    add(std::move(row));
  }
}

void RulesetEditor::build_bonus_stars() {
  const std::optional<rules::BonusStarRules>& b = ruleset_.bonus_stars;
  if (const std::optional<std::string> why = blocked("bonus_stars")) {
    add_blocked("bonus_stars", "Bonus stars", "/bonus_stars", *why, b ? std::optional<std::string>(b->enabled ? "On" : "Off") : std::nullopt,
                [this] { ruleset_.bonus_stars.reset(); });
  } else {
    const std::string own = std::string("Game default (") + (title_->default_bonus_stars ? "on" : "off") + ")";
    add_choice({"bonus_stars", "Bonus stars", "/bonus_stars", {own, "On", "Off"}, !b ? 0u : (b->enabled ? 1u : 2u)},
               [this](std::size_t pick) {
                 if (pick == 0) {
                   ruleset_.bonus_stars.reset();
                   return;
                 }
                 if (!ruleset_.bonus_stars) ruleset_.bonus_stars.emplace();
                 ruleset_.bonus_stars->enabled = pick == 1;
               });
  }
  add_blocked("bonus_stars.awards", "Which bonus stars", "/bonus_stars/awards", not_yet("bonus_star_awards"),
              b && b->awards ? std::optional(names(*b->awards, title_)) : std::nullopt, [this] { ruleset_.bonus_stars->awards.reset(); });
}

// ---- Minigames ---------------------------------------------------------------------

IdSet RulesetEditor::pool_out() const {
  IdSet out;
  for (const MinigameRule& m : title_->minigames) {
    if (!m.party_eligible) continue;
    const bool in = !ruleset_.minigames_include || matches(m, *ruleset_.minigames_include);
    if (!in || (ruleset_.minigames_exclude && matches(m, *ruleset_.minigames_exclude))) out.insert(m.id.str());
  }
  return out;
}

std::string RulesetEditor::pool_note() const {
  const auto by_rule = [](const MinigameFilter& f) { return !f.titles.empty() || !f.types.empty() || !f.tags.empty(); };
  if (!ruleset_.minigames_include && !(ruleset_.minigames_exclude && by_rule(*ruleset_.minigames_exclude))) return {};
  return "This ruleset picks minigames by a rule, such as their type. Changing the pool replaces the rule with a plain list.";
}

// Any edit writes the pool as the list of minigames that are left out. A preset's filter by
// type or tag keeps its form only until then; the pool it means is the same.
void RulesetEditor::set_pool_out(const IdSet& out) {
  ruleset_.minigames_include.reset();
  ruleset_.minigames_exclude.reset();
  if (out.empty()) return;
  MinigameFilter f;
  f.ids.assign(out.begin(), out.end());
  ruleset_.minigames_exclude = std::move(f);
}

void RulesetEditor::build_minigames() {
  const bool set = ruleset_.minigames_include || ruleset_.minigames_exclude;
  const IdSet out = pool_out();
  const auto total = static_cast<std::size_t>(std::count_if(title_->minigames.begin(), title_->minigames.end(),
                                                            [](const MinigameRule& m) { return m.party_eligible; }));
  const std::string count = std::to_string(total - out.size()) + " of " + std::to_string(total) + " in";
  if (const std::optional<std::string> why = blocked("minigame_pool")) {
    add_blocked("minigames", "Minigames", "/minigames", *why, set ? std::optional(count) : std::nullopt,
                [this] { set_pool_out({}); });
    return;
  }
  EditorRow row;
  row.id = "minigames";
  row.label = "Minigames";
  row.pointers = {"/minigames"};
  row.value = set ? count : "All " + std::to_string(total);
  row.hint = "Select to choose them.";
  row.set = set;
  row.summary = true;
  add(std::move(row));
  build_pool();
}

void RulesetEditor::build_pool() {
  const IdSet out = pool_out();
  const auto heading = [this](std::string label) {
    EditorRow row;
    row.id = "section:" + label;
    row.label = std::move(label);
    row.section = true;
    pool_rows_.push_back(std::move(row));
  };
  // One row that puts a group in, or leaves out as much of it as the title allows.
  const auto group = [&](std::string id, std::string label, const std::function<bool(const MinigameRule&)>& member) {
    std::vector<const MinigameRule*> games;
    for (const MinigameRule& m : title_->minigames)
      if (m.party_eligible && member(m)) games.push_back(&m);
    if (games.empty()) return;
    const auto is_in = [&](const MinigameRule* m) { return !out.contains(m->id.str()); };
    const auto in = static_cast<std::size_t>(std::count_if(games.begin(), games.end(), is_in));
    const bool can_drop =
        std::any_of(games.begin(), games.end(), [&](const MinigameRule* m) { return m->excludable && is_in(m); });
    const bool put_in = in < games.size() && (in == 0 || !can_drop);
    EditorRow row;
    row.id = std::move(id);
    row.label = std::move(label);
    row.value = in == games.size() ? "All in" : (in == 0 ? "All out" : std::to_string(in) + " of " + std::to_string(games.size()) + " in");
    if (put_in || can_drop) {
      row.hint = put_in ? "Select to put them all in." : "Select to leave them all out.";
      row.activate = [this, games, put_in, out] {
        IdSet now = out;
        for (const MinigameRule* m : games) {
          if (put_in) {
            now.erase(m->id.str());
          } else if (m->excludable) {
            now.insert(m->id.str());
          }
        }
        set_pool_out(now);
      };
    } else {
      row.disabled = true;
      row.hint = "These always stay in: board events start them.";
    }
    pool_rows_.push_back(std::move(row));
  };

  heading("Groups");
  std::set<std::string> tags;
  for (const MinigameRule& m : title_->minigames)
    if (m.party_eligible) tags.insert(m.tags.begin(), m.tags.end());
  for (const std::string& tag : tags)
    group("pool.tag:" + tag, content_name(tag, title_), [&](const MinigameRule& m) { return contains(m.tags, tag); });

  constexpr MinigameType kTypes[] = {MinigameType::four_player, MinigameType::one_vs_three, MinigameType::two_vs_two,
                                     MinigameType::battle,      MinigameType::duel,         MinigameType::bowser,
                                     MinigameType::special};
  for (MinigameType type : kTypes)
    group("pool.type:" + std::string(rules::to_string(type)), "All " + type_name(type) + " minigames",
          [&](const MinigameRule& m) { return m.type == type; });
  group("pool.all", "Every minigame", [](const MinigameRule&) { return true; });

  bool first = true;
  for (MinigameType type : kTypes) {
    std::vector<const MinigameRule*> games;
    for (const MinigameRule& m : title_->minigames)
      if (m.party_eligible && m.type == type) games.push_back(&m);
    if (games.empty()) continue;
    std::string name = type_name(type) + " minigames";
    name.front() = sentence(name).front();
    heading(name);
    for (const MinigameRule* m : games) {
      EditorRow row;
      const std::string id = m->id.str();
      const bool in = !out.contains(id);
      row.id = id;
      row.label = content_name(id, title_);
      row.start = std::exchange(first, false);
      row.value = in ? "In" : "Out";
      row.set = in;
      if (m->excludable || !in) {
        row.activate = [this, id, in, out] {
          IdSet now = out;
          if (in) {
            now.insert(id);
          } else {
            now.erase(id);
          }
          set_pool_out(now);
        };
      } else {
        row.disabled = true;
        row.hint = "Always in: a board event starts it.";
      }
      pool_rows_.push_back(std::move(row));
    }
  }
}

void RulesetEditor::build_lists() {
  const auto list = [&](const char* id, const char* label, std::vector<std::string> Ruleset::*field) {
    const std::vector<std::string>& v = ruleset_.*field;
    add_blocked(id, label, std::string("/") + id, not_yet(id), v.empty() ? std::nullopt : std::optional("Without " + names(v, title_)),
                [this, field] { (ruleset_.*field).clear(); });
  };
  list("items", "Items", &Ruleset::excluded_items);
  list("spaces", "Spaces", &Ruleset::excluded_spaces);
  add_blocked("cpu", "Computer player level", "/cpu", not_yet("cpu_difficulty"),
              ruleset_.cpu ? std::optional<std::string>("Set") : std::nullopt, [this] { ruleset_.cpu.reset(); });
}

// ---- Options only one title has -------------------------------------------------------

void RulesetEditor::set_title_option(const std::string& key, std::optional<decltype(TitleOption::value)> value) {
  std::vector<TitleOption>& options = ruleset_.title_options;  // sorted by key, unique
  const auto it = std::lower_bound(options.begin(), options.end(), key,
                                   [](const TitleOption& o, const std::string& k) { return o.key < k; });
  const bool found = it != options.end() && it->key == key;
  if (!value) {
    if (found) options.erase(it);
  } else if (found) {
    it->value = std::move(*value);
  } else {
    TitleOption o;
    o.key = key;
    o.value = std::move(*value);
    options.insert(it, std::move(o));
  }
}

void RulesetEditor::build_title_options() {
  if (title_->options.empty() && ruleset_.title_options.empty()) return;
  add_section("Only in " + title_name(title_->title));
  constexpr const char* kOwn = "Game default";
  for (const TitleOptionRule& rule : title_->options) {
    const auto it = std::find_if(ruleset_.title_options.begin(), ruleset_.title_options.end(),
                                 [&](const TitleOption& o) { return o.key == rule.key; });
    const decltype(TitleOption::value)* value = it == ruleset_.title_options.end() ? nullptr : &it->value;
    const std::string id = "option:" + rule.key;
    const std::string label = content_name(rule.key, title_);
    const std::string pointer = "/title_options/" + rule.key;
    const auto wrong_type = [&] {
      add_blocked(id, label, pointer, "", "Set to something else", [this, key = rule.key] { set_title_option(key, std::nullopt); });
    };
    switch (rule.kind) {
      case TitleOptionRule::Kind::boolean: {
        const bool* v = value ? std::get_if<bool>(value) : nullptr;
        if (value && !v) {
          wrong_type();
          break;
        }
        add_choice({id, label, pointer, {kOwn, "On", "Off"}, !v ? 0u : (*v ? 1u : 2u)}, [this, key = rule.key](std::size_t pick) {
          if (pick == 0) {
            set_title_option(key, std::nullopt);
          } else {
            set_title_option(key, pick == 1);
          }
        });
        break;
      }
      case TitleOptionRule::Kind::integer: {
        const std::int64_t* v = value ? std::get_if<std::int64_t>(value) : nullptr;
        if (value && !v) {
          wrong_type();
          break;
        }
        add_number({id, label, pointer, "", rule.min, rule.max, 1}, v ? std::optional(*v) : std::nullopt,
                   [this, key = rule.key](std::optional<std::int64_t> n) {
                     if (n) {
                       set_title_option(key, *n);
                     } else {
                       set_title_option(key, std::nullopt);
                     }
                   });
        break;
      }
      case TitleOptionRule::Kind::string: {
        const std::string* v = value ? std::get_if<std::string>(value) : nullptr;
        const auto at = v ? std::find(rule.values.begin(), rule.values.end(), *v) : rule.values.end();
        if (value && at == rule.values.end()) {
          wrong_type();
          break;
        }
        std::vector<std::string> values = {kOwn};
        for (const std::string& x : rule.values) values.push_back(content_name(x, title_));
        add_choice({id, label, pointer, std::move(values), v ? static_cast<std::size_t>(at - rule.values.begin()) + 1 : 0u},
                   [this, key = rule.key, all = rule.values](std::size_t pick) {
                     if (pick == 0) {
                       set_title_option(key, std::nullopt);
                     } else {
                       set_title_option(key, all[pick - 1]);
                     }
                   });
        break;
      }
    }
  }
  for (const TitleOption& o : ruleset_.title_options) {
    if (title_->option(o.key)) continue;
    add_blocked("option:" + o.key, content_name(o.key, title_), "/title_options/" + o.key, "", "Set",
                [this, key = o.key] { set_title_option(key, std::nullopt); });
  }
}

void RulesetEditor::build_unavailable() {
  if (unavailable_.empty()) return;
  add_section("Not available in " + title_name(title_->title));
  EditorRow fold;
  fold.id = "unavailable";
  fold.label = unfolded_ ? "Hide these options" : "Show " + amount(static_cast<std::int64_t>(unavailable_.size()), "options");
  fold.activate = [this] { unfolded_ = !unfolded_; };
  add(std::move(fold));
  if (unfolded_) rows_.insert(rows_.end(), unavailable_.begin(), unavailable_.end());
}

// ---- Messages ----------------------------------------------------------------------

void RulesetEditor::place_messages() {
  general_.clear();
  errors_ = 0;
  warnings_ = 0;
  for (const Diagnostic& d : rules::validate_ruleset(ruleset_, titles_)) {
    const bool error = d.severity == Severity::error;
    ++(error ? errors_ : warnings_);
    const std::string text = explain(d, &ruleset_, title_);
    // The row whose pointer is the longest start of the message's.
    EditorRow* best = nullptr;
    std::size_t best_size = 0;
    for (EditorRow& row : rows_) {
      for (const std::string& p : row.pointers) {
        const bool inside = d.path.starts_with(p) && (d.path.size() == p.size() || d.path[p.size()] == '/');
        if (!inside || p.size() <= best_size) continue;
        best = &row;
        best_size = p.size();
      }
    }
    if (!best) {
      const std::string field = field_name(d.path, title_);
      general_.push_back(field.empty() ? text : field + ": " + text);
      continue;
    }
    std::vector<std::string>& list = error ? best->errors : best->warnings;
    if (!contains(list, text)) list.push_back(text);
    // The message gives the reason, so a disabled row does not say it twice.
    if (error && best->disabled) best->hint = "Select to remove it.";
  }
}

}  // namespace mpt::ui
