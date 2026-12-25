#include "mpt/server/room_service.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <initializer_list>
#include <iterator>
#include <utility>

#include <nlohmann/json.hpp>
#include <sodium.h>

#include "mpt/server/json_in.h"
#include "mpt/server/names.h"

namespace mpt::server {

using net::Candidate;
using net::CandidateKind;
using net::NetAddress;

namespace {

constexpr std::string_view kCrockford = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr std::size_t kCodeLength = 8;

// A refused field: becomes a 422 in handle().
struct Invalid {
  std::string_view code;
  std::string_view field;
};

struct Route {
  enum class Name : std::uint8_t { publish, list, attest, join, events, patch, close, report, invite };
  Name name = Name::publish;
  std::string_view argument;  // room id or typed invite code
};

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isAlnum(char c) { return isDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isLowerHex(char c) { return isDigit(c) || (c >= 'a' && c <= 'f'); }
char lowerAscii(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

template <typename Pred>
bool allOf(std::string_view s, std::size_t min, std::size_t max, Pred ok) {
  return s.size() >= min && s.size() <= max && std::all_of(s.begin(), s.end(), ok);
}
bool isHex(std::string_view s, std::size_t length) { return allOf(s, length, length, isLowerHex); }
bool isTypedCode(std::string_view s) {
  return allOf(s, 1, 16, [](char c) { return isAlnum(c) || c == '-'; });
}

// "0" or digits without a leading zero, at most `digits` long; -1 otherwise.
std::int64_t decimal(std::string_view s, std::size_t digits) {
  if (!allOf(s, 1, digits, isDigit) || (s.size() > 1 && s[0] == '0')) return -1;
  std::int64_t v = 0;
  std::from_chars(s.data(), s.data() + s.size(), v);
  return v;
}

bool validTitle(std::string_view s) {
  return s.starts_with("mp") && (s == "mp10" || (s.size() == 3 && s[2] >= '1' && s[2] <= '9'));
}
bool validRegion(std::string_view s) {
  constexpr std::array<std::string_view, 6> kRegions = {"eu", "na", "sa", "asia", "oce", "af"};
  return std::find(kRegions.begin(), kRegions.end(), s) != kRegions.end();
}
bool validAppVersion(std::string_view s) {
  return allOf(s, 1, 96, [](char c) { return isAlnum(c) || c == '.' || c == '+' || c == '_' || c == '-'; });
}
bool validPlatform(std::string_view s) {
  return allOf(s, 1, 32, [](char c) { return isDigit(c) || (c >= 'a' && c <= 'z') || c == '_' || c == '-'; });
}
bool validProtocol(std::string_view s) {
  const std::size_t dot = s.find('.');
  if (dot == std::string_view::npos) return false;
  const std::int64_t major = decimal(s.substr(0, dot), 5);
  const std::int64_t minor = decimal(s.substr(dot + 1), 5);
  return major >= 0 && major <= 65535 && minor >= 0 && minor <= 65535;
}
bool validOption(std::string_view s) {
  return allOf(s, 1, 48, [](char c) { return c >= ' ' && c <= '~'; });
}
bool validNat(std::string_view s) {
  return s == "unknown" || s == "endpoint_independent" || s == "endpoint_dependent";
}

constexpr std::array<std::pair<std::string_view, CandidateKind>, 4> kKinds = {{
    {"server_reflexive", CandidateKind::server_reflexive},
    {"upnp", CandidateKind::upnp},
    {"manual", CandidateKind::manual},
    {"lan", CandidateKind::lan},
}};

std::string_view kindName(CandidateKind kind) {
  for (const auto& [name, k] : kKinds) {
    if (k == kind) return name;
  }
  return "manual";
}

NetAddress withoutPort(NetAddress a) {
  a.port = 0;
  a.scope_id = 0;
  return a;
}

// Canonical text without brackets or port (net's formatAddress).
std::string ipText(const NetAddress& a) {
  std::string s = net::formatAddress(withoutPort(a));
  s.resize(s.size() - 2);  // ":0"
  return a.family == NetAddress::Family::ipv6 ? s.substr(1, s.size() - 2) : s;
}

std::optional<NetAddress> parseIp(std::string_view s) {
  // No dotted IPv6 tails, and no IPv4-mapped addresses: one address must have one spelling.
  if (s.find(':') != std::string_view::npos && s.find('.') != std::string_view::npos) return std::nullopt;
  const auto a = net::parseIpLiteral(s);
  if (!a) return std::nullopt;
  if (a->family == NetAddress::Family::ipv6 && a->ip[10] == 0xFF && a->ip[11] == 0xFF &&
      std::all_of(a->ip.begin(), a->ip.begin() + 10, [](std::uint8_t b) { return b == 0; })) {
    return std::nullopt;
  }
  if (a->family == NetAddress::Family::ipv4 && s.find(':') != std::string_view::npos) return std::nullopt;
  return a;
}

// Never a peer: unspecified, multicast, IPv4 broadcast.
bool isUsable(const NetAddress& a) {
  const auto& b = a.ip;
  if (a.family == NetAddress::Family::ipv6) {
    return b[0] != 0xFF && std::any_of(b.begin(), b.end(), [](std::uint8_t x) { return x != 0; });
  }
  const bool broadcast = b[0] == 255 && b[1] == 255 && b[2] == 255 && b[3] == 255;
  return b[0] != 0 && !(b[0] >= 224 && b[0] <= 239) && !broadcast;
}

// Private, link-local or loopback: the only addresses a LAN candidate may name.
bool isLocal(const NetAddress& a) {
  const auto& b = a.ip;
  if (a.family == NetAddress::Family::ipv6) {
    const bool loopback = b[15] == 1 && std::all_of(b.begin(), b.begin() + 15, [](std::uint8_t x) { return x == 0; });
    return (b[0] & 0xFE) == 0xFC || (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) || loopback;
  }
  return b[0] == 10 || b[0] == 127 || (b[0] == 172 && b[1] >= 16 && b[1] <= 31) || (b[0] == 192 && b[1] == 168) ||
         (b[0] == 169 && b[1] == 254);
}

NetAddress sourceOf(const NetAddress& a) { return withoutPort(a.source()); }

template <typename List, typename T>
bool contains(const List& list, const T& v) {
  return std::find(std::begin(list), std::end(list), v) != std::end(list);
}

// Candidates count only for an address the request can speak for, so nobody can point a peer at a
// third party (R15-13, R15-22, P2-36 amendment item 5). A foreign manual one is refused, because the
// player typed it and should learn why; foreign reflexive and UPnP ones are dropped. LAN candidates
// have their own rule. IPv6 is compared by /64: a device sends from changing temporary addresses.
// Throws before the caller has changed anything.
std::vector<Candidate> vouchedOnly(const std::vector<Candidate>& list, const std::vector<NetAddress>& seen) {
  const auto own = [&](const NetAddress& a) {
    return std::any_of(seen.begin(), seen.end(), [&](const NetAddress& s) { return sourceOf(s) == sourceOf(a); });
  };
  std::vector<Candidate> out;
  for (const Candidate& c : list) {
    if (c.kind == CandidateKind::lan || own(c.address)) {
      out.push_back(c);
    } else if (c.kind == CandidateKind::manual) {
      throw Invalid{"address_not_yours", "candidates"};
    }
  }
  return out;
}

// §4.3: a side whose NAT gives every peer another port, with nothing open by UPnP or by hand.
bool isClosed(std::string_view nat, const std::vector<Candidate>& list) {
  return nat == "endpoint_dependent" && std::none_of(list.begin(), list.end(), [](const Candidate& c) {
           return c.kind == CandidateKind::upnp || c.kind == CandidateKind::manual;
         });
}

nlohmann::json candidatesJson(const std::vector<Candidate>& list, bool same_network) {
  auto out = nlohmann::json::array();
  for (const Candidate& c : list) {
    if (c.kind == CandidateKind::lan && !same_network) continue;
    out.push_back({{"kind", kindName(c.kind)}, {"ip", ipText(c.address)}, {"port", c.address.port}});
  }
  return out;
}

bool equalSecret(std::string_view a, std::string_view b) {
  return a.size() == b.size() && sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string hexOf(std::span<const std::uint8_t> bytes) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  for (std::uint8_t b : bytes) {
    out += kDigits[b >> 4];
    out += kDigits[b & 15];
  }
  return out;
}

ApiResponse okResponse(int status, nlohmann::json body) {
  body["api_version"] = kApiVersion;
  return {status, body.dump(), 0, ApiResponse::Wait::none};
}

ApiResponse noContent() { return {204, {}, 0, ApiResponse::Wait::none}; }

std::variant<Route, ApiResponse> route(std::string_view method, std::string_view path) {
  using Name = Route::Name;
  std::array<std::pair<std::string_view, Route>, 2> at{};
  constexpr std::string_view kRoom = "/v1/rooms/";
  constexpr std::string_view kInvite = "/v1/invites/";
  if (path == "/v1/rooms") {
    at = {{{"POST", {Name::publish, {}}}, {"GET", {Name::list, {}}}}};
  } else if (path == "/v1/attest") {
    at[0] = {"POST", {Name::attest, {}}};
  } else if (path == "/v1/join") {
    at[0] = {"POST", {Name::join, {}}};
  } else if (path.starts_with(kInvite) && isTypedCode(path.substr(kInvite.size()))) {
    at[0] = {"GET", {Name::invite, path.substr(kInvite.size())}};
  } else if (path.starts_with(kRoom) && isHex(path.substr(kRoom.size(), 32), 32)) {
    const std::string_view id = path.substr(kRoom.size(), 32);
    const std::string_view rest = path.substr(kRoom.size() + 32);
    if (rest.empty()) {
      at = {{{"PATCH", {Name::patch, id}}, {"DELETE", {Name::close, id}}}};
    } else if (rest == "/events") {
      at[0] = {"GET", {Name::events, id}};
    } else if (rest == "/report") {
      at[0] = {"POST", {Name::report, id}};
    }
  }
  if (at[0].first.empty()) return errorResponse(404, "not_found");
  for (const auto& [m, r] : at) {
    if (!m.empty() && m == method) return r;
  }
  return errorResponse(405, "method_not_allowed");
}

// "application/json", optionally with "; charset=utf-8".
bool isJsonType(std::string_view type) {
  std::string t(type);
  std::transform(t.begin(), t.end(), t.begin(), lowerAscii);
  return t == "application/json" || t == "application/json;charset=utf-8" || t == "application/json; charset=utf-8";
}

int hexDigit(char c) {
  if (isDigit(c)) return c - '0';
  const char l = lowerAscii(c);
  return l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;
}

// Query parameters: percent-decoded ASCII, "+" is a plus sign, no repeats, nothing unknown.
std::map<std::string_view, std::string> parameters(std::string_view query,
                                                   std::initializer_list<std::string_view> allowed) {
  std::map<std::string_view, std::string> out;
  if (query.empty()) return out;
  for (std::size_t at = 0; at <= query.size();) {
    const std::size_t end = std::min(query.find('&', at), query.size());
    const std::string_view part = query.substr(at, end - at);
    at = end + 1;
    const std::size_t eq = std::min(part.find('='), part.size());
    const auto known = std::find(allowed.begin(), allowed.end(), part.substr(0, eq));
    if (known == allowed.end()) throw Invalid{"unknown_field", {}};
    if (out.contains(*known)) throw Invalid{"invalid", *known};
    const std::string_view raw = eq < part.size() ? part.substr(eq + 1) : std::string_view{};
    std::string value;
    for (std::size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] != '%') {
        value += raw[i];
        continue;
      }
      const int high = i + 1 < raw.size() ? hexDigit(raw[i + 1]) : -1;
      const int low = i + 2 < raw.size() ? hexDigit(raw[i + 2]) : -1;
      if (high < 0 || high > 7 || low < 0) throw Invalid{"invalid", *known};
      value += static_cast<char>(high * 16 + low);
      i += 2;
    }
    out.emplace(*known, std::move(value));
  }
  return out;
}

}  // namespace

ApiResponse errorResponse(int status, std::string_view code, std::string_view field) {
  nlohmann::json body = {{"error", code}};
  if (!field.empty()) body["field"] = field;
  return okResponse(status, std::move(body));
}

std::optional<ApiResponse> precheck(std::string_view method, std::string_view path, std::string_view query,
                                    std::size_t body_size) {
  if (path.size() + query.size() > kMaxTarget) return errorResponse(414, "uri_too_long");
  const auto r = route(method, path);
  if (const auto* refused = std::get_if<ApiResponse>(&r)) return *refused;
  if (body_size > kMaxBody) return errorResponse(413, "too_large");
  return std::nullopt;
}

std::optional<std::string> normalizeCode(std::string_view typed) {
  std::string out;
  for (char c : typed) {
    if (c == '-') continue;
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    if (c == 'O') c = '0';
    if (c == 'I' || c == 'L') c = '1';
    if (kCrockford.find(c) == std::string_view::npos) return std::nullopt;
    out += c;
  }
  if (out.size() != kCodeLength) return std::nullopt;
  return out;
}

// Reads fields in a fixed order, so both implementations name the same one when several are wrong.
struct RoomService::Fields {
  static void only(const Json& o, std::initializer_list<std::string_view> allowed) {
    for (const auto& [key, value] : o.items()) {
      if (!contains(allowed, std::string_view(key))) throw Invalid{"unknown_field", {}};
    }
  }

