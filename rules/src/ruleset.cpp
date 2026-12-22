// Parsing and writing ruleset files (mpt/rules/ruleset.h).
#include "mpt/rules/ruleset.h"

#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <stdexcept>
#include <variant>

#include "embedded.h"

namespace mpt::rules {
namespace {

using nlohmann::json;

constexpr std::string_view kSchemaPath = "schema/ruleset.v1.schema.json";

class Collector : public nlohmann::json_schema::basic_error_handler {
 public:
  explicit Collector(Diagnostics& out) : out_(out) {}
  void error(const json::json_pointer& ptr, const json& instance, const std::string& message) override {
    basic_error_handler::error(ptr, instance, message);
    out_.push_back({Severity::error, "schema", ptr.to_string(), message});
  }

 private:
  Diagnostics& out_;
};

const nlohmann::json_schema::json_validator& validator() {
  static const nlohmann::json_schema::json_validator v = [] {
    nlohmann::json_schema::json_validator built;
    built.set_root_schema(json::parse(ruleset_schema_v1()));  // the unit tests keep it valid
    return built;
  }();
  return v;
}

// Library messages quote the input; never echo more than this much of it (as the codec does).
constexpr std::size_t kMaxEcho = 64;

std::string capped(std::string_view text) {
  return text.size() <= kMaxEcho ? std::string(text) : std::string(text.substr(0, kMaxEcho)) + "...";
}

bool has_control_character(std::string_view text) {
  for (char c : text) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f) return true;
  }
  return false;
}

std::vector<std::string> strings(const json& array) {
  std::vector<std::string> out;
  for (const json& v : array) out.push_back(v.get<std::string>());
  return out;
}

// After the schema has passed, so every value has the type and form the schema gives it.
MinigameFilter filter_from(const json& j) {
  MinigameFilter f;
  if (j.contains("titles"))
    for (const json& t : j["titles"]) f.titles.push_back(*parse_title_id(t.get<std::string>()));
  if (j.contains("types"))
    for (const json& t : j["types"]) f.types.push_back(*parse_minigame_type(t.get<std::string>()));
  if (j.contains("tags")) f.tags = strings(j["tags"]);
  if (j.contains("ids")) f.ids = strings(j["ids"]);
  return f;
}

PerSeat per_seat_from(const json& j) {
  PerSeat out{};
  for (std::size_t i = 0; i < out.size(); ++i) out[i] = j.at(i).get<std::int32_t>();
  return out;
}

CpuLevel cpu_level_from(const std::string& s) {
  if (s == "easy") return CpuLevel::easy;
  if (s == "normal") return CpuLevel::normal;
  if (s == "hard") return CpuLevel::hard;
  return CpuLevel::very_hard;
}

std::string_view to_string(CpuLevel level) {
  switch (level) {
    case CpuLevel::easy: return "easy";
    case CpuLevel::normal: return "normal";
    case CpuLevel::hard: return "hard";
    case CpuLevel::very_hard: return "very_hard";
  }
  return "normal";
}

