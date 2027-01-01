#include "mpt/net/rooms/room_client.h"

#include <algorithm>
#include <set>
#include <span>
#include <utility>

#include <sodium.h>

#include "api_call.h"
#include "mpt/net/text.h"

namespace mpt::net::rooms {

namespace {

using nlohmann::json;

constexpr std::uint64_t kEventsTimeoutUs = 35 * kSecondUs;  // the service holds a poll for 25 s
constexpr std::uint64_t kEventsSpacingUs = kSecondUs;       // however fast the service answers
constexpr std::uint64_t kPublishSpacingUs = 5 * kSecondUs;  // when the service keeps losing the room
constexpr std::uint64_t kLeaveUs = 3 * kSecondUs;           // for each step of removing a room
constexpr std::uint64_t kOfferAgainUs = 15 * kSecondUs;     // candidates the service may have dropped
constexpr int kQuickOffers = 4;                             // after these, where it may never work:
constexpr std::uint64_t kSlowOfferUs = 120 * kSecondUs;
constexpr std::uint64_t kMaxRetryUs = 15 * kSecondUs;       // well inside the room's 45 s

struct BadAnswer {};

bool isLowerHex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

const json& member(const json& o, const char* key) {
  if (!o.is_object()) throw BadAnswer{};
  const auto it = o.find(key);
  if (it == o.end()) throw BadAnswer{};
  return *it;
}

// Text to show or compare: at most `max` bytes, and only characters the service allows in a room's name
// (§5.4). The parser checked the UTF-8.
std::string text(const json& v, std::size_t max) {
  if (!v.is_string()) throw BadAnswer{};
  std::string s = v.get<std::string>();
  if (s.size() > max) throw BadAnswer{};
  const std::u32string chars = decodeUtf8(s);
  if (std::any_of(chars.begin(), chars.end(), isRefusedCodePoint)) throw BadAnswer{};
  return s;
}

std::string hexText(const json& v, std::size_t length) {
  std::string s = text(v, length);
  if (s.size() != length || !std::all_of(s.begin(), s.end(), isLowerHex)) throw BadAnswer{};
  return s;
}

// XXXX-XXXX in Crockford's base 32 (§5.3).
std::string inviteCode(const json& v) {
  constexpr std::string_view kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
  std::string s = text(v, 9);
  if (s.size() != 9) throw BadAnswer{};
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (i == 4 ? s[i] != '-' : kAlphabet.find(s[i]) == std::string_view::npos) throw BadAnswer{};
  }
  return s;
}

template <std::size_t N>
std::array<std::uint8_t, N> bytes(const json& v) {
  const std::string s = hexText(v, 2 * N);
  const auto digit = [](char c) { return static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10); };
  std::array<std::uint8_t, N> out{};
  for (std::size_t i = 0; i < N; ++i) out[i] = static_cast<std::uint8_t>(digit(s[2 * i]) << 4 | digit(s[2 * i + 1]));
  return out;
}

std::string hex(std::span<const std::uint8_t> data) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  for (const std::uint8_t b : data) {
    out += kDigits[b >> 4];
    out += kDigits[b & 15];
  }
  return out;
}

std::int64_t integer(const json& v, std::int64_t min, std::int64_t max) {
  if (!v.is_number_integer()) throw BadAnswer{};
  if (v.is_number_unsigned() && v.get<std::uint64_t>() > static_cast<std::uint64_t>(max)) throw BadAnswer{};
  const auto n = v.get<std::int64_t>();
  if (n < min || n > max) throw BadAnswer{};
  return n;
}

const json& array(const json& v, std::size_t max) {
  if (!v.is_array() || v.size() > max) throw BadAnswer{};
  return v;
}

// The addresses this player will send to, so the service's rule (P2-36 amendment item 5) is applied
// again here: a bad service must not aim peers at each other's local networks.
std::vector<Candidate> readCandidates(const json& v, const ServiceContext& context) {
  std::vector<Candidate> out;
  for (const json& c : array(v, kMaxCandidates)) {
    const std::string kind = text(member(c, "kind"), 32);
    Candidate one;
    if (kind == "server_reflexive") one.kind = CandidateKind::server_reflexive;
    else if (kind == "upnp") one.kind = CandidateKind::upnp;
    else if (kind == "manual") one.kind = CandidateKind::manual;
    else if (kind == "lan") one.kind = CandidateKind::lan;
    else throw BadAnswer{};
    const auto ip = parseCandidateIp(text(member(c, "ip"), 45));
    if (!ip) throw BadAnswer{};
    if (isLocalAddress(*ip) != (one.kind == CandidateKind::lan) && !context.allowsLocalAddresses()) throw BadAnswer{};
    one.address = *ip;
    one.address.port = static_cast<std::uint16_t>(integer(member(c, "port"), 1, 65535));
    out.push_back(one);
  }
  return out;
}

