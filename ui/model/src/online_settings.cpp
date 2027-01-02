#include "mpt/ui/model/online_settings.h"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

using nlohmann::json;

constexpr std::size_t kMaxAddress = 255;

// The file can be edited by hand: every value is checked for its type and range.
std::int64_t number(const json& doc, const char* key, std::int64_t min, std::int64_t max, std::int64_t fallback) {
  const auto it = doc.find(key);
  if (it == doc.end() || !it->is_number_integer()) return fallback;
  if (it->is_number_unsigned() && it->get<std::uint64_t>() > static_cast<std::uint64_t>(max)) return fallback;
  const auto value = it->get<std::int64_t>();
  return value >= min && value <= max ? value : fallback;
}

std::string text(const json& doc, const char* key) {
  const auto it = doc.find(key);
  return it != doc.end() && it->is_string() ? it->get<std::string>() : std::string();
}

}  // namespace

OnlineSettings OnlineSettings::parse(std::string_view file) {
  OnlineSettings out;
  const json doc = json::parse(file, nullptr, /*allow_exceptions=*/false);
  if (!doc.is_object()) return out;
  if (std::string name = utf8_prefix(one_line(text(doc, "name"), kMaxRoomName), kMaxRoomName); !name.empty()) out.name = std::move(name);
  if (const auto it = doc.find("listed"); it != doc.end() && it->is_boolean()) out.listed = it->get<bool>();
  out.region = static_cast<Region>(number(doc, "region", 0, static_cast<int>(Region::africa), 0));
  out.seats_here = static_cast<std::uint8_t>(number(doc, "seats_here", 1, 3, 1));
  out.manual_port = static_cast<std::uint16_t>(number(doc, "manual_port", kMinManualPort, 65535, 0));
  if (std::string address = text(doc, "manual_address"); address.size() <= kMaxAddress) out.manual_address = std::move(address);
  if (const auto it = doc.find("rebuild"); it != doc.end() && it->is_array()) {
    for (const json& entry : *it) {
      const std::optional<TitleId> title = entry.is_string() ? parse_title_id(entry.get<std::string>()) : std::nullopt;
      if (title && std::find(out.rebuild.begin(), out.rebuild.end(), *title) == out.rebuild.end()) out.rebuild.push_back(*title);
    }
  }
  return out;
}

std::string OnlineSettings::to_json() const {
  json doc = {{"name", name},
              {"listed", listed},
              {"region", static_cast<int>(region)},
              {"seats_here", seats_here},
              {"manual_port", manual_port},
              {"manual_address", manual_address},
              {"rebuild", json::array()}};
  for (const TitleId t : rebuild) doc["rebuild"].push_back(std::string(to_string(t)));
  return doc.dump(2, ' ', false, json::error_handler_t::replace) + "\n";
}

}  // namespace mpt::ui