Ruleset ruleset_from(const json& j) {
  Ruleset r;
  r.name = j["name"].get<std::string>();
  if (j.contains("description")) r.description = j["description"].get<std::string>();
  for (const json& t : j["titles"]) r.titles.push_back(*parse_title_id(t.get<std::string>()));
  if (j.contains("boards")) {
    BoardRules b;
    b.pool = strings(j["boards"]["pool"]);
    b.selection = j["boards"]["selection"] == "random" ? BoardSelection::random : BoardSelection::fixed;
    r.boards = std::move(b);
  }
  if (j.contains("minigames")) {
    const json& m = j["minigames"];
    if (m.contains("include")) r.minigames_include = filter_from(m["include"]);
    if (m.contains("exclude")) r.minigames_exclude = filter_from(m["exclude"]);
  }
  if (j.contains("length")) {
    const json& l = j["length"];
    if (l.contains("turns")) r.turns = l["turns"].get<std::int32_t>();
    if (l.contains("rounds")) r.rounds = l["rounds"].get<std::int32_t>();
  }
  if (j.contains("minigame_time_limit_seconds"))
    r.minigame_time_limit_seconds = j["minigame_time_limit_seconds"].get<std::int32_t>();
  if (j.contains("coins") && j["coins"].contains("starting")) r.starting_coins = j["coins"]["starting"].get<std::int32_t>();
  if (j.contains("stars")) {
    const json& s = j["stars"];
    if (s.contains("cost")) r.star_cost = s["cost"].get<std::int32_t>();
    if (s.contains("starting")) r.starting_stars = s["starting"].get<std::int32_t>();
    if (s.contains("to_win")) r.stars_to_win = s["to_win"].get<std::int32_t>();
  }
  if (j.contains("bonus_stars")) {
    BonusStarRules b;
    b.enabled = j["bonus_stars"]["enabled"].get<bool>();
    if (j["bonus_stars"].contains("awards")) b.awards = strings(j["bonus_stars"]["awards"]);
    r.bonus_stars = std::move(b);
  }
  if (j.contains("items")) r.excluded_items = strings(j["items"]["exclude"]);
  if (j.contains("spaces")) r.excluded_spaces = strings(j["spaces"]["exclude"]);
  if (j.contains("handicaps")) {
    const json& h = j["handicaps"];
    if (h.contains("starting_stars")) r.handicap_starting_stars = per_seat_from(h["starting_stars"]);
    if (h.contains("starting_coins")) r.handicap_starting_coins = per_seat_from(h["starting_coins"]);
  }
  if (j.contains("cpu")) {
    CpuRules c;
    const json& d = j["cpu"]["difficulty"];
    if (d.is_string()) {
      c.difficulty.fill(cpu_level_from(d.get<std::string>()));
    } else {
      c.per_seat = true;
      for (std::size_t i = 0; i < c.difficulty.size(); ++i) c.difficulty[i] = cpu_level_from(d.at(i).get<std::string>());
    }
    r.cpu = c;
  }
  if (j.contains("title_options")) {
    // A JSON object's items come in key order, so the vector is sorted and unique.
    for (const auto& [key, value] : j["title_options"].items()) {
      TitleOption o;
      o.key = key;
      if (value.is_boolean()) {
        o.value = value.get<bool>();
      } else if (value.is_string()) {
        o.value = value.get<std::string>();
      } else {
        o.value = value.get<std::int64_t>();
      }
      r.title_options.push_back(std::move(o));
    }
  }
  return r;
}

json filter_json(const MinigameFilter& f) {
  json j = json::object();
  if (!f.titles.empty()) {
    json a = json::array();
    for (TitleId t : f.titles) a.push_back(std::string(to_string(t)));
    j["titles"] = a;
  }
  if (!f.types.empty()) {
    json a = json::array();
    for (MinigameType t : f.types) a.push_back(std::string(to_string(t)));
    j["types"] = a;
  }
  if (!f.tags.empty()) j["tags"] = f.tags;
  if (!f.ids.empty()) j["ids"] = f.ids;
  return j;
}

// The exact D-2 bound for a title-option integer. The schema states it too, but its validator
// compares numbers as doubles, which cannot tell 10^18 from 10^18 - 1.
bool title_option_json_ok(const json& v) {
  if (v.is_boolean() || v.is_string()) return true;
  if (!v.is_number_integer()) return false;
  if (v.is_number_unsigned()) return v.get<std::uint64_t>() <= static_cast<std::uint64_t>(kMaxTitleOptionInt);
  const std::int64_t i = v.get<std::int64_t>();
  return i >= -kMaxTitleOptionInt && i <= kMaxTitleOptionInt;
}

json title_option_json(const decltype(TitleOption::value)& value) {
  return std::visit([](const auto& v) { return json(v); }, value);
}

}  // namespace

