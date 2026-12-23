// Parsing rules/titles/<id>.json (mpt/rules/title_rules.h).
#include "mpt/rules/title_rules.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <stdexcept>
#include <utility>

#include "embedded.h"

namespace mpt::rules {
namespace {

using nlohmann::json;

struct Bad : std::runtime_error {
  using std::runtime_error::runtime_error;
};

void only_keys(const json& j, std::initializer_list<std::string_view> allowed, std::string_view where) {
  if (!j.is_object()) throw Bad(std::string(where) + " must be an object");
  for (const auto& [key, value] : j.items()) {
    if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) throw Bad(std::string(where) + " has an unknown key '" + key + "'");
  }
}

const json& need(const json& j, const char* key, std::string_view where) {
  if (!j.contains(key)) throw Bad(std::string(where) + " needs '" + key + "'");
  return j.at(key);
}

std::int32_t int_of(const json& j, std::string_view where) {
  if (!j.is_number_integer()) throw Bad(std::string(where) + " must be an integer");
  const auto v = j.get<std::int64_t>();
  if (v < -1000000 || v > 1000000) throw Bad(std::string(where) + " is out of range");
  return static_cast<std::int32_t>(v);
}

bool bool_of(const json& j, std::string_view where) {
  if (!j.is_boolean()) throw Bad(std::string(where) + " must be true or false");
  return j.get<bool>();
}

std::string string_of(const json& j, std::string_view where) {
  if (!j.is_string()) throw Bad(std::string(where) + " must be a string");
  return j.get<std::string>();
}

// Text players see: non-empty, at most `max_bytes` bytes, no control characters.
std::string display_text(const json& j, std::string_view where, std::size_t max_bytes) {
  std::string s = string_of(j, where);
  if (s.empty() || s.size() > max_bytes)
    throw Bad(std::string(where) + " must be 1 to " + std::to_string(max_bytes) + " bytes");
  for (const char c : s)
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) throw Bad(std::string(where) + " has a control character");
  return s;
}

IntRange range_of(const json& j, std::string_view where) {
  only_keys(j, {"min", "max"}, where);
  IntRange r{int_of(need(j, "min", where), std::string(where) + ".min"), int_of(need(j, "max", where), std::string(where) + ".max")};
  if (r.min > r.max) throw Bad(std::string(where) + " has min above max");
  return r;
}

ContentId id_of(const json& j, TitleId title, std::string_view kind, std::string_view where) {
  const std::string text = string_of(j, where);
  std::optional<ContentId> id = ContentId::parse(text);
  if (!id || id->title() != title || id->kind() != kind) {
    throw Bad(std::string(where) + " '" + text + "' is not a " + std::string(to_string(title)) + "." + std::string(kind) + " ID");
  }
  return *id;
}