RoomInfo readRoom(const json& v) {
  RoomInfo r;
  r.room_id = hexText(member(v, "room_id"), 32);
  r.name = text(member(v, "name"), 32 * 4);
  const json& summary = member(v, "ruleset_summary");
  r.preset = text(member(summary, "preset"), 48 * 4);
  for (const json& o : array(member(summary, "options"), 8)) r.options.push_back(text(o, 48));
  r.identity.title = text(member(v, "title"), 8);
  r.identity.app_version = text(member(v, "app_version"), 96);
  r.identity.protocol_version = text(member(v, "protocol_version"), 16);
  r.identity.platform = text(member(v, "platform"), 32);
  r.identity.dump_sha256 = hexText(member(v, "dump_sha256"), 64);
  r.identity.build_id = text(member(v, "build_id"), 32);
  r.identity.module_sha256 = hexText(member(v, "module_sha256"), 64);
  const json& seats = member(v, "seats");
  const auto seat = [&](const char* key) { return static_cast<int>(integer(member(seats, key), 0, 8)); };
  r.seats = {seat("total"), seat("humans"), seat("cpus"), seat("free")};
  r.running = text(member(v, "state"), 16) == "running";
  r.region = text(member(v, "region"), 8);
  const json& locked = member(v, "password_required");
  if (!locked.is_boolean()) throw BadAnswer{};
  if (locked.get<bool>()) r.password_salt = bytes<16>(member(v, "password_salt"));
  r.age_s = static_cast<std::uint32_t>(integer(member(v, "age_s"), 0, 0xFFFFFFFF));
  return r;
}

const char* natName(NatMapping nat) {
  switch (nat) {
    case NatMapping::endpoint_independent: return "endpoint_independent";
    case NatMapping::endpoint_dependent: return "endpoint_dependent";
    case NatMapping::unknown: break;
  }
  return "unknown";
}

json seatsJson(const RoomSeats& s) {
  return {{"total", s.total}, {"humans", s.humans}, {"cpus", s.cpus}, {"free", s.free}};
}

std::string escaped(std::string_view s) {
  constexpr std::string_view kDigits = "0123456789ABCDEF";
  std::string out;
  for (const char c : s) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
      out += c;
    } else {
      const auto b = static_cast<unsigned char>(c);
      out += {'%', kDigits[b >> 4], kDigits[b & 15]};
    }
  }
  return out;
}

RoomError badAnswer() { return {RoomError::Kind::bad_answer, {}, {}, 0}; }

// The wait before attempt number `failures` + 1: 1, 2, 4, 8, then 15 s, or what the service asked for.
std::uint64_t retryDelay(int failures, const RoomError& e) {
  if (e.retry_after_s > 0) return std::min<std::uint64_t>(e.retry_after_s, 3600) * kSecondUs;
  return std::min(kSecondUs << std::min(failures - 1, 4), kMaxRetryUs);
}

}  // namespace

std::optional<IdentityField> firstDifference(const RoomIdentity& mine, const RoomIdentity& room) {
  if (mine.protocol_version != room.protocol_version) return IdentityField::protocol_version;
  if (mine.app_version != room.app_version) return IdentityField::app_version;
  if (mine.platform != room.platform) return IdentityField::platform;
  if (mine.title != room.title) return IdentityField::title;
  if (mine.dump_sha256 != room.dump_sha256) return IdentityField::dump;
  if (mine.build_id != room.build_id) return IdentityField::build_id;
  if (mine.module_sha256 != room.module_sha256) return IdentityField::module;
  return std::nullopt;
}

PasswordVerifier passwordVerifier(const PasswordSalt& salt, std::string_view password) {
  crypto::requireInitialized();
  PasswordVerifier out{};
  crypto_generichash_state state;
  crypto_generichash_init(&state, nullptr, 0, out.size());
  crypto_generichash_update(&state, salt.data(), salt.size());
  crypto_generichash_update(&state, reinterpret_cast<const unsigned char*>(password.data()), password.size());
  crypto_generichash_final(&state, out.data(), out.size());
  crypto::wipe(&state, sizeof state);
  return out;
}