std::string_view to_string(MinigameType type) {
  switch (type) {
    case MinigameType::four_player: return "4p";
    case MinigameType::one_vs_three: return "1v3";
    case MinigameType::two_vs_two: return "2v2";
    case MinigameType::battle: return "battle";
    case MinigameType::duel: return "duel";
    case MinigameType::bowser: return "bowser";
    case MinigameType::special: return "special";
  }
  return "special";
}

std::optional<MinigameType> parse_minigame_type(std::string_view text) {
  for (MinigameType t : {MinigameType::four_player, MinigameType::one_vs_three, MinigameType::two_vs_two,
                         MinigameType::battle, MinigameType::duel, MinigameType::bowser, MinigameType::special})
    if (to_string(t) == text) return t;
  return std::nullopt;
}

bool has_errors(const Diagnostics& diagnostics) {
  for (const Diagnostic& d : diagnostics)
    if (d.severity == Severity::error) return true;
  return false;
}

std::string to_string(const Diagnostic& d) {
  std::string out = d.severity == Severity::error ? "error [" : "warning [";
  out += d.code;
  out += "] ";
  out += d.path.empty() ? std::string("/") : d.path;
  out += ": ";
  out += d.message;
  return out;
}

std::string_view ruleset_schema_v1() {
  static const std::string_view text = [] {
    std::optional<std::string_view> found = embedded::find(kSchemaPath);
    if (!found) std::abort();  // rules/CMakeLists.txt always embeds it
    return *found;
  }();
  return text;
}

bool title_option_value_ok(const decltype(TitleOption::value)& value) {
  if (const std::int64_t* i = std::get_if<std::int64_t>(&value)) return *i >= -kMaxTitleOptionInt && *i <= kMaxTitleOptionInt;
  if (const std::string* s = std::get_if<std::string>(&value)) {
    if (s->empty() || s->size() > kMaxTitleOptionStringChars) return false;
    for (const char c : *s)
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.')) return false;
  }
  return true;
}

ParseOutcome parse_ruleset(std::string_view json_text) {
  ParseOutcome out;
  // Ruleset files come from peers and from disk: refuse sizes, depths and string lengths no valid
  // file has before anything (the schema validator's regexes included) sees them.
  if (json_text.size() > kMaxRulesetBytes) {
    out.diagnostics.push_back({Severity::error, "json", "",
                               "too large: " + std::to_string(json_text.size()) + " bytes, the limit is " +
                                   std::to_string(kMaxRulesetBytes)});
    return out;
  }
  struct Refused {
    std::string why;
  };
  const json::parser_callback_t guard = [](int depth, json::parse_event_t event, json& parsed) -> bool {
    if ((event == json::parse_event_t::object_start || event == json::parse_event_t::array_start) && depth >= kMaxRulesetDepth)
      throw Refused{"nested deeper than " + std::to_string(kMaxRulesetDepth) + " levels"};
    if ((event == json::parse_event_t::key || event == json::parse_event_t::value) && parsed.is_string() &&
        parsed.get_ref<const std::string&>().size() > kMaxRulesetStringBytes)
      throw Refused{"a string is longer than " + std::to_string(kMaxRulesetStringBytes) + " bytes"};
    return true;
  };
  json doc;
  try {
    doc = json::parse(json_text.begin(), json_text.end(), guard);
  } catch (const Refused& e) {
    out.diagnostics.push_back({Severity::error, "json", "", "refused: " + e.why});
    return out;
  } catch (const json::exception& e) {
    out.diagnostics.push_back({Severity::error, "json", "", "not valid JSON: " + capped(e.what())});
    return out;
  }
  try {
    Collector collector(out.diagnostics);
    validator().validate(doc, collector);
    if (has_errors(out.diagnostics)) return out;

    for (const char* key : {"name", "description"}) {
      if (doc.contains(key) && has_control_character(doc[key].get<std::string>()))
        out.diagnostics.push_back({Severity::error, "text", std::string("/") + key, "must not contain control characters"});
    }
    if (doc.contains("title_options")) {
      for (const auto& [key, value] : doc["title_options"].items()) {
        if (!title_option_json_ok(value))
          out.diagnostics.push_back({Severity::error, "schema", "/title_options/" + key,
                                     "must be true, false, an integer of at most 18 digits or a [a-z0-9_.] string"});
      }
    }
    if (has_errors(out.diagnostics)) return out;
    out.ruleset = ruleset_from(doc);
  } catch (const std::exception& e) {
    // A value the schema let through but the typed reader cannot hold (for example a number out of
    // range). Never a crash: the file is refused.
    out.ruleset.reset();
    out.diagnostics.push_back({Severity::error, "schema", "", "cannot be read: " + capped(e.what())});
  }
  return out;
}