TitleRules parse(const json& j) {
  only_keys(j, {"format", "version", "title", "frame_rate", "unconfirmed", "length", "defaults", "limits", "bonus_star_awards",
                "pool_required_types", "capabilities", "boards", "minigames", "options"},
            "title rules");
  if (need(j, "format", "title rules") != "mpt.title_rules") throw Bad("format must be mpt.title_rules");
  if (need(j, "version", "title rules") != 1) throw Bad("version must be 1");
  TitleRules t;
  const std::optional<TitleId> title = parse_title_id(string_of(need(j, "title", "title rules"), "title"));
  if (!title) throw Bad("unknown title");
  t.title = *title;
  t.frame_rate = int_of(need(j, "frame_rate", "title rules"), "frame_rate");
  if (t.frame_rate <= 0) throw Bad("frame_rate must be positive");

  if (j.contains("unconfirmed")) {
    const json& u = j["unconfirmed"];
    only_keys(u, {"owner", "fields"}, "unconfirmed");
    t.unconfirmed_owner = string_of(need(u, "owner", "unconfirmed"), "unconfirmed.owner");
    static constexpr std::string_view kKnown[] = {"frame_rate", "length", "defaults", "limits", "bonus_star_awards",
                                                  "pool_required_types", "capabilities", "excludable", "unlock_required",
                                                  "party_eligible", "type", "tags", "name"};
    for (const json& f : need(u, "fields", "unconfirmed")) {
      const std::string field = string_of(f, "unconfirmed.fields");
      if (std::find(std::begin(kKnown), std::end(kKnown), field) == std::end(kKnown))
        throw Bad("unconfirmed.fields has an unknown member '" + field + "'");
      t.unconfirmed.push_back(field);
    }
    if (t.unconfirmed_owner.empty() || t.unconfirmed.empty()) throw Bad("unconfirmed needs an owner and at least one field");
  }

  const json& len = need(j, "length", "title rules");
  only_keys(len, {"unit", "min", "max", "step", "default"}, "length");
  t.length.unit = string_of(need(len, "unit", "length"), "length.unit");
  if (t.length.unit != "turns" && t.length.unit != "rounds") throw Bad("length.unit must be turns or rounds");
  t.length.min = int_of(need(len, "min", "length"), "length.min");
  t.length.max = int_of(need(len, "max", "length"), "length.max");
  t.length.step = int_of(need(len, "step", "length"), "length.step");
  t.length.default_value = int_of(need(len, "default", "length"), "length.default");
  if (t.length.min < 1 || t.length.min > t.length.max || t.length.step < 1 || t.length.default_value < t.length.min ||
      t.length.default_value > t.length.max)
    throw Bad("length is inconsistent");

  const json& def = need(j, "defaults", "title rules");
  only_keys(def, {"starting_coins", "star_cost", "starting_stars", "bonus_stars"}, "defaults");
  t.default_starting_coins = int_of(need(def, "starting_coins", "defaults"), "defaults.starting_coins");
  t.default_star_cost = int_of(need(def, "star_cost", "defaults"), "defaults.star_cost");
  t.default_starting_stars = int_of(need(def, "starting_stars", "defaults"), "defaults.starting_stars");
  t.default_bonus_stars = bool_of(need(def, "bonus_stars", "defaults"), "defaults.bonus_stars");

  const json& lim = need(j, "limits", "title rules");
  only_keys(lim, {"starting_coins", "star_cost", "starting_stars"}, "limits");
  t.starting_coins = range_of(need(lim, "starting_coins", "limits"), "limits.starting_coins");
  t.star_cost = range_of(need(lim, "star_cost", "limits"), "limits.star_cost");
  t.starting_stars = range_of(need(lim, "starting_stars", "limits"), "limits.starting_stars");

  for (const json& a : need(j, "bonus_star_awards", "title rules")) t.bonus_star_awards.push_back(string_of(a, "bonus_star_awards"));
  for (const json& p : need(j, "pool_required_types", "title rules")) {
    const std::optional<MinigameType> type = parse_minigame_type(string_of(p, "pool_required_types"));
    if (!type) throw Bad("pool_required_types has an unknown type");
    t.pool_required_types.push_back(*type);
  }

  const json& caps = need(j, "capabilities", "title rules");
  if (!caps.is_object()) throw Bad("capabilities must be an object");
  for (const auto& [option, row] : caps.items()) {
    if (std::find(kRuleOptions.begin(), kRuleOptions.end(), option) == kRuleOptions.end())
      throw Bad("capabilities has an unknown option '" + option + "'");
    const std::string where = "capabilities." + option;
    only_keys(row, {"status", "hook", "reason", "note"}, where);
    const std::string status = string_of(need(row, "status", where), std::string(where) + ".status");
    Capability c;
    if (status == "supported") {
      c.supported = true;
      if (row.contains("reason") || row.contains("note"))
        throw Bad(std::string(where) + " is supported, so it has a hook, not a reason or a note");
      c.note = string_of(need(row, "hook", where), std::string(where) + ".hook");
      if (c.note.empty()) throw Bad(std::string(where) + " needs a non-empty hook");
    } else if (status == "unsupported") {
      if (row.contains("hook")) throw Bad(std::string(where) + " is unsupported, so it has a reason, not a hook");
      c.reason = display_text(need(row, "reason", where), std::string(where) + ".reason", 160);
      if (row.contains("note")) c.note = string_of(row["note"], std::string(where) + ".note");
    } else {
      throw Bad(std::string(where) + ".status must be supported or unsupported");
    }
    t.capabilities.emplace(option, std::move(c));
  }
  for (std::string_view option : kRuleOptions) {
    if (t.capabilities.find(option) == t.capabilities.end())
      throw Bad("capabilities has no row for '" + std::string(option) + "'");
  }

  std::set<std::string> seen;
  for (const json& b : need(j, "boards", "title rules")) {
    only_keys(b, {"id", "name", "party", "unlock_required"}, "board");
    BoardRule rule{id_of(need(b, "id", "board"), t.title, "board", "board id")};
    rule.name = display_text(need(b, "name", rule.id.str()), rule.id.str() + ".name", 64);
    rule.party = bool_of(need(b, "party", "board"), "board.party");
    if (b.contains("unlock_required")) rule.unlock_required = bool_of(b["unlock_required"], "board.unlock_required");
    if (!seen.insert(rule.id.str()).second) throw Bad("board " + rule.id.str() + " is listed twice");
    t.boards.push_back(std::move(rule));
  }
  for (const json& m : need(j, "minigames", "title rules")) {
    only_keys(m, {"id", "name", "type", "party_eligible", "tags", "excludable"}, "minigame");
    MinigameRule rule{id_of(need(m, "id", "minigame"), t.title, "minigame", "minigame id")};
    rule.name = display_text(need(m, "name", rule.id.str()), rule.id.str() + ".name", 64);
    const std::optional<MinigameType> type = parse_minigame_type(string_of(need(m, "type", "minigame"), "minigame.type"));
    if (!type) throw Bad(rule.id.str() + " has an unknown type");
    rule.type = *type;
    rule.party_eligible = bool_of(need(m, "party_eligible", "minigame"), "minigame.party_eligible");
    for (const json& tag : need(m, "tags", "minigame")) rule.tags.push_back(string_of(tag, "minigame.tags"));
    if (m.contains("excludable")) rule.excludable = bool_of(m["excludable"], "minigame.excludable");
    if (!seen.insert(rule.id.str()).second) throw Bad("minigame " + rule.id.str() + " is listed twice");
    t.minigames.push_back(std::move(rule));
  }
  if (j.contains("options")) {
    for (const json& o : j["options"]) {
      only_keys(o, {"key", "name", "type", "min", "max", "values", "hook"}, "option");
      TitleOptionRule rule;
      rule.key = id_of(need(o, "key", "option"), t.title, "option", "option key").str();
      if (rule.key.size() > kMaxTitleOptionKeyChars) throw Bad(rule.key + " is longer than 128 characters");
      const std::string where = "option " + rule.key;
      rule.name = display_text(need(o, "name", where), where + ".name", 64);
      rule.hook = string_of(need(o, "hook", where), where + ".hook");
      if (rule.hook.empty()) throw Bad(where + " needs a non-empty hook");
      const std::string type = string_of(need(o, "type", where), where + ".type");
      if (type == "bool") {
        rule.kind = TitleOptionRule::Kind::boolean;
        only_keys(o, {"key", "name", "type", "hook"}, where);
      } else if (type == "int") {
        rule.kind = TitleOptionRule::Kind::integer;
        only_keys(o, {"key", "name", "type", "min", "max", "hook"}, where);
        for (auto [key, out] : {std::pair{"min", &rule.min}, std::pair{"max", &rule.max}}) {
          const json& v = need(o, key, where);
          if (!v.is_number_integer() || (v.is_number_unsigned() && v.get<std::uint64_t>() > std::uint64_t(kMaxTitleOptionInt)))
            throw Bad(where + "." + key + " must be an integer of at most 18 digits");
          *out = v.get<std::int64_t>();
          if (*out < -kMaxTitleOptionInt || *out > kMaxTitleOptionInt)
            throw Bad(where + "." + key + " must be an integer of at most 18 digits");
        }
        if (rule.min > rule.max) throw Bad(where + " has min above max");
      } else if (type == "string") {
        rule.kind = TitleOptionRule::Kind::string;
        only_keys(o, {"key", "name", "type", "values", "hook"}, where);
        for (const json& v : need(o, "values", where)) {
          std::string value = string_of(v, where + ".values");
          if (!title_option_value_ok(value)) throw Bad(where + " has a value that is not [a-z0-9_.]{1,64}");
          if (std::find(rule.values.begin(), rule.values.end(), value) != rule.values.end())
            throw Bad(where + " lists '" + value + "' twice");
          rule.values.push_back(std::move(value));
        }
        if (rule.values.empty()) throw Bad(where + " needs at least one value");
      } else {
        throw Bad(where + ".type must be bool, int or string");
      }
      if (!seen.insert(rule.key).second) throw Bad("option " + rule.key + " is listed twice");
      t.options.push_back(std::move(rule));
    }
    std::sort(t.options.begin(), t.options.end(),
              [](const TitleOptionRule& a, const TitleOptionRule& b) { return a.key < b.key; });
  }
  return t;
}

}  // namespace