// RoomHost

struct RoomHost::Impl {
  explicit Impl(RoomService service) : context(std::move(service)) {}

  struct Retry {
    int failures = 0;
    std::uint64_t at_us = 0;
    void ok() { *this = {}; }
    void failed(std::uint64_t now_us, const RoomError& e) { at_us = now_us + retryDelay(++failures, e); }
  };
  struct Published {
    std::string id, token;
    std::uint32_t after = 0;
  };
  struct Changes {
    bool seats = false, running = false, reachability = false;
    bool any() const { return seats || running || reachability; }
  };

  ServiceContext context;
  enum class Phase : std::uint8_t { idle, open, closing, closed } phase = Phase::idle;
  RoomDescription room;
  json password;  // null, or the salt and verifier
  RoomSeats seats;
  Reachability reachability;
  Reachability offered, accepted;  // in the request on its way; what the service has
  bool running = false;
  bool was_published = false;
  bool reachable = true;
  std::optional<Published> published;
  Changes changed, sent;
  std::unique_ptr<ApiCall> publishing, listening, patching;
  // The room before this one, on its way out: its publish request if that was not answered yet, then
  // the room. No other room is published until it is gone.
  std::unique_ptr<ApiCall> old_publishing, deleting;
  std::optional<std::uint64_t> old_publishing_until_us;
  std::optional<Published> old;
  Retry publish_retry, events_retry, patch_retry;
  std::optional<std::uint64_t> offer_again_us;  // see ApiCall::Answer::offer_again
  std::set<NetAddress::Family> held_back;  // left out of the next publish request; offered later
  int offers = 0;  // planned for these candidates since they last got through
  std::uint64_t events_started_us = 0, publish_started_us = 0;
  std::vector<RoomHostEvent> out;

  void setReachable(bool now) {
    if (std::exchange(reachable, now) != now) out.push_back(EvServiceReachable{now});
  }

  // Each offer is a PATCH and attests over at most two addresses, which can hold a change of seats
  // back for 8 s. So they become rare if it does not help.
  void offerAgain(std::uint64_t now) { offer_again_us = now + (offers++ < kQuickOffers ? kOfferAgainUs : kSlowOfferUs); }

  // The service no longer has the room: publish it again.
  void lost() {
    published.reset();
    listening.reset();
    patching.reset();
    events_retry.ok();
    patch_retry.ok();
    offer_again_us.reset();
  }

  static Published readPublished(const json& body) {
    return {hexText(member(body, "room_id"), 32), hexText(member(body, "host_token"), 64), 0};
  }

  void publish(std::uint64_t now) {
    if (!publishing) {
      if (now < publish_retry.at_us) return;
      const RoomIdentity& id = room.identity;
      offered = reachability;
      std::erase_if(offered.candidates, [&](const Candidate& c) {
        return std::any_of(held_back.begin(), held_back.end(), [&](auto family) { return needsVouching(c, family); });
      });
      ApiCall::Request r;
      r.method = "POST";
      r.target = "/v1/rooms";
      r.body = {{"name", room.name}, {"visibility", room.listed ? "public" : "unlisted"},
                {"title", id.title}, {"ruleset_summary", {{"preset", room.preset}, {"options", room.options}}},
                {"seats", seatsJson(seats)}, {"app_version", id.app_version},
                {"protocol_version", id.protocol_version}, {"platform", id.platform},
                {"dump_sha256", id.dump_sha256}, {"build_id", id.build_id}, {"module_sha256", id.module_sha256},
                {"region", room.region}, {"nat", natName(reachability.nat)}, {"host_key", hex(room.host_key)},
                {"password", password}, {"candidates", candidatesToJson(offered.candidates)}};
      r.candidates = offered.candidates;
      changed = {false, running, false};  // a new room starts in the lobby
      publishing = std::make_unique<ApiCall>(context, std::move(r));
      publish_started_us = now;
    }
    auto answer = publishing->poll(now);
    if (!answer) return;
    publishing.reset();
    if (answer->error && answer->offer_again && held_back.insert(answer->unseen).second) {
      // Only these candidates are in the way: a room without them, now, is better than none.
      publish_retry.ok();
      return;
    }
    std::optional<RoomError> error = std::move(answer->error);
    if (!error) {
      try {
        old = readPublished(answer->body);  // to be removed, if the rest of the answer is no good
        const std::string code = inviteCode(member(answer->body, "invite_code"));
        published = std::exchange(old, std::nullopt);
        out.push_back(EvPublished{published->id, code});
        accepted = offered;
        if (answer->offer_again || !held_back.empty()) offerAgain(now);
        else offers = 0;
        held_back.clear();
        was_published = true;
        publish_retry.ok();
        setReachable(true);
        return;
      } catch (const BadAnswer&) {
        error = badAnswer();
      }
    }
    if (error->kind == RoomError::Kind::refused || error->kind == RoomError::Kind::address_not_yours) {
      setReachable(true);
      // Publishing again during play: these pass with time. The first time the player should know.
      const bool passes = error->code == "rate_limited" || error->code == "too_many_rooms" || error->code == "service_full";
      if (!was_published || !passes) {
        phase = Phase::idle;
        out.push_back(EvPublishFailed{std::move(*error)});
        return;
      }
    } else {
      setReachable(false);
    }
    publish_retry.failed(now, *error);
  }

