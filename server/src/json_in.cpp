#include "mpt/server/json_in.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace mpt::server {

namespace {

constexpr std::size_t kMaxDepth = 8;
constexpr std::uint64_t kMaxInteger = (std::uint64_t{1} << 53) - 1;

// Refuses what nlohmann's DOM parser would take but the service does not.
class Checker : public nlohmann::json_sax<nlohmann::json> {
 public:
  bool null() override { return true; }
  bool boolean(bool) override { return true; }
  bool number_integer(number_integer_t v) override { return v >= -static_cast<std::int64_t>(kMaxInteger); }
  bool number_unsigned(number_unsigned_t v) override { return v <= kMaxInteger; }
  bool number_float(number_float_t, const string_t&) override { return false; }
  bool string(string_t&) override { return true; }
  bool binary(binary_t&) override { return false; }
  bool start_object(std::size_t) override { return open(); }
  bool key(string_t& k) override { return keys_.back().insert(k).second; }
  bool end_object() override { return close(); }
  bool start_array(std::size_t) override { return open(); }
  bool end_array() override { return close(); }
  bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override { return false; }

 private:
  bool open() {
    keys_.emplace_back();
    return keys_.size() <= kMaxDepth;
  }
  bool close() {
    keys_.pop_back();
    return true;
  }
  std::vector<std::set<std::string>> keys_;  // one per open container
};

}  // namespace

std::optional<nlohmann::json> parseObject(std::string_view body) {
  // nlohmann skips a byte order mark and takes a NUL byte for the end of the input.
  if (body.starts_with("\xEF\xBB\xBF") || body.find('\0') != std::string_view::npos) return std::nullopt;
  Checker checker;
  if (!nlohmann::json::sax_parse(body, &checker)) return std::nullopt;
  nlohmann::json v = nlohmann::json::parse(body, nullptr, false);
  if (!v.is_object()) return std::nullopt;
  // In place: a json converts to nearly anything, and GCC warns about a plain `return v`.
  return std::optional<nlohmann::json>(std::in_place, std::move(v));
}

}  // namespace mpt::server
