#include "api_call.h"

#include <algorithm>
#include <utility>

namespace mpt::net::rooms {

namespace {

using nlohmann::json;

const char* kindName(CandidateKind kind) {
  switch (kind) {
    case CandidateKind::server_reflexive: return "server_reflexive";
    case CandidateKind::upnp: return "upnp";
    case CandidateKind::manual: return "manual";
    case CandidateKind::lan: return "lan";
  }
  return "manual";
}

// The service drops these candidates (or refuses the request, for a manual one) unless it saw or
// attested their address.
bool needsVouching(const Candidate& c, NetAddress::Family family) {
  return c.address.family == family && c.kind != CandidateKind::lan;
}

bool isCode(const std::string& s) {
  return !s.empty() && s.size() <= 32 &&
         std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || c == '_'; });
}

ApiCall::Answer failed(RoomError::Kind kind) { return {RoomError{kind, {}, {}, 0}, nullptr}; }

ApiCall::Answer read(const HttpResponse& r) {
  if (r.failure == HttpResponse::Failure::unreachable) return failed(RoomError::Kind::unreachable);
  if (r.failure == HttpResponse::Failure::too_large) return failed(RoomError::Kind::bad_answer);
  if (r.status == 204) return {std::nullopt, nullptr};
  json body = json::parse(r.body, nullptr, false);
  const bool ours = body.is_object() && body.contains("api_version") && body["api_version"] == 1;
  if (r.status == 200 || r.status == 201) {
    if (!ours) return failed(RoomError::Kind::bad_answer);
    return {std::nullopt, std::move(body)};
  }
  std::string code;
  if (ours && body.contains("error") && body["error"].is_string()) code = body["error"].get<std::string>();
  // 5xx is the service being down, in its own words or in its host's. A full service is an answer.
  if (r.status >= 500 && code != "service_full") return failed(RoomError::Kind::unreachable);
  if (!isCode(code)) return failed(RoomError::Kind::bad_answer);
  if (code == "address_not_yours") return failed(RoomError::Kind::address_not_yours);
  RoomError e{RoomError::Kind::refused, std::move(code), {}, r.retry_after_s};
  if (body.contains("field") && body["field"].is_string() && isCode(body["field"].get<std::string>())) {
    e.field = body["field"].get<std::string>();
  }
  return {std::move(e), nullptr};
}

}  // namespace

std::string formatIp(const NetAddress& a) {
  std::string s = formatAddress(a);
  s.resize(s.rfind(':'));
  return s.starts_with('[') ? s.substr(1, s.size() - 2) : s;
}

json candidatesToJson(const std::vector<Candidate>& candidates) {
  json out = json::array();
  for (const Candidate& c : candidates) {
    if (c.address.family == NetAddress::Family::sim || c.address.port == 0 || out.size() == kMaxCandidates) continue;
    out.push_back({{"kind", kindName(c.kind)}, {"ip", formatIp(c.address)}, {"port", c.address.port}});
  }
  return out;
}

ServiceContext::ServiceContext(RoomService service) : service_(std::move(service)) {
  if (service_.lookup) resolver_ = std::make_unique<Resolver>(service_.lookup);
}

void ServiceContext::poll(std::uint64_t now_us) {
  if (!resolver_) return;
  for (auto& r : resolver_->poll(now_us)) {
    if (r.id != looking_) continue;
    looking_ = 0;
    found_ = std::move(r.addresses);
    found_at_us_ = now_us;
  }
}

bool ServiceContext::addressesReady(std::uint64_t now_us) {
  if (!resolver_) return true;
  if (found_ && now_us - found_at_us_ < 300 * kSecondUs) return true;
  if (looking_ != 0) return false;
  found_.reset();
  looking_ = resolver_->resolve(service_.address.host, service_.address.port, now_us);
  return looking_ == 0;
}

std::optional<NetAddress> ServiceContext::address(NetAddress::Family family) const {
  if (!found_) return std::nullopt;
  const auto it = std::find_if(found_->begin(), found_->end(), [&](const NetAddress& a) { return a.family == family; });
  return it == found_->end() ? std::nullopt : std::optional(*it);
}

