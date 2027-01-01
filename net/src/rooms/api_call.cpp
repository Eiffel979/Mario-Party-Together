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

ApiCall::Answer failed(RoomError::Kind kind) { return {RoomError{kind, {}, {}, 0}, nullptr, false}; }

ApiCall::Answer read(const HttpResponse& r) {
  if (r.failure == HttpResponse::Failure::unreachable || r.failure == HttpResponse::Failure::cut_off) {
    return failed(RoomError::Kind::unreachable);
  }
  if (r.failure == HttpResponse::Failure::too_large) return failed(RoomError::Kind::bad_answer);
  if (r.status == 204) return {std::nullopt, nullptr, false};
  json body = json::parse(r.body, nullptr, false);
  const bool ours = body.is_object() && body.contains("api_version") && body["api_version"] == 1;
  if (r.status == 200 || r.status == 201) {
    if (!ours) return failed(RoomError::Kind::bad_answer);
    return {std::nullopt, std::move(body), false};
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
  return {std::move(e), nullptr, false};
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

std::vector<NetAddress> ServiceContext::addresses(NetAddress::Family family) const {
  std::vector<NetAddress> out;
  if (!found_) return out;
  // Not more: one that never answers takes 3 s of a request's 10 s.
  for (const NetAddress& a : *found_) {
    if (a.family == family && out.size() < 2) out.push_back(a);
  }
  return out;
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

// Its 4 s count from the first poll after start(), which only queues the request: where the system's
// HTTP client takes seconds to start, they can run out before anything is sent.
void ApiCall::startAttest() {
  HttpRequest r;
  r.method = "POST";
  r.target = "/v1/attest";
  r.max_body = kMaxAnswerBytes;
  r.connect_to = attest_over_.front();
  running_ = context_.http().start(r);
  attest_deadline_us_.reset();
}

void ApiCall::send() {
  HttpRequest r;
  r.method = request_.method;
  r.target = request_.target;
  r.bearer = request_.bearer;
  if (!request_.body.is_null()) r.body = request_.body.dump(-1, ' ', false, json::error_handler_t::replace);
  r.max_body = request_.max_body;
  r.connect_to = routes_[route_];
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
    if (v4 || v6) {
      step_ = Step::addresses;
    } else {
      routes_ = {std::nullopt};
      send();
    }
  }
  // Attesting has a limit of its own, 4 s for each address.
  if (step_ != Step::attest && now_us >= deadline_us_) return finish(RoomError::Kind::unreachable);

  if (step_ == Step::addresses) {
    if (!context_.addressesReady(now_us)) return std::nullopt;
    const auto four = context_.addresses(NetAddress::Family::ipv4);
    const auto six = context_.addresses(NetAddress::Family::ipv6);
    // First a family that vouches for a candidate. The other one is better than no room at all.
    if (v4 && !four.empty()) {
      routes_.assign(four.begin(), four.end());
      routes_.insert(routes_.end(), six.begin(), six.end());
    } else if (v6 && !six.empty()) {
      routes_.assign(six.begin(), six.end());
      routes_.insert(routes_.end(), four.begin(), four.end());
    }
    routes_.push_back(std::nullopt);
    if (v4 && v6 && !four.empty() && !six.empty()) {
      // The request goes out over IPv4, so the service has to see the IPv6 address first.
      attest_over_ = six;
      startAttest();
      step_ = Step::attest;
      return std::nullopt;
    }
    send();
  }

  if (step_ == Step::attest) {
    const auto r = context_.http().poll(running_);
    // Not from `now_us` of the poll that started it: that poll may have come back late.
    if (!attest_deadline_us_) attest_deadline_us_ = now_us + 4 * kSecondUs;
    if (!r && now_us < *attest_deadline_us_) return std::nullopt;
    if (!r) context_.http().cancel(running_);
    running_ = 0;
    if (r && r->failure == HttpResponse::Failure::unreachable && attest_over_.size() > 1) {
      attest_over_.erase(attest_over_.begin());
      startAttest();
      return std::nullopt;
    }
    std::optional<Answer> a;
    if (r) a = read(*r);
    if (a && !a->error && a->body.is_object() && a->body.contains("attest_token") && a->body["attest_token"].is_string()) {
      request_.body["attest_tokens"] = json::array({a->body["attest_token"]});
    } else if (std::any_of(request_.candidates.begin(), request_.candidates.end(), [](const Candidate& c) {
                 return c.kind == CandidateKind::manual && c.address.family == NetAddress::Family::ipv6;
               })) {
      // Without a token the service refuses a manual IPv6 candidate. That is right if this player has
      // no way out over IPv6. But if the service was too busy to look, that is the answer, and if
      // nobody knows, trying again will tell.
      if (a && a->error && a->error->kind == RoomError::Kind::refused) {
        step_ = Step::done;
        return a;
      }
      if (!r || r->failure != HttpResponse::Failure::unreachable) {
        Answer unknown = finish(RoomError::Kind::unreachable);
        unknown.offer_again = true;
        return unknown;
      }
    }
    // A reflexive one is only dropped, and the IPv4 one still works. If there was no answer, it is
    // worth offering again.
    unattested_ = !a || (a->error && a->error->kind == RoomError::Kind::unreachable);
    // The request gets its whole time from here: two IPv6 addresses that swallow everything and a slow
    // lookup could use it all up.
    deadline_us_ = now_us + request_.timeout_us;
    send();
  }

  const auto r = context_.http().poll(running_);
  if (!r) return std::nullopt;
  running_ = 0;
  if (r->failure == HttpResponse::Failure::unreachable && route_ + 1 < routes_.size()) {
    ++route_;
    send();
    return std::nullopt;
  }
  step_ = Step::done;
  Answer a = read(*r);
  // Over the other family the service could not see the address in question. That says nothing about
  // it, only that the service cannot be reached the way it takes.
  const auto& used = routes_[route_];
  if (route_ > 0 && (!used || used->family != routes_[0]->family)) {
    const bool address = a.error && a.error->kind == RoomError::Kind::address_not_yours;
    if (address) a = failed(RoomError::Kind::unreachable);
    a.offer_again = address || !a.error;
  }
  if (unattested_ && !a.error) a.offer_again = true;
  if (a.error && a.error->kind == RoomError::Kind::unreachable) context_.forgetAddresses();
  return a;
}

}  // namespace mpt::net::rooms
