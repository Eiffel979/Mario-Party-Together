#pragma once

// One request to the room-listing service with the steps around it: finding the service's
// addresses, attesting the second address family, the deadline, and reading the answer.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "mpt/net/rooms/room_client.h"

namespace mpt::net::rooms {

inline constexpr std::uint64_t kSecondUs = 1'000'000;

// "192.0.2.1" or "2001:db8::1", without the port.
std::string formatIp(const NetAddress& a);
nlohmann::json candidatesToJson(const std::vector<Candidate>& candidates);
// The service drops such a candidate (or refuses the request, for a manual one) unless it saw or
// attested an address of this family that vouches for it.
bool needsVouching(const Candidate& c, NetAddress::Family family);

// The service's addresses, looked up when a request has to pick a family. Kept for 5 minutes.
class ServiceContext {
 public:
  explicit ServiceContext(RoomService service);
  void poll(std::uint64_t now_us);

  IHttpClient& http() { return *service_.http; }
  // True once the addresses are known or the lookup has failed. Starts a lookup if needed.
  bool addressesReady(std::uint64_t now_us);
  std::vector<NetAddress> addresses(NetAddress::Family family) const;  // at most 2
  bool allowsLocalAddresses() const { return service_.allow_local_addresses; }
  void forgetAddresses() { found_.reset(); }

 private:
  RoomService service_;
  std::unique_ptr<Resolver> resolver_;
  Resolver::RequestId looking_ = 0;
  std::optional<std::vector<NetAddress>> found_;
  std::uint64_t found_at_us_ = 0;
};

class ApiCall {
 public:
  struct Request {
    std::string method;
    std::string target;
    std::string bearer;
    nlohmann::json body;  // null: none
    std::size_t max_body = kMaxAnswerBytes;
    std::uint64_t timeout_us = 10 * kSecondUs;
    // The families these need are attested, and the request goes out over one of them.
    std::vector<Candidate> candidates;
  };
  struct Answer {
    std::optional<RoomError> error;
    nlohmann::json body;  // null for 204
    // The service could not see the address of some candidate, for now: the family that vouches for
    // it did not work, or attesting it got no answer, which can also mean that the system's HTTP
    // client was still starting. It may have dropped candidates, or, with an error, they kept the
    // whole request back. They are worth offering again later.
    bool offer_again = false;
    NetAddress::Family unseen = NetAddress::Family::ipv4;  // with offer_again and an error: whose
  };

  ApiCall(ServiceContext& context, Request request);
  ~ApiCall();
  ApiCall(const ApiCall&) = delete;
  ApiCall& operator=(const ApiCall&) = delete;

  std::optional<Answer> poll(std::uint64_t now_us);  // the answer, once
  // Whether the request itself is on its way, so that the service may already have acted on it.
  bool sent() const { return step_ == Step::answer; }

 private:
  enum class Step : std::uint8_t { fresh, addresses, attest, answer, done };
  void startAttest();
  void send();
  Answer finish(RoomError::Kind kind);

  ServiceContext& context_;
  Request request_;
  Step step_ = Step::fresh;
  IHttpClient::RequestId running_ = 0;
  std::uint64_t deadline_us_ = 0;
  std::optional<std::uint64_t> attest_deadline_us_;  // of this address; see startAttest()
  bool unattested_ = false;  // the request went out without a token, as attesting got no answer
  std::vector<NetAddress> attest_over_;  // the first is in use, the others are left to try
  // Where to send the request, in order of preference; nullopt lets the system choose. The next one
  // is tried only if the request did not get there.
  std::vector<std::optional<NetAddress>> routes_;
  std::size_t route_ = 0;
};

}  // namespace mpt::net::rooms