  void listen(std::uint64_t now) {
    if (!listening) {
      if (now < events_retry.at_us) return;
      ApiCall::Request r;
      r.method = "GET";
      r.target = "/v1/rooms/" + published->id + "/events?after=" + std::to_string(published->after);
      r.bearer = published->token;
      r.timeout_us = kEventsTimeoutUs;
      listening = std::make_unique<ApiCall>(context, std::move(r));
      events_started_us = now;
    }
    auto answer = listening->poll(now);
    if (!answer) return;
    listening.reset();
    std::optional<RoomError> error = std::move(answer->error);
    if (!error) {
      try {
        std::vector<EvJoiner> joiners;
        std::uint32_t after = published->after;
        for (const json& e : array(member(answer->body, "events"), 16)) {
          // One joiner this app cannot make sense of must not keep the others out.
          try {
            const auto seq = static_cast<std::uint32_t>(integer(member(e, "seq"), 1, 999'999'999));
            if (seq <= after) continue;  // seen before
            after = seq;
            joiners.push_back({hexText(member(e, "join_id"), 16), readCandidates(member(e, "candidates"), context),
                               bytes<16>(member(e, "punch_token"))});
          } catch (const BadAnswer&) {
          }
        }
        published->after = after;
        out.insert(out.end(), joiners.begin(), joiners.end());
        setReachable(true);
        events_retry.ok();
        events_retry.at_us = events_started_us + kEventsSpacingUs;
        return;
      } catch (const BadAnswer&) {
        error = badAnswer();
      }
    }
    if (error->code == "no_such_room" || error->code == "forbidden") {
      lost();
      publish_retry.at_us = publish_started_us + kPublishSpacingUs;
      return;
    }
    if (error->kind != RoomError::Kind::refused) setReachable(false);
    events_retry.failed(now, *error);
  }

  void patch(std::uint64_t now) {
    if (!patching) {
      if (offer_again_us && now >= *offer_again_us) changed.reachability = true;
      if (!changed.any() || now < patch_retry.at_us) return;
      ApiCall::Request r;
      r.method = "PATCH";
      r.target = "/v1/rooms/" + published->id;
      r.bearer = published->token;
      r.body = json::object();
      if (changed.seats) r.body["seats"] = seatsJson(seats);
      if (changed.running) r.body["state"] = running ? "running" : "lobby";
      if (changed.reachability) {
        r.body["nat"] = natName(reachability.nat);
        r.body["candidates"] = candidatesToJson(reachability.candidates);
        r.candidates = reachability.candidates;
        offered = reachability;
        offer_again_us.reset();
      }
      sent = std::exchange(changed, {});
      patching = std::make_unique<ApiCall>(context, std::move(r));
    }
    const auto answer = patching->poll(now);
    if (!answer) return;
    patching.reset();
    if (!answer->error) {
      patch_retry.ok();
      if (sent.reachability) {
        accepted = offered;
        if (answer->offer_again) offerAgain(now);
        else offers = 0;
      }
      return;
    }
    const RoomError& e = *answer->error;
    if (e.kind == RoomError::Kind::address_not_yours) {
      // The service changed nothing at all. The rest is sent again without the candidates, and a
      // room published again later has the ones that worked.
      out.push_back(EvAddressRefused{});
      changed.seats |= sent.seats;
      changed.running |= sent.running;
      if (!changed.reachability) reachability = accepted;
      return;
    }
    if (answer->offer_again) {
      // Only the candidates are in the way: the rest is sent without them, now, and they later.
      changed.seats |= sent.seats;
      changed.running |= sent.running;
      offerAgain(now);
      patch_retry.ok();
      return;
    }
    // Any other refusal would only repeat. The events request notices a lost room.
    if (e.kind == RoomError::Kind::refused && e.code != "rate_limited") return;
    changed.seats |= sent.seats;
    changed.running |= sent.running;
    changed.reachability |= sent.reachability;
    patch_retry.failed(now, e);
  }