std::string_view title_name(TitleId title) {
  switch (title) {
    case TitleId::mp1: return "Mario Party";
    case TitleId::mp2: return "Mario Party 2";
    case TitleId::mp3: return "Mario Party 3";
    case TitleId::mp4: return "Mario Party 4";
    case TitleId::mp5: return "Mario Party 5";
    case TitleId::mp6: return "Mario Party 6";
    case TitleId::mp7: return "Mario Party 7";
    case TitleId::mp8: return "Mario Party 8";
    case TitleId::mp9: return "Mario Party 9";
    case TitleId::mp10: return "Mario Party 10";
  }
  return "this game";
}

const Capability& TitleRules::capability(std::string_view option) const {
  auto it = capabilities.find(option);
  if (it == capabilities.end()) std::abort();  // parse_title_rules requires a row for every option
  return it->second;
}

const BoardRule* TitleRules::board(std::string_view id) const {
  for (const BoardRule& b : boards)
    if (b.id.str() == id) return &b;
  return nullptr;
}

const MinigameRule* TitleRules::minigame(std::string_view id) const {
  for (const MinigameRule& m : minigames)
    if (m.id.str() == id) return &m;
  return nullptr;
}

const TitleOptionRule* TitleRules::option(std::string_view key) const {
  for (const TitleOptionRule& o : options)
    if (o.key == key) return &o;
  return nullptr;
}

std::variant<TitleRules, Result> parse_title_rules(std::string_view json_text) {
  try {
    return parse(json::parse(json_text.begin(), json_text.end()));
  } catch (const Bad& e) {
    return Result::failure(e.what());
  } catch (const json::exception& e) {
    return Result::failure(std::string("not valid title rules: ") + e.what());
  }
}

const std::vector<TitleRules>& builtin_title_rules() {
  static const std::vector<TitleRules> rules = [] {
    std::vector<TitleRules> out;
    for (const embedded::File& f : embedded::files()) {
      if (f.path.substr(0, 7) != "titles/") continue;
      auto parsed = parse_title_rules(f.text);
      if (auto* bad = std::get_if<Result>(&parsed)) {
        std::fprintf(stderr, "rules: built-in %.*s: %s\n", static_cast<int>(f.path.size()), f.path.data(), bad->error().c_str());
        std::abort();
      }
      out.push_back(std::move(std::get<TitleRules>(parsed)));
    }
    return out;
  }();
  return rules;
}

}  // namespace mpt::rules