  // Null if missing (and for a JSON null).
  static const Json& get(const Json& o, std::string_view key) {
    static const Json kMissing;
    const auto it = o.find(key);
    return it == o.end() ? kMissing : *it;
  }

  template <typename Pred>
  static std::string text(const Json& v, std::string_view field, Pred ok) {
    const auto* s = v.get_ptr<const std::string*>();
    if (s == nullptr || !ok(std::string_view(*s))) throw Invalid{"invalid", field};
    return *s;
  }

  static std::string hex(const Json& v, std::string_view field, std::size_t length) {
    return text(v, field, [length](std::string_view s) { return isHex(s, length); });
  }

  static std::int64_t integer(const Json& v, std::string_view field, std::int64_t min, std::int64_t max) {
    if (!v.is_number_integer()) throw Invalid{"invalid", field};
    const auto n = v.get<std::int64_t>();  // parseObject bounded it
    if (n < min || n > max) throw Invalid{"invalid", field};
    return n;
  }

  // An object with exactly these keys.
  static const Json& object(const Json& v, std::string_view field, std::initializer_list<std::string_view> keys) {
    if (!v.is_object() || v.size() != keys.size() ||
        !std::all_of(keys.begin(), keys.end(), [&](std::string_view k) { return v.contains(k); })) {
      throw Invalid{"invalid", field};
    }
    return v;
  }

