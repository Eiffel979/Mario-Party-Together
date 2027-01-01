#pragma once

// The one datagram socket a process uses for STUN, punching, handshakes and sessions
// (ADR 0015 §1.1). UdpSocket is the real one; SimSocket runs over the network simulator.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "mpt/net/address.h"
#include "mpt/net/sim/network_sim.h"

namespace mpt::net {

struct ReceivedDatagram {
  NetAddress from;
  std::vector<std::byte> payload;
};

class IDatagramSocket {
 public:
  virtual ~IDatagramSocket() = default;
  // Best effort, like UDP. Returns false if the datagram could not be handed to the network.
  virtual bool send(const NetAddress& to, std::span<const std::byte> payload) = 0;
  // The next waiting datagram, or nullopt at once if there is none (never blocks).
  virtual std::optional<ReceivedDatagram> receive() = 0;
};

// A non-blocking UDP socket. Bound to IPv6 "any" with dual-stack on (IPv4 peers appear as
// Family::ipv4), or to IPv4 "any" where dual-stack is not available.
class UdpSocket final : public IDatagramSocket {
 public:
  // port 0 lets the OS pick. Returns nullptr and sets `error` if the socket cannot be opened.
  static std::unique_ptr<UdpSocket> open(std::uint16_t port, std::string* error = nullptr);
  // On 127.0.0.1 only, any port: for tests with two processes. Other PCs cannot reach it, so the
  // system's firewall does not ask about it.
  static std::unique_ptr<UdpSocket> openLoopback(std::string* error = nullptr);
  ~UdpSocket() override;
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;

  bool send(const NetAddress& to, std::span<const std::byte> payload) override;
  std::optional<ReceivedDatagram> receive() override;
  std::uint16_t localPort() const { return port_; }
  bool dualStack() const { return dual_stack_; }

 private:
  UdpSocket() = default;
  static std::unique_ptr<UdpSocket> openOn(std::uint16_t port, bool loopback, std::string* error);
  std::uintptr_t handle_ = 0;
  std::uint16_t port_ = 0;
  bool dual_stack_ = false;
  std::vector<std::byte> buffer_;
};

// An endpoint of the network simulator as a socket. Addresses are NetAddress::sim(endpoint).
class SimSocket final : public IDatagramSocket {
 public:
  SimSocket(sim::NetworkSim& net, sim::EndpointId self) : net_(net), self_(self) {}
  bool send(const NetAddress& to, std::span<const std::byte> payload) override;
  std::optional<ReceivedDatagram> receive() override;
  NetAddress address() const { return NetAddress::sim(self_); }

 private:
  sim::NetworkSim& net_;
  sim::EndpointId self_;
};

}  // namespace mpt::net
