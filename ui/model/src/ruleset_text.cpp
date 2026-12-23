#include "mpt/ui/model/ruleset_text.h"

#include <algorithm>
#include <array>
#include <set>
#include <utility>
#include <variant>

#include "mpt/core/content_id.h"

namespace mpt::ui {
namespace {

using rules::Diagnostic;
using rules::MinigameType;
using rules::Ruleset;
using rules::TitleOptionRule;
using rules::TitleRules;

// P2-12: remove mp4 here once Mp4Adapter::applyRuleset applies the rule hooks. The notices
// in the ruleset picker and editor go away with it.
constexpr std::array kNoRuleHooks = {TitleId::mp4};

// The JSON and schema libraries quote the file in their messages, in any length.
constexpr std::size_t kMaxDetail = 160;

bool starts_with(std::string_view text, std::string_view prefix) { return text.substr(0, prefix.size()) == prefix; }

bool under(std::string_view pointer, std::string_view base) {
  return starts_with(pointer, base) && (pointer.size() == base.size() || pointer[base.size()] == '/');
}

bool word_char(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.'; }

// A message from rules/ with its IDs ("mp5.board.north", "mp5", "1v3") as names.
std::string with_names(std::string_view message, const TitleRules* title) {
  std::string out;
  for (std::size_t i = 0; i < message.size();) {
    if (!word_char(message[i])) {
      out += message[i++];
      continue;
    }
    std::size_t end = i;
    while (end < message.size() && word_char(message[end])) ++end;
    std::string_view word = message.substr(i, end - i);
    std::string_view dots;
    while (!word.empty() && word.back() == '.') {
      word.remove_suffix(1);
      dots = message.substr(i + word.size(), end - i - word.size());
    }
    if (ContentId::parse(word)) {
      out += content_name(word, title);
    } else if (const std::optional<TitleId> game = parse_title_id(word)) {
      out += title_name(*game);
    } else if (word == "4p" || word == "1v3" || word == "2v2") {
      out += type_name(*rules::parse_minigame_type(word));
    } else {
      out += word;
    }
    out += dots;
    i = end;
  }
  return out;
}

// The array index at the end of a pointer: 2 for "/boards/pool/2".
std::optional<std::size_t> last_index(std::string_view pointer) {
  const std::size_t slash = pointer.rfind('/');
  if (slash == std::string_view::npos || slash + 1 == pointer.size() || pointer.size() - slash > 7) return std::nullopt;
  std::size_t n = 0;
  for (char c : pointer.substr(slash + 1)) {
    if (c < '0' || c > '9') return std::nullopt;
    n = n * 10 + static_cast<std::size_t>(c - '0');
  }
  return n;
}

// The board, minigame, tag or award a pointer names, as the ruleset writes it.
std::string entry_at(const Ruleset* r, std::string_view pointer) {
  const std::optional<std::size_t> i = last_index(pointer);
  if (r == nullptr || !i) return {};
  const auto pick = [&](const std::vector<std::string>& v) { return *i < v.size() ? v[*i] : std::string(); };
  const auto from_filter = [&](const std::optional<rules::MinigameFilter>& f, std::string_view base) {
    if (!f) return std::string();
    if (under(pointer, std::string(base) + "/ids")) return pick(f->ids);
    if (under(pointer, std::string(base) + "/tags")) return pick(f->tags);
    return std::string();
  };
  if (under(pointer, "/boards/pool") && r->boards) return pick(r->boards->pool);
  if (under(pointer, "/minigames/include")) return from_filter(r->minigames_include, "/minigames/include");
  if (under(pointer, "/minigames/exclude")) return from_filter(r->minigames_exclude, "/minigames/exclude");
  if (under(pointer, "/bonus_stars/awards") && r->bonus_stars && r->bonus_stars->awards) return pick(*r->bonus_stars->awards);
  return {};
}

std::string_view kind_at(std::string_view pointer) {
  if (under(pointer, "/boards")) return "board";
  if (under(pointer, "/minigames")) return "minigame";
  if (under(pointer, "/bonus_stars")) return "bonus star";
  return "entry";
}

// The capability row whose reason explains an "unsupported" message at `pointer`.
const rules::Capability* refusal(const TitleRules& title, std::string_view pointer) {
  static constexpr std::pair<std::string_view, std::string_view> kRows[] = {
      {"/boards", "board"},
      {"/length/turns", "turn_count"},
      {"/length/rounds", "rounds"},
      {"/minigame_time_limit_seconds", "minigame_time_limit"},
      {"/coins/starting", "starting_coins"},
      {"/stars/cost", "star_cost"},
      {"/stars/starting", "starting_stars"},
      {"/stars/to_win", "stars_to_win"},
      {"/handicaps/starting_stars", "per_seat_starting_stars"},
      {"/handicaps/starting_stars", "starting_stars"},
      {"/handicaps/starting_coins", "per_seat_starting_coins"},
      {"/handicaps/starting_coins", "starting_coins"},
      {"/bonus_stars/awards", "bonus_star_awards"},
      {"/bonus_stars", "bonus_stars"},
      {"/minigames", "minigame_pool"},
      {"/items", "items"},
      {"/spaces", "spaces"},
      {"/cpu", "cpu_difficulty"},
  };
  for (const auto& [base, option] : kRows) {
    if (!under(pointer, base)) continue;
    const rules::Capability& c = title.capability(option);
    if (!c.supported) return &c;
  }
  return nullptr;
}

std::string from_to(std::int64_t min, std::int64_t max) {
  return "Choose a number from " + std::to_string(min) + " to " + std::to_string(max) + ".";
}

std::string range_text(const TitleRules& t, std::string_view pointer) {
  if (under(pointer, "/length")) {
    std::string text = "Choose " + std::to_string(t.length.min) + " to " + std::to_string(t.length.max) + " " + t.length.unit;
    if (t.length.step > 1) text += ", in steps of " + std::to_string(t.length.step);
    return text + ".";
  }
  if (under(pointer, "/coins") || under(pointer, "/handicaps/starting_coins"))
    return from_to(t.starting_coins.min, t.starting_coins.max);
  if (under(pointer, "/stars/cost")) return from_to(t.star_cost.min, t.star_cost.max);
  if (under(pointer, "/stars/starting") || under(pointer, "/handicaps/starting_stars"))
    return from_to(t.starting_stars.min, t.starting_stars.max);
  constexpr std::string_view kOptions = "/title_options/";
  if (starts_with(pointer, kOptions)) {
    const TitleOptionRule* o = t.option(pointer.substr(kOptions.size()));
    if (o && o->kind == TitleOptionRule::Kind::integer) return from_to(o->min, o->max);
    if (o && o->kind == TitleOptionRule::Kind::string) {
      std::string text = "Choose one of: ";
      for (std::size_t i = 0; i < o->values.size(); ++i) text += (i ? ", " : "") + content_name(o->values[i], &t);
      return text + ".";
    }
  }
  return {};
}

}  // namespace

bool applies_rulesets(TitleId title) {
  return std::find(kNoRuleHooks.begin(), kNoRuleHooks.end(), title) == kNoRuleHooks.end();
}

std::string not_applied_notice(const std::vector<TitleId>& titles) {
  std::string names;
  std::size_t count = 0;
  for (TitleId t : titles) {
    if (applies_rulesets(t)) continue;
    names += (count++ ? ", " : "") + title_name(t);
  }
  if (count == 0) return {};
  return names + (count == 1 ? " does" : " do") +
         " not apply custom rules yet. You can make, check and save rulesets now, but a party still uses the game's own rules.";
}

std::string title_name(TitleId title) { return std::string(rules::title_name(title)); }

std::string content_name(std::string_view id, const TitleRules* title) {
  if (title) {
    if (const rules::BoardRule* b = title->board(id)) return b->name;
    if (const rules::MinigameRule* m = title->minigame(id)) return m->name;
    if (const TitleOptionRule* o = title->option(id)) return o->name;
  }
  const std::optional<ContentId> parsed = ContentId::parse(id);
  const std::string_view name = parsed ? parsed->name() : id;
  std::string out;
  bool start = true;
  for (char c : name) {
    if (c == '_') {
      out += ' ';
      start = true;
    } else {
      out += start && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
      start = false;
    }
  }
  return out;
}

std::string type_name(MinigameType type) {
  switch (type) {
    case MinigameType::four_player: return "4-player";
    case MinigameType::one_vs_three: return "1 vs 3";
    case MinigameType::two_vs_two: return "2 vs 2";
    case MinigameType::battle: return "battle";
    case MinigameType::duel: return "duel";
    case MinigameType::bowser: return "Bowser";
    case MinigameType::special: return "board event";
  }
  return "other";
}

std::string one_line(std::string_view text, std::size_t max_chars) {
  std::string out;
  std::size_t count = 0;
  bool gap = false;
  for (std::size_t i = 0; i < text.size();) {
    const auto lead = static_cast<unsigned char>(text[i]);
    const std::size_t size = lead < 0x80 ? 1 : lead >= 0xC2 && lead < 0xE0 ? 2 : lead >= 0xE0 && lead < 0xF0 ? 3 : lead >= 0xF0 && lead < 0xF5 ? 4 : 0;
    char32_t c = size < 2 ? lead : lead & (0x7Fu >> size);
    bool ok = size > 0 && i + size <= text.size();
    for (std::size_t k = 1; ok && k < size; ++k) {
      const auto next = static_cast<unsigned char>(text[i + k]);
      ok = (next & 0xC0) == 0x80;
      c = (c << 6) | (next & 0x3Fu);
    }
    if (ok && ((size == 3 && c < 0x800) || (size == 4 && (c < 0x10000 || c > 0x10FFFF)) || (c >= 0xD800 && c < 0xE000))) ok = false;
    const bool shown = ok && c > 0x20 && !(c >= 0x7F && c <= 0xA0) && c != 0x61C && !(c >= 0x200B && c <= 0x200F) &&
                       !(c >= 0x2028 && c <= 0x202E) && !(c >= 0x2060 && c <= 0x206F) && c != 0xFEFF;
    if (!shown) {
      gap = !out.empty();
      i += ok ? size : 1;
      continue;
    }
    if (count + (gap ? 1 : 0) >= max_chars) return out + "...";
    if (gap) {
      out += ' ';
      ++count;
    }
    gap = false;
    out += text.substr(i, size);
    ++count;
    i += size;
  }
  return out;
}

std::string sentence(std::string_view text) {
  std::string out(text);
  if (out.empty()) return out;
  if (out.front() >= 'a' && out.front() <= 'z') out.front() = static_cast<char>(out.front() - 'a' + 'A');
  if (const char last = out.back(); last != '.' && last != '!' && last != '?') out += '.';
  return out;
}

std::string field_name(std::string_view pointer, const TitleRules* title) {
  static constexpr std::pair<std::string_view, std::string_view> kNames[] = {
      {"/name", "Name"},
      {"/description", "Description"},
      {"/titles", "Game"},
      {"/boards", "Board"},
      {"/length", "Party length"},
      {"/minigame_time_limit_seconds", "Minigame time limit"},
      {"/minigames", "Minigames"},
      {"/coins", "Starting coins"},
      {"/stars/cost", "Star cost"},
      {"/stars/starting", "Starting stars"},
      {"/stars/to_win", "Stars to win"},
      {"/stars", "Stars"},
      {"/handicaps/starting_stars", "Starting stars per player"},
      {"/handicaps/starting_coins", "Starting coins per player"},
      {"/handicaps", "Per-player settings"},
      {"/bonus_stars/awards", "Which bonus stars"},
      {"/bonus_stars", "Bonus stars"},
      {"/items", "Items"},
      {"/spaces", "Spaces"},
      {"/cpu", "Computer players"},
  };
  for (const auto& [base, name] : kNames)
    if (under(pointer, base)) return std::string(name);
  constexpr std::string_view kOptions = "/title_options/";
  if (starts_with(pointer, kOptions)) return content_name(pointer.substr(kOptions.size()), title);
  return under(pointer, "/title_options") ? "Game options" : std::string();
}

std::string explain(const Diagnostic& d, const Ruleset* ruleset, const TitleRules* title) {
  const std::string game = title ? title_name(title->title) : std::string("The game");
  const std::string entry = entry_at(ruleset, d.path);
  if (d.code == "unsupported" && title) {
    if (starts_with(d.path, "/title_options/")) return game + " has no such option.";
    if (const rules::Capability* c = refusal(*title, d.path)) return sentence(c->reason);
    if (under(d.path, "/length")) return game + " counts a party in " + title->length.unit + ".";
  }
  if (d.code == "contract" && !d.path.empty()) return "This version of Mario Party Together can't apply this yet.";
  if (d.code == "out_of_range" && title) {
    if (std::string text = range_text(*title, d.path); !text.empty()) return text;
  }
  if (d.code == "unknown_content" && !entry.empty())
    return game + " has no " + std::string(kind_at(d.path)) + " called " + content_name(entry, title) + ".";
  if (d.code == "wrong_title") {
    if (const std::optional<ContentId> id = ContentId::parse(entry))
      return content_name(entry, title) + " belongs to " + title_name(id->title()) + ", which this ruleset does not use.";
  }
  if (d.code == "not_eligible" && !entry.empty()) return content_name(entry, title) + " can't be played in a regular party.";
  if (d.code == "unknown_tag" && !entry.empty()) return game + " has no group of minigames called " + content_name(entry, title) + ".";
  if (d.code == "no_title_rules" && ruleset) {
    const std::optional<std::size_t> i = last_index(d.path);
    if (i && *i < ruleset->titles.size())
      return "This version has no rules for " + title_name(ruleset->titles[*i]) + ", so it can't be played yet.";
  }
  if (d.code == "no_title") return "None of the games in this ruleset can be played here.";
  if (d.code == "cross_title") return "A party can use only one game for now.";
  if (d.code == "conflict") {
    if (under(d.path, "/bonus_stars")) return "Bonus stars are off, so there are none to choose from.";
    return "This is set both for everyone and per player. Keep only one of them.";
  }
  if (d.code == "option_type") {
    const TitleOptionRule* o = title ? title->option(d.path.substr(d.path.rfind('/') + 1)) : nullptr;
    if (o && o->kind == TitleOptionRule::Kind::boolean) return "This can only be on or off.";
    if (o && o->kind == TitleOptionRule::Kind::integer) return "This has to be a number.";
    return "This has to be one of the game's own choices.";
  }
  return sentence(with_names(d.message, title));
}

std::string explain_bad_file(const rules::Diagnostics& diagnostics) {
  const auto bad = std::find_if(diagnostics.begin(), diagnostics.end(),
                                [](const Diagnostic& d) { return d.severity == rules::Severity::error; });
  if (bad == diagnostics.end()) return "This file could not be read.";
  if (bad->code == "json") {
    return starts_with(bad->message, "too large") ? "This file is too big to be a ruleset."
                                                  : "This is not a ruleset file, or it is damaged.";
  }
  for (const Diagnostic& d : diagnostics) {
    if (d.path == "/format" || (d.path.empty() && d.message.find("'format'") != std::string::npos))
      return "This is not a ruleset file.";
    if (d.path == "/version") return "This ruleset was made for another version of Mario Party Together.";
  }
  const std::string field = field_name(bad->path, nullptr);
  std::string text = field.empty() ? std::string("Part of this ruleset can't be used.")
                                   : "The setting \"" + field + "\" can't be used.";
  // One mistake can give several messages for the same place, so places are counted. The last
  // part of a message is the validator's actual complaint; it helps whoever wrote the file.
  std::set<std::string_view> places;
  for (const Diagnostic& d : diagnostics) places.insert(d.path);
  if (places.size() > 1) text += " There are " + std::to_string(places.size()) + " problems in this file.";
  std::string_view detail = bad->message;
  if (const std::size_t dash = detail.rfind(" - "); starts_with(detail, "At least one subschema") && dash != std::string_view::npos)
    detail.remove_prefix(dash + 3);
  if (detail == "unexpected instance type") detail = "it holds the wrong kind of value";
  return text + " Details: " + sentence(one_line(detail, kMaxDetail));
}

}  // namespace mpt::ui