  // Lets go of the current room. Its token may still be on its way, and without it nobody can remove
  // the room, which would count against this player's 3 open rooms until it expires.
  void leave() {
    if (publishing && publishing->sent()) {
      old_publishing = std::move(publishing);
      old_publishing_until_us.reset();
    }
    publishing.reset();
    if (published) old = std::move(published);
    lost();
  }

  // Removes the old room from the service, best effort. True once nothing of it is left to do.
  bool removeOld(std::uint64_t now) {
    if (old_publishing) {
      if (!old_publishing_until_us) old_publishing_until_us = now + kLeaveUs;
      const auto answer = old_publishing->poll(now);
      if (!answer && now < *old_publishing_until_us) return false;
      old_publishing.reset();
      if (answer && !answer->error) {
        try {
          old = readPublished(answer->body);
        } catch (const BadAnswer&) {
        }
      }
    }
    if (!old) return true;
    if (!deleting) {
      ApiCall::Request r;
      r.method = "DELETE";
      r.target = "/v1/rooms/" + old->id;
      r.bearer = old->token;
      r.timeout_us = kLeaveUs;  // else it expires by itself
      deleting = std::make_unique<ApiCall>(context, std::move(r));
    }
    if (!deleting->poll(now)) return false;
    deleting.reset();
    old.reset();
    return true;
  }
};

RoomHost::RoomHost(RoomService service) : impl_(std::make_unique<Impl>(std::move(service))) {}
RoomHost::~RoomHost() = default;

void RoomHost::open(RoomDescription room, RoomSeats seats, Reachability reachability) {
  Impl& i = *impl_;
  i.leave();
  i.publish_retry.ok();
  i.was_published = false;
  i.offers = 0;
  i.held_back.clear();
  i.running = false;
  i.password = nullptr;
  if (!room.password.empty()) {
    PasswordSalt salt{};
    crypto::randomBytes(salt);
    i.password = {{"salt", hex(salt)}, {"verifier", hex(passwordVerifier(salt, room.password))}};
    crypto::wipe(room.password.data(), room.password.size());
    room.password.clear();
  }
  i.room = std::move(room);
  i.seats = seats;
  i.reachability = std::move(reachability);
  i.phase = Impl::Phase::open;
}

void RoomHost::setSeats(const RoomSeats& seats) {
  if (impl_->seats == seats) return;
  impl_->seats = seats;
  impl_->changed.seats = true;
}

void RoomHost::setRunning(bool running) {
  if (impl_->running == running) return;
  impl_->running = running;
  impl_->changed.running = true;
}

void RoomHost::setReachability(Reachability reachability) {
  if (impl_->reachability.nat == reachability.nat && impl_->reachability.candidates == reachability.candidates) return;
  impl_->reachability = std::move(reachability);
  impl_->changed.reachability = true;
  impl_->offers = 0;
}

void RoomHost::close() {
  impl_->leave();
  impl_->phase = Impl::Phase::closing;
}

bool RoomHost::closed() const { return impl_->phase == Impl::Phase::closed; }

std::vector<RoomHostEvent> RoomHost::poll(std::uint64_t now_us) {
  Impl& i = *impl_;
  i.context.poll(now_us);
  const bool alone = i.removeOld(now_us);
  if (alone && i.phase == Impl::Phase::closing) i.phase = Impl::Phase::closed;
  if (alone && i.phase == Impl::Phase::open) {
    if (!i.published) i.publish(now_us);
    if (i.published) i.listen(now_us);
    if (i.published) i.patch(now_us);
  }
  return std::exchange(i.out, {});
}

// RoomBrowser

struct RoomBrowser::Impl {
  explicit Impl(RoomService service) : context(std::move(service)) {}

  enum class What : std::uint8_t { list, room, join, report, nothing };
  struct Pending {
    What what = What::nothing;
    std::unique_ptr<ApiCall> call;
    RoomError error;  // What::nothing: refused here, without a request
  };

  ServiceContext context;
  std::map<RequestId, Pending> pending;
  RequestId next_id = 1;

