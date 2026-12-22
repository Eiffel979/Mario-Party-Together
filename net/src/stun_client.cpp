#include "mpt/net/stun_client.h"

#include <algorithm>
#include <utility>

#include "mpt/net/crypto/noise.h"

namespace mpt::net {

namespace stun = wire::stun;

StunClient::StunClient(Send send, Config config) : send_(std::move(send)), config_(config) {
  crypto::requireInitialized();
  if (config_.max_sends == 0) config_.max_sends = 1;
}

void StunClient::transmit(Query& q, std::uint64_t now_us) {
  send_(q.server, q.request);  // best effort, like UDP: a failed send is a lost one
  ++sent_;
  ++q.sends;
  q.last_send_us = now_us;
  q.next_send_us = now_us + q.rto_us;
  q.rto_us *= 2;
}

std::optional<StunClient::QueryId> StunClient::query(const NetAddress& server, std::uint64_t now_us) {
  if (queries_.size() >= kMaxQueries) return std::nullopt;
  stun::TransactionId tid;
  do {
    crypto::randomBytes(tid);
  } while (queries_.contains(tid));
  Query q;
  q.id = next_id_++;
  q.server = server;
  q.request = stun::encodeBindingRequest(tid);
  q.started_us = now_us;
  q.rto_us = config_.initial_rto_us;
  auto& stored = queries_.emplace(tid, std::move(q)).first->second;
  transmit(stored, now_us);
  return stored.id;
}

bool StunClient::onDatagram(const NetAddress& from, std::span<const std::byte> datagram, std::uint64_t now_us) {
  const auto tid = stun::transactionIdOf(datagram);
  if (!tid) return false;
  const auto it = queries_.find(*tid);
  // qa A9: only an answer to one of our requests, from the server it went to.
  if (it == queries_.end() || !(it->second.server == from)) return false;
  const auto r = stun::parseBindingResponse(datagram);
  if (!r) return false;  // malformed: keep waiting for a good answer

  const Query& q = it->second;
  Result res;
  res.id = q.id;
  res.server = q.server;
  res.rtt_us = now_us - q.last_send_us;
  if (!r->success) {
    res.failure = Failure::error_response;
    res.error_code = r->error_code;
  } else if (!r->mapped || r->mapped->port == 0 ||
             (q.server.family != NetAddress::Family::sim && r->mapped->family != q.server.family)) {
    // A mapping of the other family than the request's path cannot be ours (R15-22). Simulator
    // servers (tests) have no IP family of their own.
    res.failure = Failure::no_address;
  } else {
    res.mapped = r->mapped;
  }
  results_.push_back(res);
  queries_.erase(it);
  return true;
}

void StunClient::poll(std::uint64_t now_us) {
  for (auto it = queries_.begin(); it != queries_.end();) {
    Query& q = it->second;
    if (now_us - q.started_us >= config_.timeout_us) {
      Result res;
      res.id = q.id;
      res.server = q.server;
      res.failure = Failure::timeout;
      results_.push_back(res);
      it = queries_.erase(it);
      continue;
    }
    if (q.sends < config_.max_sends && now_us >= q.next_send_us) transmit(q, now_us);
    ++it;
  }
}

std::vector<StunClient::Result> StunClient::takeResults() { return std::exchange(results_, {}); }

// ---- NatProbe ----

namespace {

bool sameIp(const NetAddress& a, const NetAddress& b) { return a.family == b.family && a.ip == b.ip; }

}  // namespace

NatProbe::NatProbe(StunClient::Send send, std::span<const NetAddress> servers, std::uint64_t now_us,
                   StunConfig config)
    : client_(std::move(send), config) {
  std::vector<NetAddress> asked;
  for (const auto& s : servers) {
    if (!asked.empty() && s.family != asked.front().family) continue;
    if (std::find(asked.begin(), asked.end(), s) != asked.end()) continue;
    if (!client_.query(s, now_us)) break;
    asked.push_back(s);
  }
  done_ = asked.empty();
}

void NatProbe::collect() {
  for (const auto& r : client_.takeResults()) {
    if (r.mapped) answers_.emplace_back(r.server, *r.mapped);
  }
  report_.answered = answers_.size();
  if (!answers_.empty()) report_.reflexive = answers_.front().second;

  // A verdict needs two servers with different IPs: a NAT whose mapping depends on the
  // destination address alone looks endpoint-independent to two ports of one server.
  for (std::size_t i = 0; i < answers_.size() && !done_; ++i) {
    for (std::size_t j = i + 1; j < answers_.size(); ++j) {
      if (sameIp(answers_[i].first, answers_[j].first)) continue;
      report_.mapping = answers_[i].second == answers_[j].second ? NatMapping::endpoint_independent
                                                                 : NatMapping::endpoint_dependent;
      done_ = true;
      break;
    }
  }
  // Two ports of one server giving different mappings still prove a dependent mapping.
  if (!done_) {
    for (std::size_t i = 0; i + 1 < answers_.size(); ++i) {
      for (std::size_t j = i + 1; j < answers_.size(); ++j) {
        if (!(answers_[i].second == answers_[j].second)) {
          report_.mapping = NatMapping::endpoint_dependent;
          done_ = true;
        }
      }
    }
  }
  if (client_.waiting() == 0) done_ = true;
}

bool NatProbe::onDatagram(const NetAddress& from, std::span<const std::byte> datagram, std::uint64_t now_us) {
  if (done_) return false;
  const bool ours = client_.onDatagram(from, datagram, now_us);
  if (ours) collect();
  return ours;
}

void NatProbe::poll(std::uint64_t now_us) {
  if (done_) return;
  client_.poll(now_us);
  collect();
}

// ---- StunKeepalive ----

StunKeepalive::StunKeepalive(StunClient::Send send, const NetAddress& server, const NetAddress& mapped,
                             std::uint64_t now_us, std::uint64_t interval_us, StunConfig config)
    : client_(std::move(send), config),
      server_(server),
      mapped_(mapped),
      interval_us_(interval_us),
      next_us_(now_us + interval_us) {}

void StunKeepalive::collect() {
  for (const auto& r : client_.takeResults()) {
    if (!r.mapped) {
      ++misses_;
      continue;
    }
    misses_ = 0;
    if (!(*r.mapped == mapped_)) {
      mapped_ = *r.mapped;
      changed_ = true;
    }
  }
}

bool StunKeepalive::onDatagram(const NetAddress& from, std::span<const std::byte> datagram, std::uint64_t now_us) {
  const bool ours = client_.onDatagram(from, datagram, now_us);
  if (ours) collect();
  return ours;
}

void StunKeepalive::poll(std::uint64_t now_us) {
  client_.poll(now_us);
  collect();
  // One refresh at a time: the next starts an interval after the previous one began.
  if (now_us >= next_us_ && client_.waiting() == 0) {
    client_.query(server_, now_us);
    next_us_ = now_us + interval_us_;
  }
}

bool directPathPossible(const NatSide& a, const NatSide& b) {
  auto open = [](const NatSide& s) { return s.mapping != NatMapping::endpoint_dependent || s.upnp || s.manual_port; };
  return open(a) || open(b);
}

}  // namespace mpt::net