  static Seats seats(const Json& v) {
    const Json& o = object(v, "seats", {"total", "humans", "cpus", "free"});
    Seats s;
    s.total = integer(o.at("total"), "seats", 1, 4);
    s.humans = integer(o.at("humans"), "seats", 1, 4);
    s.cpus = integer(o.at("cpus"), "seats", 0, 4);
    s.free = integer(o.at("free"), "seats", 0, 4);
    if (s.humans + s.cpus + s.free != s.total) throw Invalid{"invalid", "seats"};
    return s;
  }

  static std::vector<Candidate> candidates(const Json& v) {
    if (!v.is_array()) throw Invalid{"invalid", "candidates"};
    if (v.size() > net::kMaxCandidates) throw Invalid{"too_many_candidates", {}};
    std::vector<Candidate> out;
    for (const Json& item : v) {
      const Json& o = object(item, "candidates", {"kind", "ip", "port"});
      Candidate c;
      const std::string kind = text(o.at("kind"), "candidates", [](std::string_view s) {
        return std::any_of(kKinds.begin(), kKinds.end(), [s](const auto& k) { return k.first == s; });
      });
      c.kind = std::find_if(kKinds.begin(), kKinds.end(), [&](const auto& k) { return k.first == kind; })->second;
      const auto* written = o.at("ip").get_ptr<const std::string*>();
      const auto ip = written != nullptr ? parseIp(*written) : std::nullopt;
      const std::int64_t port = integer(o.at("port"), "candidates", 1, 65535);
      if (!ip || !isUsable(*ip) || (c.kind == CandidateKind::lan && !isLocal(*ip))) throw Invalid{"invalid", "candidates"};
      c.address = withoutPort(*ip);
      c.address.port = static_cast<std::uint16_t>(port);
      net::addCandidate(out, c);
    }
    return out;
  }