  RequestId add(What what, ApiCall::Request r) {
    pending[next_id] = {what, std::make_unique<ApiCall>(context, std::move(r)), {}};
    return next_id++;
  }

  decltype(Result::value) read(What what, const json& body) const {
    switch (what) {
      case What::list: {
        RoomList list;
        for (const json& r : array(member(body, "rooms"), kMaxListedRooms)) list.rooms.push_back(readRoom(r));
        const json& truncated = member(body, "truncated");
        if (!truncated.is_boolean()) throw BadAnswer{};
        list.truncated = truncated.get<bool>();
        return list;
      }
      case What::room:
        return readRoom(body);
      case What::join:
        return JoinGrant{hexText(member(body, "join_id"), 16), bytes<32>(member(body, "host_key")),
                         readCandidates(member(body, "candidates"), context), bytes<16>(member(body, "punch_token"))};
      case What::report:
      case What::nothing:
        break;
    }
    return ReportSent{};
  }
};

RoomBrowser::RoomBrowser(RoomService service) : impl_(std::make_unique<Impl>(std::move(service))) {}
RoomBrowser::~RoomBrowser() = default;

RoomBrowser::RequestId RoomBrowser::list(const RoomFilter& filter) {
  ApiCall::Request r;
  r.method = "GET";
  r.target = "/v1/rooms";
  char separator = '?';
  const auto add = [&](const char* key, const std::string& value) {
    if (value.empty()) return;
    r.target += std::exchange(separator, '&') + (key + ("=" + escaped(value)));
  };
  add("title", filter.title);
  add("region", filter.region);
  add("app_version", filter.app_version);
  r.max_body = kMaxListBytes;
  return impl_->add(Impl::What::list, std::move(r));
}

RoomBrowser::RequestId RoomBrowser::lookUp(std::string_view invite_code) {
  // The service forgives lower case, a missing hyphen and look-alikes. Spaces go here.
  std::string code;
  for (const char c : invite_code) {
    if (c != ' ') code += c;
  }
  const bool sendable = !code.empty() && code.size() <= 9 && escaped(code) == code;
  if (!sendable) {
    impl_->pending[impl_->next_id] = {Impl::What::nothing, nullptr, {RoomError::Kind::refused, "no_such_room", {}, 0}};
    return impl_->next_id++;
  }
  ApiCall::Request r;
  r.method = "GET";
  r.target = "/v1/invites/" + code;
  return impl_->add(Impl::What::room, std::move(r));
}

RoomBrowser::RequestId RoomBrowser::join(const std::string& room_id, Reachability mine,
                                         std::optional<PasswordVerifier> verifier) {
  ApiCall::Request r;
  r.method = "POST";
  r.target = "/v1/join";
  r.body = {{"room_id", room_id}, {"nat", natName(mine.nat)}, {"candidates", candidatesToJson(mine.candidates)}};
  if (verifier) r.body["verifier"] = hex(*verifier);
  r.candidates = std::move(mine.candidates);
  return impl_->add(Impl::What::join, std::move(r));
}

RoomBrowser::RequestId RoomBrowser::report(const std::string& room_id, ReportReason reason) {
  ApiCall::Request r;
  r.method = "POST";
  r.target = "/v1/rooms/" + escaped(room_id) + "/report";
  r.body = {{"reason", reason == ReportReason::name ? "name" : reason == ReportReason::cheating ? "cheating" : "other"}};
  return impl_->add(Impl::What::report, std::move(r));
}

void RoomBrowser::cancel(RequestId id) { impl_->pending.erase(id); }

std::vector<RoomBrowser::Result> RoomBrowser::poll(std::uint64_t now_us) {
  impl_->context.poll(now_us);
  std::vector<Result> out;
  for (auto it = impl_->pending.begin(); it != impl_->pending.end();) {
    Impl::Pending& p = it->second;
    if (p.call) {
      auto answer = p.call->poll(now_us);
      if (!answer) {
        ++it;
        continue;
      }
      if (answer->error) {
        out.push_back({it->first, std::move(*answer->error)});
      } else {
        try {
          out.push_back({it->first, impl_->read(p.what, answer->body)});
        } catch (const BadAnswer&) {
          out.push_back({it->first, badAnswer()});
        }
      }
    } else {
      out.push_back({it->first, std::move(p.error)});
    }
    it = impl_->pending.erase(it);
  }
  return out;
}

}  // namespace mpt::net::rooms
