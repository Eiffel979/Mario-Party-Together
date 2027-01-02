#pragma once

// One PC of a room with its real lobby, over the network simulator or UDP: what the app's room object
// will own. For tests of the online boot (ADR 0015, amendment for #183).

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "../shell/fake_title.h"
#include "mpt/core/ruleset.h"
#include "mpt/core/title_runtime.h"
#include "mpt/net/lobby/lobby.h"
#include "mpt/net/lockstep/zstd_compressor.h"
#include "online_boot.h"
#include "online_game.h"

namespace mpt::test {

inline net::lobby::HostIdentity lobby_identity() {
  net::lobby::HostIdentity h;
  h.app_version = "1.0.0";
  h.core_contract_version = kCoreContractVersion;
  h.platform = "windows-x64";
  h.title = TitleId::mp4;
  h.dump_sha256.fill(0x11);
  h.build_id.fill(0x22);
  h.module_sha256.fill(0x55);
  return h;
}

// FakeAdapter takes only an empty ruleset.
inline std::vector<std::byte> lobby_ruleset() {
  TitledRuleset r;
  r.title = TitleId::mp4;
  const auto encoded = encode_canonical_ruleset(r);
  const auto* text = std::get_if<std::string>(&encoded);
  if (text == nullptr) return {};
  const auto bytes = std::as_bytes(std::span(*text));
  return {bytes.begin(), bytes.end()};
}

struct LobbyPc {
  std::shared_ptr<net::IDatagramSocket> socket;
  std::unique_ptr<net::Endpoint> endpoint;
  net::lockstep::ZstdCompressor compressor;
  std::unique_ptr<net::lobby::HostLobby> host;  // one of the two
  std::unique_ptr<net::lobby::PeerLobby> peer;

  explicit LobbyPc(std::shared_ptr<net::IDatagramSocket> s)
      : socket(std::move(s)), endpoint(std::make_unique<net::Endpoint>(*socket)) {}

  void open_room(const net::crypto::KeyPair& keys, std::uint64_t seed) {
    endpoint->listen(keys);
    net::lobby::HostLobby::Config c;
    c.identity = lobby_identity();
    c.ruleset = lobby_ruleset();
    c.seed = seed;
    c.input_delay = 6;
    c.compressor = &compressor;
    host = std::make_unique<net::lobby::HostLobby>(*endpoint, std::move(c));
  }
  void join(const net::NetAddress& to, const net::crypto::Key32& key, std::uint64_t now_us) {
    const net::ConnectionId conn = endpoint->connect(to, key, now_us);
    const net::lobby::HostIdentity h = lobby_identity();
    net::lobby::Hello hello;
    hello.app_version = h.app_version;
    hello.core_contract_version = h.core_contract_version;
    hello.platform = h.platform;
    hello.title = h.title;
    hello.dump_sha256 = h.dump_sha256;
    hello.build_id = h.build_id;
    hello.module_sha256 = h.module_sha256;
    hello.peer_tag.fill(1);
    peer = std::make_unique<net::lobby::PeerLobby>(*endpoint, conn, std::move(hello), net::lobby::PeerLimits{}, &compressor);
  }

  void tick(std::uint64_t now_us) {
    if (host) host->tick(now_us);
    if (peer) peer->tick(now_us);
  }
  bool in_room() const { return host != nullptr || peer != nullptr; }
  net::lobby::LobbyPhase phase() const { return host ? host->phase() : peer->phase(); }
  std::optional<net::lobby::StartId> attempt() const { return host ? host->attempt() : peer->attempt(); }
  std::optional<net::lobby::PendingStart> pending() const { return host ? host->pendingStart() : peer->pendingStart(); }
  shell::BootAnswer answer(const shell::OnlineBootResult& r, std::uint64_t now_us) {
    return host ? shell::answer_boot(*host, r, now_us) : shell::answer_boot(*peer, r, now_us);
  }

  static SessionConfig config_for(const net::lobby::PendingStart& p) {
    SessionConfig config;
    config.dump = fake_shell_dump();
    config.runtime.seed = p.seed;
    const auto rules = decode_canonical_ruleset({reinterpret_cast<const char*>(p.ruleset.data()), p.ruleset.size()});
    if (const auto* r = std::get_if<TitledRuleset>(&rules)) config.rules = *r;
    return config;
  }

  // After Go: everything the game takes over. The lobby is gone without another tick (item 4).
  shell::OnlineParts hand_over() {
    shell::OnlineParts p;
    const net::lobby::StartedSession s = host ? *host->started() : *peer->started();
    p.resources = socket;
    p.seats = s.seats;
    p.local_pads = s.local_pads;
    p.peers = s.peers;
    p.self = host ? net::lockstep::kHostPeer : *peer->self();
    p.input_delay = s.input_delay;
    p.leftover = host ? host->takeLeftover() : peer->takeLeftover();
    host.reset();
    peer.reset();
    p.endpoint = std::move(endpoint);
    return p;
  }
};

}  // namespace mpt::test