ApiCall::ApiCall(ServiceContext& context, Request request) : context_(context), request_(std::move(request)) {}

ApiCall::~ApiCall() {
  if (running_ != 0) context_.http().cancel(running_);
}

ApiCall::Answer ApiCall::finish(RoomError::Kind kind) {
  if (running_ != 0) context_.http().cancel(std::exchange(running_, 0));
  step_ = Step::done;
  context_.forgetAddresses();  // they may be why
  return failed(kind);
}

void ApiCall::send(const std::vector<std::string>& tokens) {
  if (!tokens.empty()) request_.body["attest_tokens"] = tokens;
  HttpRequest r;
  r.method = request_.method;
  r.target = request_.target;
  r.bearer = request_.bearer;
  if (!request_.body.is_null()) r.body = request_.body.dump(-1, ' ', false, json::error_handler_t::replace);
  r.max_body = request_.max_body;
  r.connect_to = connect_to_;
  running_ = context_.http().start(r);
  step_ = Step::answer;
}

std::optional<ApiCall::Answer> ApiCall::poll(std::uint64_t now_us) {
  if (step_ == Step::done) return std::nullopt;
  const bool v4 = std::any_of(request_.candidates.begin(), request_.candidates.end(),
                              [](const Candidate& c) { return needsVouching(c, NetAddress::Family::ipv4); });
  const bool v6 = std::any_of(request_.candidates.begin(), request_.candidates.end(),
                              [](const Candidate& c) { return needsVouching(c, NetAddress::Family::ipv6); });
  if (step_ == Step::fresh) {
    deadline_us_ = now_us + request_.timeout_us;
    if (v4 || v6) step_ = Step::addresses;
    else send({});
  }
  if (now_us >= deadline_us_) return finish(RoomError::Kind::unreachable);

  if (step_ == Step::addresses) {
    if (!context_.addressesReady(now_us)) return std::nullopt;
    const auto four = context_.address(NetAddress::Family::ipv4);
    const auto six = context_.address(NetAddress::Family::ipv6);
    if (v4 && v6 && four && six) {
      // The request goes out over IPv4, so the service has to see the IPv6 address first.
      HttpRequest r;
      r.method = "POST";
      r.target = "/v1/attest";
      r.max_body = kMaxAnswerBytes;
      r.connect_to = six;
      running_ = context_.http().start(r);
      attest_deadline_us_ = now_us + 4 * kSecondUs;
      connect_to_ = four;
      step_ = Step::attest;
    } else {
      connect_to_ = v4 && four ? four : v6 && six ? six : std::nullopt;
      send({});
    }
  }

  if (step_ == Step::attest) {
    const auto r = context_.http().poll(running_);
    if (!r && now_us < attest_deadline_us_) return std::nullopt;
    if (!r) context_.http().cancel(running_);
    running_ = 0;
    // Without a token a reflexive IPv6 candidate is dropped by the service, and the IPv4 one still
    // works. A manual one is refused, which is right if this player has no way out over IPv6, but
    // not if the service was only too busy to look: then that is the answer.
    std::vector<std::string> tokens;
    if (r) {
      Answer a = read(*r);
      const bool manual = std::any_of(request_.candidates.begin(), request_.candidates.end(), [](const Candidate& c) {
        return c.kind == CandidateKind::manual && c.address.family == NetAddress::Family::ipv6;
      });
      if (manual && a.error && a.error->kind == RoomError::Kind::refused) {
        step_ = Step::done;
        return a;
      }
      if (!a.error && a.body.is_object() && a.body.contains("attest_token") && a.body["attest_token"].is_string()) {
        tokens.push_back(a.body["attest_token"].get<std::string>());
      }
    }
    send(tokens);
  }

  const auto r = context_.http().poll(running_);
  if (!r) return std::nullopt;
  running_ = 0;
  step_ = Step::done;
  Answer a = read(*r);
  if (a.error && a.error->kind == RoomError::Kind::unreachable) context_.forgetAddresses();
  return a;
}

}  // namespace mpt::net::rooms