std::string to_json(const Ruleset& r) {
  json j = json::object();
  j["format"] = "mpt.ruleset";
  j["version"] = kRulesetFormatVersion;
  j["name"] = r.name;
  if (!r.description.empty()) j["description"] = r.description;
  json titles = json::array();
  for (TitleId t : r.titles) titles.push_back(std::string(to_string(t)));
  j["titles"] = titles;
  if (r.boards) j["boards"] = {{"pool", r.boards->pool}, {"selection", r.boards->selection == BoardSelection::random ? "random" : "fixed"}};
  if (r.minigames_include || r.minigames_exclude) {
    json m = json::object();
    if (r.minigames_include) m["include"] = filter_json(*r.minigames_include);
    if (r.minigames_exclude) m["exclude"] = filter_json(*r.minigames_exclude);
    j["minigames"] = m;
  }
  if (r.turns) j["length"] = {{"turns", *r.turns}};
  if (r.rounds) j["length"] = {{"rounds", *r.rounds}};
  if (r.minigame_time_limit_seconds) j["minigame_time_limit_seconds"] = *r.minigame_time_limit_seconds;
  if (r.starting_coins) j["coins"] = {{"starting", *r.starting_coins}};
  if (r.star_cost || r.starting_stars || r.stars_to_win) {
    json s = json::object();
    if (r.star_cost) s["cost"] = *r.star_cost;
    if (r.starting_stars) s["starting"] = *r.starting_stars;
    if (r.stars_to_win) s["to_win"] = *r.stars_to_win;
    j["stars"] = s;
  }
  if (r.bonus_stars) {
    json b = {{"enabled", r.bonus_stars->enabled}};
    if (r.bonus_stars->awards) b["awards"] = *r.bonus_stars->awards;
    j["bonus_stars"] = b;
  }
  if (!r.excluded_items.empty()) j["items"] = {{"exclude", r.excluded_items}};
  if (!r.excluded_spaces.empty()) j["spaces"] = {{"exclude", r.excluded_spaces}};
  if (r.handicap_starting_stars || r.handicap_starting_coins) {
    json h = json::object();
    if (r.handicap_starting_stars) h["starting_stars"] = *r.handicap_starting_stars;
    if (r.handicap_starting_coins) h["starting_coins"] = *r.handicap_starting_coins;
    j["handicaps"] = h;
  }
  if (r.cpu) {
    json d;
    if (r.cpu->per_seat) {
      d = json::array();
      for (CpuLevel l : r.cpu->difficulty) d.push_back(std::string(to_string(l)));
    } else {
      d = std::string(to_string(r.cpu->difficulty[0]));
    }
    j["cpu"] = {{"difficulty", d}};
  }
  if (!r.title_options.empty()) {
    json o = json::object();
    for (const TitleOption& option : r.title_options) o[option.key] = title_option_json(option.value);
    j["title_options"] = o;
  }
  return j.dump();
}

}  // namespace mpt::rules