  static std::vector<std::string> attestTokens(const Json& body) {
    const auto it = body.find("attest_tokens");
    if (it == body.end()) return {};
    if (!it->is_array() || it->size() > 2) throw Invalid{"invalid", "attest_tokens"};
    std::vector<std::string> out;
    for (const Json& t : *it) out.push_back(hex(t, "attest_tokens", 64));
    return out;
  }
};

RoomService::RoomService(Random random)
    : random_(std::move(random)), limiter_([this] {
        std::array<std::uint8_t, RateLimiter::kKeyBytes> key{};
        random_(key);
        return RateLimiter(key);
      }()) {}

ApiResponse RoomService::handle(const ApiRequest& r, std::int64_t now_ms) {
  using Name = Route::Name;
  expire(now_ms);
  if (auto early = precheck(r.method, r.path, r.query, r.body.size())) return *std::move(early);
  const Route to = std::get<Route>(route(r.method, r.path));

  std::optional<Scope> scope;
  switch (to.name) {
    case Name::publish: scope = Scope::publish; break;
    case Name::list: scope = Scope::list; break;
    case Name::invite:
    case Name::attest:
    case Name::join: scope = Scope::join; break;
    case Name::report: scope = Scope::report; break;
    case Name::patch: scope = Scope::patch; break;
    case Name::events:
    case Name::close: break;
  }
  if (scope) {
    if (const std::int64_t wait = limiter_.take(*scope, r.source, now_ms); wait > 0) {
      ApiResponse refused = errorResponse(429, "rate_limited");
      refused.retry_after_s = wait;
      return refused;
    }
  }

  const bool wants_body =
      to.name == Name::publish || to.name == Name::join || to.name == Name::patch || to.name == Name::report;
  if (!wants_body && !r.body.empty()) return errorResponse(400, "malformed");
  if (to.name != Name::list && to.name != Name::events && !r.query.empty()) return errorResponse(422, "unknown_field");
  Room* room = nullptr;
  const bool of_host = to.name == Name::events || to.name == Name::patch || to.name == Name::close;
  if (of_host || to.name == Name::report) {
    const auto found = rooms_.find(to.argument);
    if (found == rooms_.end()) return errorResponse(404, "no_such_room");
    room = &found->second;
    if (of_host && !equalSecret(r.authorization, "Bearer " + room->token)) return errorResponse(403, "forbidden");
  }
  Json body;
  if (wants_body) {
    if (!isJsonType(r.content_type)) return errorResponse(415, "unsupported_media_type");
    auto parsed = parseObject(r.body);
    if (!parsed) return errorResponse(400, "malformed");
    body = *std::move(parsed);
  }
  try {
    switch (to.name) {
      case Name::publish: return publish(body, r, now_ms);
      case Name::list: return list(r, now_ms);
      case Name::attest: return attest(r, now_ms);
      case Name::join: return join(body, r, now_ms);
      case Name::invite: return invite(to.argument, now_ms);
      case Name::events: return events(*room, r, now_ms);
      case Name::patch: return patch(*room, body, r);
      case Name::report: return report(*room, body, r);
      case Name::close: break;
    }
  } catch (const Invalid& e) {
    return errorResponse(422, e.code, e.field);
  }
  drop(std::string(to.argument));
  return noContent();
}

void RoomService::expire(std::int64_t now_ms) {
  for (auto it = rooms_.begin(); it != rooms_.end();) {
    Room& room = it->second;
    if (now_ms - room.last_seen >= kTtlMs) {
      codes_.erase(room.code);
      it = rooms_.erase(it);
      continue;
    }
    std::erase_if(room.events, [now_ms](const JoinEvent& e) { return now_ms - e.at >= kEventTtlMs; });
    ++it;
  }
  while (!attestations_.empty() && now_ms - attestations_.front().at >= kAttestTtlMs) {
    attest_by_token_.erase(attestations_.front().token);
    attestations_.pop_front();
  }
  limiter_.prune(now_ms);
}

void RoomService::drop(const std::string& id) {
  const auto it = rooms_.find(id);
  if (it == rooms_.end()) return;
  codes_.erase(it->second.code);
  rooms_.erase(it);
}

std::string RoomService::randomHex(std::size_t bytes) {
  std::array<std::uint8_t, 32> b{};
  const auto used = std::span(b).first(bytes);
  random_(used);
  return hexOf(used);
}

std::string RoomService::freshCode() {
  for (;;) {
    std::array<std::uint8_t, 5> b{};
    random_(b);
    std::uint64_t v = 0;
    for (std::uint8_t x : b) v = (v << 8) | x;
    std::string code;
    for (int shift = 35; shift >= 0; shift -= 5) code += kCrockford[(v >> shift) & 31];
    if (!codes_.contains(code)) return code;
  }
}

std::vector<NetAddress> RoomService::vouched(const ApiRequest& r, const std::vector<std::string>& tokens) const {
  std::vector<NetAddress> out = {withoutPort(r.source)};
  for (const std::string& t : tokens) {
    const auto it = attest_by_token_.find(t);
    if (it != attest_by_token_.end() && !contains(out, it->second->ip)) out.push_back(it->second->ip);
  }
  return out;
}

ApiResponse RoomService::publish(const Json& b, const ApiRequest& r, std::int64_t now_ms) {
  using F = Fields;
  F::only(b, {"name", "visibility", "title", "ruleset_summary", "seats", "app_version", "protocol_version", "platform",
              "dump_sha256", "build_id", "module_sha256", "region", "nat", "host_key", "password", "candidates",
              "attest_tokens"});
  const auto any = [](std::string_view) { return true; };
  Room room;
  const std::string raw_name = F::text(F::get(b, "name"), "name", any);
  room.is_public = F::text(F::get(b, "visibility"), "visibility",
                           [](std::string_view s) { return s == "public" || s == "unlisted"; }) == "public";
  room.title = F::text(F::get(b, "title"), "title", validTitle);
  const Json& summary = F::object(F::get(b, "ruleset_summary"), "ruleset_summary", {"preset", "options"});
  const std::string raw_preset = F::text(summary.at("preset"), "ruleset_summary", any);
  const Json& options = summary.at("options");
  if (!options.is_array() || options.size() > 8) throw Invalid{"invalid", "ruleset_summary"};
  for (const Json& o : options) room.options.push_back(F::text(o, "ruleset_summary", validOption));
  room.seats = F::seats(F::get(b, "seats"));
  room.app_version = F::text(F::get(b, "app_version"), "app_version", validAppVersion);
  room.protocol_version = F::text(F::get(b, "protocol_version"), "protocol_version", validProtocol);
  room.platform = F::text(F::get(b, "platform"), "platform", validPlatform);
  room.dump_sha256 = F::hex(F::get(b, "dump_sha256"), "dump_sha256", 64);
  // The printed form (ADR 0009, ADR 0015's amendment for #189, item 5): "mp4-0123456789abcdef".
  room.build_id = F::text(F::get(b, "build_id"), "build_id", [&](std::string_view s) {
    return s.starts_with(room.title + "-") && isHex(s.substr(room.title.size() + 1), 16);
  });
  room.module_sha256 = F::hex(F::get(b, "module_sha256"), "module_sha256", 64);
  room.region = F::text(F::get(b, "region"), "region", validRegion);
  room.nat = F::text(F::get(b, "nat"), "nat", validNat);
  room.host_key = F::hex(F::get(b, "host_key"), "host_key", 64);
  if (!b.contains("password")) throw Invalid{"invalid", "password"};
  if (!b.at("password").is_null()) {
    const Json& p = F::object(b.at("password"), "password", {"salt", "verifier"});
    room.password = Password{F::hex(p.at("salt"), "password", 32), F::hex(p.at("verifier"), "password", 64)};
  }
  const auto offered = F::candidates(F::get(b, "candidates"));
  const auto tokens = F::attestTokens(b);

  if (room.is_public && std::string_view(room.app_version).ends_with("-dirty")) throw Invalid{"dirty_build", {}};
  const auto name = cleanName(raw_name, 32);
  if (!name || isBlocked(*name)) throw Invalid{"name_rejected", "name"};
  const auto preset = cleanName(raw_preset, 48);
  if (!preset || isBlocked(*preset) || std::any_of(room.options.begin(), room.options.end(), isBlocked)) {
    throw Invalid{"name_rejected", "ruleset_summary"};
  }
  room.name = *name;
  room.preset = *preset;
  room.seen = vouched(r, tokens);
  room.candidates = vouchedOnly(offered, room.seen);
  const NetAddress source = sourceOf(r.source);
  room.publisher = source;
  const auto open = std::count_if(rooms_.begin(), rooms_.end(), [&](const auto& other) {
    const auto& seen = other.second.seen;
    return other.second.publisher == source || std::any_of(seen.begin(), seen.end(), [&](const NetAddress& a) { return sourceOf(a) == source; });
  });
  if (static_cast<std::size_t>(open) >= kMaxRoomsPerSource) return errorResponse(429, "too_many_rooms");
  if (rooms_.size() >= kMaxRooms) return errorResponse(503, "service_full");

  room.id = randomHex(16);
  room.code = freshCode();
  room.token = randomHex(32);
  room.created = now_ms;
  room.last_seen = now_ms;
  Json answer = {{"room_id", room.id},
                 {"invite_code", room.code.substr(0, 4) + "-" + room.code.substr(4)},
                 {"host_token", room.token},
                 {"heartbeat_s", kHeartbeatS},
                 {"ttl_s", kTtlMs / 1000}};
  codes_[room.code] = room.id;
  std::string id = room.id;
  rooms_.insert_or_assign(std::move(id), std::move(room));
  return okResponse(201, std::move(answer));
}

ApiResponse RoomService::events(Room& room, const ApiRequest& r, std::int64_t now_ms) {
  const auto query = parameters(r.query, {"after"});
  const auto given = query.find("after");
  const std::int64_t after = given == query.end() ? 0 : decimal(given->second, 9);
  if (after < 0) throw Invalid{"invalid", "after"};
  if (r.poll == 0) {
    room.last_seen = now_ms;
    ++room.poll;
  } else if (r.poll != room.poll) {  // a newer poll took over
    ApiResponse ended = okResponse(200, {{"events", Json::array()}});
    ended.poll = r.poll;
    return ended;
  }
  std::erase_if(room.events, [after](const JoinEvent& e) { return e.seq <= after; });  // the host has these
  Json list = Json::array();
  for (const JoinEvent& e : room.events) {
    if (list.size() == kEventsPerResponse) break;
    list.push_back({{"seq", e.seq},
                    {"join_id", e.join_id},
                    {"candidates", candidatesJson(e.candidates, true)},
                    {"punch_token", e.punch_token}});
  }
  ApiResponse out = okResponse(200, {{"events", std::move(list)}});
  out.wait = !room.events.empty() ? ApiResponse::Wait::none
             : room.running       ? ApiResponse::Wait::running
                                  : ApiResponse::Wait::lobby;
  out.poll = room.poll;
  return out;
}

ApiResponse RoomService::patch(Room& room, const Json& b, const ApiRequest& r) {
  using F = Fields;
  F::only(b, {"seats", "state", "nat", "candidates", "attest_tokens"});
  if (!b.contains("seats") && !b.contains("state") && !b.contains("nat") && !b.contains("candidates")) {
    throw Invalid{"invalid", "body"};
  }
  const Seats seats = b.contains("seats") ? F::seats(b.at("seats")) : room.seats;
  bool running = room.running;
  if (b.contains("state")) {
    running = F::text(b.at("state"), "state",
                      [](std::string_view s) { return s == "lobby" || s == "running"; }) == "running";
  }
  const std::string nat = b.contains("nat") ? F::text(b.at("nat"), "nat", validNat) : room.nat;
  std::optional<std::vector<Candidate>> offered;
  if (b.contains("candidates")) offered = F::candidates(b.at("candidates"));
  const auto tokens = F::attestTokens(b);
  if (offered) {
    auto seen = vouched(r, tokens);
    room.candidates = vouchedOnly(*offered, seen);
    room.seen = std::move(seen);
  }
  room.seats = seats;
  room.running = running;
  room.nat = nat;
  return noContent();
}

nlohmann::json RoomService::entry(const Room& room, std::int64_t now_ms) const {
  Json e = {{"room_id", room.id},
            {"name", room.name},
            {"title", room.title},
            {"ruleset_summary", {{"preset", room.preset}, {"options", room.options}}},
            {"seats",
             {{"total", room.seats.total}, {"humans", room.seats.humans}, {"cpus", room.seats.cpus}, {"free", room.seats.free}}},
            {"state", room.running ? "running" : "lobby"},
            {"region", room.region},
            {"app_version", room.app_version},
            {"protocol_version", room.protocol_version},
            {"platform", room.platform},
            {"dump_sha256", room.dump_sha256},
            {"build_id", room.build_id},
            {"module_sha256", room.module_sha256},
            {"password_required", room.password.has_value()},
            {"age_s", (now_ms - room.created) / 1000}};
  if (room.password) e["password_salt"] = room.password->salt;
  return e;
}

ApiResponse RoomService::list(const ApiRequest& r, std::int64_t now_ms) {
  const auto q = parameters(r.query, {"title", "region", "app_version"});
  const auto check = [&q](std::string_view key, bool (*ok)(std::string_view)) {
    const auto it = q.find(key);
    if (it != q.end() && !ok(it->second)) throw Invalid{"invalid", key};
  };
  check("title", validTitle);
  check("region", validRegion);
  check("app_version", validAppVersion);
  const auto wanted = [&q](std::string_view key, const std::string& value) {
    const auto it = q.find(key);
    return it == q.end() || it->second == value;
  };
  std::vector<const Room*> matching;
  for (const auto& [id, room] : rooms_) {
    if (room.is_public && !room.hidden && wanted("title", room.title) && wanted("region", room.region) &&
        wanted("app_version", room.app_version)) {
      matching.push_back(&room);
    }
  }
  // Newest first, then by id.
  std::sort(matching.begin(), matching.end(), [](const Room* a, const Room* b) {
    return a->created != b->created ? a->created > b->created : a->id < b->id;
  });
  const std::string head = "{\"api_version\":" + std::to_string(kApiVersion) + ",\"rooms\":[";
  constexpr std::string_view kTail = "],\"truncated\":false}";
  std::string body = head;
  std::size_t listed = 0;
  for (const Room* room : matching) {
    const std::string e = entry(*room, now_ms).dump();
    const std::size_t comma = listed > 0 ? 1 : 0;
    if (listed == kMaxListed || body.size() + comma + e.size() + kTail.size() > kMaxListBytes) break;
    if (comma != 0) body += ',';
    body += e;
    ++listed;
  }
  body += listed < matching.size() ? std::string_view("],\"truncated\":true}") : kTail;
  return {200, std::move(body), 0, ApiResponse::Wait::none};
}

ApiResponse RoomService::invite(std::string_view typed, std::int64_t now_ms) {
  const auto code = normalizeCode(typed);
  const auto found = code ? codes_.find(*code) : codes_.end();
  if (found == codes_.end()) return errorResponse(404, "no_such_room");
  return okResponse(200, entry(rooms_.at(found->second), now_ms));
}

ApiResponse RoomService::attest(const ApiRequest& r, std::int64_t now_ms) {
  if (attestations_.size() >= kMaxAttestations) {
    attest_by_token_.erase(attestations_.front().token);
    attestations_.pop_front();
  }
  const std::string token = randomHex(32);
  attestations_.push_back({token, withoutPort(r.source), now_ms});
  attest_by_token_[token] = std::prev(attestations_.end());
  return okResponse(200, {{"attest_token", token}, {"ttl_s", kAttestTtlMs / 1000}});
}

ApiResponse RoomService::join(const Json& b, const ApiRequest& r, std::int64_t now_ms) {
  using F = Fields;
  F::only(b, {"room_id", "invite_code", "verifier", "nat", "candidates", "attest_tokens"});
  if (b.contains("room_id") == b.contains("invite_code")) throw Invalid{"invalid", "room_id"};
  std::string id;
  if (b.contains("room_id")) {
    id = F::hex(b.at("room_id"), "room_id", 32);
  } else {
    const auto code = normalizeCode(F::text(b.at("invite_code"), "invite_code", isTypedCode));
    if (!code) throw Invalid{"invalid", "invite_code"};
    if (const auto it = codes_.find(*code); it != codes_.end()) id = it->second;
  }
  std::optional<std::string> verifier;
  if (b.contains("verifier")) verifier = F::hex(b.at("verifier"), "verifier", 64);
  const std::string nat = F::text(F::get(b, "nat"), "nat", validNat);
  const auto offered = F::candidates(F::get(b, "candidates"));
  const auto tokens = F::attestTokens(b);

  const auto found = rooms_.find(id);
  if (found == rooms_.end()) return errorResponse(404, "no_such_room");
  Room& room = found->second;
  if (room.password) {
    if (!verifier) return errorResponse(403, "password_required");
    if (!equalSecret(*verifier, room.password->verifier)) return errorResponse(403, "wrong_password");
  }
  const auto seen = vouched(r, tokens);
  auto mine = vouchedOnly(offered, seen);
  const bool same_network = std::any_of(seen.begin(), seen.end(), [&](const NetAddress& a) {
    return std::any_of(room.seen.begin(), room.seen.end(), [&](const NetAddress& h) { return sourceOf(a) == sourceOf(h); });
  });
  if (!same_network) {
    if (isClosed(nat, mine) && isClosed(room.nat, room.candidates)) return errorResponse(409, "nat_blocked");
    std::erase_if(mine, [](const Candidate& c) { return c.kind == CandidateKind::lan; });
  }

  JoinEvent event;
  event.seq = room.next_seq++;
  event.join_id = randomHex(8);
  event.candidates = std::move(mine);
  event.punch_token = randomHex(16);
  event.at = now_ms;
  Json answer = {{"join_id", event.join_id},
                 {"host_key", room.host_key},
                 {"candidates", candidatesJson(room.candidates, same_network)},
                 {"punch_token", event.punch_token}};
  room.events.push_back(std::move(event));
  if (room.events.size() > kMaxPendingEvents) room.events.erase(room.events.begin());
  return okResponse(200, std::move(answer));
}

ApiResponse RoomService::report(Room& room, const Json& b, const ApiRequest& r) {
  Fields::only(b, {"reason"});
  Fields::text(Fields::get(b, "reason"), "reason",
               [](std::string_view s) { return s == "name" || s == "cheating" || s == "other"; });
  if (!room.hidden) {
    room.reporters.insert(limiter_.hash(r.source));
    if (room.reporters.size() >= kReportsToHide) {
      room.hidden = true;
      room.reporters.clear();
    }
  }
  return noContent();
}

}  // namespace mpt::server
