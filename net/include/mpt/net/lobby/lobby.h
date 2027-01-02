#pragma once

// The lobby over an Endpoint (ADR 0015 §3.1-3.2 and its P2-34 amendment): the host's join checks,
// seats, the ruleset offer, readiness, kick and ban, and the start (StartSession, Ready, Go). It
// ends where lockstep begins: after Go, started() gives the seat table, the peers' connections,
// the seed and the input delay for HostDriver and PeerDriver.
//
// A PC boots its game before Go (amendment for #183). While `starting`, each side:
//   1. takes pendingStart(): the values its Session needs. A peer has one once its media is here;
//   2. boots, while something keeps ticking the lobby;
//   3. calls booted() with that start_id, or bootFailed() (a host: cancelStart()). Both refuse an id
//      whose attempt is over: then the caller drops the Session.
// Go needs every peer's Ready and the host's own booted(). So a lobby ticked by another thread
// during a boot never reaches `started` there.
//
// Save media: the host's image crosses after StartSession as one bulk transfer (ADR 0014 rule 10's
// TransferBegin and TransferChunk, kind = save_media, purpose = lobby_start; P2-34 amendment item 7),
// compressed once and paced like a recovery transfer. The peer checks the header against
// StartSession before it takes any of the body, and the bytes against its SHA-256 after.

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "mpt/core/ruleset.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/lobby/messages.h"
#include "mpt/net/lobby/recent_log.h"
#include "mpt/net/lockstep/core.h"
#include "mpt/net/lockstep/transfer.h"

namespace mpt::net::lobby {

enum class LobbyPhase : std::uint8_t {
  joining,   // peer: Hello sent, no Welcome yet
  lobby,     // seats, offers and readiness change
  starting,  // StartSession sent; waiting for every boot (host), or for media, its boot and Go (peer)
  started,   // Go sent or received: hand over to lockstep
  closed,    // refused, kicked, left or the host went away
};

// What the lobby hands to lockstep (lockstep::HostDriver / PeerDriver).
struct StartedSession {
  lockstep::SeatTable seats{};
  // Each human seat's pad on its own PC (SeatEntry::local_pad), 0 for other seats. It need not
  // follow the seat order: a peer in seat 2 that claims a second seat can get seat 1 with pad 1.
  std::array<std::uint8_t, kMaxPlayers> local_pads{};
  std::map<lockstep::PeerId, ConnectionId> peers;  // host side: every peer's connection
  std::uint64_t seed = 0;
  std::uint8_t input_delay = 0;
  std::vector<std::byte> ruleset;  // canonical bytes (ADR 0016)
  std::optional<std::vector<std::byte>> save_media;  // the image, or nullopt for blank media
  // Peer side: the key the host gave this peer for the session. A returning player puts it in its
  // Hello's rejoin field (amendment item 17). Keep it secret; it is not written anywhere by net/.
  std::optional<RejoinKey> rejoin_key;
};

// What a Session needs to boot for a start attempt. Final from StartSession on.
struct PendingStart {
  StartId start_id = 0;
  std::uint64_t seed = 0;
  std::vector<std::byte> ruleset;                    // canonical bytes (ADR 0016)
  std::optional<std::vector<std::byte>> save_media;  // the image, or nullopt for blank media
};

// STUN answers a lobby keeps for the caller (EvStun: the socket is shared): only those from the
// servers of setStunServers(), so a stranger cannot crowd them out. Past this many, new ones are
// dropped until takeStun().
inline constexpr std::size_t kMaxStunEvents = 64;

// Converts the wire seat table; nullopt unless it is valid.
std::optional<lockstep::SeatTable> toSeatTable(std::span<const SeatEntry> seats);

// The save media's compressed cap: zstd's bound for an incompressible image of the largest size.
inline constexpr std::uint64_t kSaveMediaCompressedCap = kMaxSaveMediaBytes + (kMaxSaveMediaBytes >> 8) + (64ull << 10);
// Whether a peer takes this TransferBegin as the image StartSession `s` announced (item 7): kind
// save_media for lobby_start, frame 0, no title, format, build, module or platform (Hello checked those),
// the announced size and SHA-256, a size within `limits`, and a compressed size within the cap.
bool saveMediaHeaderOk(const lockstep::TransferBegin& h, const StartSession& s, const PeerLimits& limits);

class HostLobby {
 public:
  static constexpr std::uint64_t kHelloTimeoutUs = 5'000'000;
  static constexpr std::size_t kMaxAwaitingHello = 8;
  static constexpr std::size_t kMaxBans = 256;
  static constexpr std::uint64_t kLobbyRefreshUs = 2'000'000;  // pings in LobbyState
  // A Refuse or Kicked is acknowledged before the connection closes, for at most this long: a
  // Close sent at once would overtake it (ReliableLink::close sends only the Close).
  static constexpr std::uint64_t kCloseLingerUs = 2'000'000;
  // How long one PC may take to boot (amendment for #183, item 5): counted from StartSession, or
  // for a peer that gets an image from the tick its last chunk was queued. Then the attempt is
  // cancelled. A cold boot has not been measured yet; the measurement may lower this.
  static constexpr std::uint64_t kBootLimitUs = 120'000'000;
  // At most this many connections linger so; past it the nearest deadline closes at once.
  static constexpr std::size_t kMaxClosing = 16;
  // After Go the lobby still polls when ticked (so Go and Close go out) and keeps what arrives for
  // the driver, up to this many events. The driver should take over at once.
  static constexpr std::size_t kMaxLeftover = 4096;
  // An offer waits while the member's link already holds this much, so a host that changes the
  // ruleset quickly cannot fill a slow member's queue; only the latest offer goes out (item 18).
  static constexpr std::size_t kOfferQueueBudget = 256 * 1024;

  struct Config {
    HostIdentity identity;
    std::optional<std::string> password;  // 1-64 bytes, NFC
    bool ever_listed = false;             // the room was listed publicly: blank media only (R15-21)
    std::uint8_t host_seats = 1;          // 1-3: seats 0..n-1 are the host's, one stays for somebody else
    std::uint8_t input_delay = 2;
    std::uint64_t seed = 0;
    std::vector<std::byte> ruleset;  // the first offer: encode_canonical_ruleset's bytes
    lockstep::ICompressor* compressor = nullptr;  // for save media; not owned. None: blank only
  };

  HostLobby(Endpoint& endpoint, Config config);
  ~HostLobby();  // wipes the RejoinKeys handOff() did not take
  HostLobby(const HostLobby&) = delete;
  HostLobby& operator=(const HostLobby&) = delete;

  void tick(std::uint64_t now_us);

  // Host actions. Each returns false and changes nothing when it does not apply.
  // A new offer: clears every ready. Only bytes that decode_canonical_ruleset takes, for the
  // room's title.
  bool setRuleset(std::span<const std::byte> canonical);
  // host_image if !ever_listed and a compressor is set.
  bool setSaveMedia(std::optional<std::vector<std::byte>> image);
  bool setSeat(std::size_t index, SeatWire kind);  // empty or cpu, for a seat no peer holds
  // The host's own seats in all (P2-60 amendment, items 5 and 6), as ClaimSeats does it for a peer:
  // it gets the first open seats, or gives back the ones it claimed last. At least 1, and one seat
  // stays for somebody else: open, or a peer's. In full or not at all; clears nobody's ready.
  // True if the host has `count` seats now.
  bool setHostSeats(std::uint8_t count);
  bool setInputDelay(std::uint8_t delay);           // 2-15
  bool kick(PeerId peer, bool ban);
  // Every peer lobby-ready: sends StartSession with the next start id. False if it did not, or if
  // the attempt was already cancelled inside the call (a peer's StartSession or media could not
  // be queued, so that peer was dropped).
  bool start();
  bool cancelStart();  // starting: sends StartCancelled, back to the lobby. Also when its own boot failed
  // This PC's game is booted for attempt `id`. Sends Go if every peer is. False if that attempt is
  // over, or it was booted already.
  bool booted(StartId id);
  void close();  // the host leaves the lobby: the room closes
  // The room was listed publicly: from now on blank media only (R15-21). A host_image is
  // dropped (an attempt that sends it is cancelled). It cannot be undone.
  void markListed();

  LobbyPhase phase() const { return phase_; }
  const std::vector<SeatEntry>& seats() const { return seats_; }
  std::vector<PeerId> peers() const;
  bool isReady(PeerId peer) const;
  // Starts of this room that `peer` stopped (P2-60 amendment, item 10), also under earlier peer ids:
  // counted by peer_tag as long as the room lives. One for each start that it could not boot for,
  // was too slow for or dropped out of, and for each that the host called off (or kicked it from)
  // when this PC had booted and that peer had not. 255 means 255 or more.
  std::uint8_t blockedStarts(PeerId peer) const;
  // Each peer's last round trips in microseconds, oldest first, for autoInputDelay(). Empty until
  // the first one is measured.
  std::vector<std::vector<std::uint64_t>> rttSamples() const;
  // The attempt that is starting, if one is.
  std::optional<StartId> attempt() const;
  // The attempt this PC has to boot for: nullopt once booted() took it. Copies the image.
  std::optional<PendingStart> pendingStart() const;
  // While starting: the PCs that have not booted yet, kHostPeer (0) for this one.
  std::vector<PeerId> notLoaded() const;
  // Those of notLoaded() that are still being sent the save data, so they cannot boot yet. This has no
  // time limit: the host sees who it is and can cancel, kick or ban. A peer leaves the list when its last
  // chunk is queued, not when it has arrived; from then on the boot limit counts.
  std::vector<PeerId> receivingMedia() const;
  // Why the latest attempt was cancelled, if a PC could not boot; for the UI. Cleared by start().
  struct StartProblem {
    enum class Kind : std::uint8_t {
      boot_failed,  // the peer sent StartFailed
      too_slow,     // over kBootLimitUs
    };
    StartId start_id = 0;
    Kind kind = Kind::boot_failed;
    std::vector<PeerId> peers;  // whose PC it was; kHostPeer for this one
  };
  const std::optional<StartProblem>& startProblem() const { return start_problem_; }
  std::size_t awaitingHello() const { return awaiting_.size(); }
  std::size_t closingCount() const { return closing_.size(); }
  const Sha256& offerHash() const { return offer_hash_; }
  // Refusals sent, for tests and the host's log.
  // The newest refusals and peer refusals (item 11: bounded; total() counts them all).
  static constexpr std::size_t kMaxRefusalRecords = 32;
  const RecentLog<Refuse, kMaxRefusalRecords>& refusals() const { return refusals_; }
  // Peers that refused a StartSession value (HostRefused), by field.
  const RecentLog<StartField, kMaxRefusalRecords>& peerRefusals() const { return peer_refusals_; }
  const std::optional<StartedSession>& started() const { return started_; }
  // Events polled after Go: hand each to HostDriver::deliver, then tick the driver, not the lobby.
  std::vector<EndpointEvent> takeLeftover() { return std::exchange(leftover_, {}); }
  // The servers this room's STUN requests go to. Until it is called, no answer is kept.
  void setStunServers(std::vector<NetAddress> servers) { stun_servers_ = std::move(servers); }
  // Their datagrams since the last call, in any phase: for StunClient::onDatagram. Take them every
  // tick. The keepalive ends with the lobby: during a game nothing passes these on.
  std::vector<EvStun> takeStun() { return std::exchange(stun_, {}); }

  // After Go, what SessionGate takes over: connections still waiting for Hello (and since when),
  // connections still closing after a refusal (and their deadline), the bans, and each peer's
  // RejoinKey (amendment item 17), which the lobby no longer keeps. The lobby is not ticked after
  // this.
  struct Handoff {
    std::vector<std::pair<ConnectionId, std::uint64_t>> awaiting;
    std::map<ConnectionId, std::uint64_t> closing;
    std::vector<std::pair<PeerTag, NetAddress>> bans;
    std::map<lockstep::PeerId, RejoinKey> keys;
  };
  Handoff handOff();

 private:
  struct Awaiting {
    ConnectionId conn = 0;
    std::uint64_t since_us = 0;
  };
  struct Member {
    ConnectionId conn = 0;
    bool ready = false;
    std::optional<Ready> loaded;  // starting: its Ready
    StartId answered = 0;         // the latest attempt it sent Ready or StartFailed for
    std::uint64_t boot_since_us = 0;  // starting: from when kBootLimitUs counts
    std::optional<lockstep::OutgoingTransfer> media_out;  // starting: the image on its way
    bool offer_due = false;  // the latest offer has not gone out to it yet
    bool state_due = false;  // a LobbyState is due (after any due offer)
  };
  struct Ban {
    PeerTag tag{};
    NetAddress source{};
  };

  void pump(std::uint64_t now_us);
  void handle(const EndpointEvent& e, std::uint64_t now_us);
  void onMessage(ConnectionId conn, const DeliveredMessage& m);
  void onHello(ConnectionId conn, std::span<const std::byte> body);
  void onMemberMessage(PeerId peer, const DeliveredMessage& m);
  void onClaimSeats(PeerId peer, std::uint8_t count);
  bool changeSeats(PeerId holder, std::uint8_t count);  // in full or not at all
  void noteBlocked(PeerId peer);  // this start ends because of `peer`
  bool heldUpBy(const Member& m) const { return host_booted_ && !m.loaded; }
  bool endAttempt();  // StartCancelled, back to the lobby
  void onReady(PeerId peer, const Ready& r);
  void tryGo();
  void checkBootLimit();
  void refuseAndClose(ConnectionId conn, Refuse r);
  void closeAfterSend(ConnectionId conn);
  void finishClosing(std::uint64_t now_us);
  void fault(ConnectionId conn, CloseReason why);
  void dropMember(PeerId peer);
  void clearReady(const std::set<PeerId>& peers);
  void clearAllReady();
  void sendOffer(ConnectionId conn);
  void broadcastState();  // marks the state as due
  void flushLobby();      // sends each member its due offer, then its due state (lobby phase only)
  std::vector<std::byte> stateBody();
  bool send(ConnectionId conn, MsgType t, const std::vector<std::byte>& body);
  std::uint8_t seatCount(PeerId peer) const;
  bool hasEmptySeat() const;
  bool banned(const PeerTag& tag, const NetAddress& from) const;
  Sha256 mediaHash() const;
  void abortStart();
  void pumpMedia();

  Endpoint& endpoint_;
  Config config_;
  LobbyPhase phase_ = LobbyPhase::lobby;
  std::vector<SeatEntry> seats_;
  std::deque<Awaiting> awaiting_;
  std::map<PeerId, Member> members_;
  std::map<ConnectionId, PeerId> by_conn_;
  std::map<ConnectionId, PeerTag> tags_;
  std::map<PeerTag, std::uint8_t> blocked_;  // at most 3 new ones a start
  std::map<lockstep::PeerId, RejoinKey> keys_;  // drawn at Go, moved out by handOff()
  std::uint32_t next_peer_id_ = 1;
  std::vector<std::byte> offer_;
  Sha256 offer_hash_{};
  std::optional<std::vector<std::byte>> media_;
  std::vector<Ban> bans_;
  RecentLog<Refuse, kMaxRefusalRecords> refusals_;
  RecentLog<StartField, kMaxRefusalRecords> peer_refusals_;
  std::optional<StartSession> start_;
  std::uint32_t last_start_id_ = 0;  // the latest StartSession's id; 0 before the first
  bool host_booted_ = false;         // starting: booted() was called for this attempt
  std::uint64_t host_boot_since_us_ = 0;
  std::optional<StartProblem> start_problem_;
  std::uint32_t next_transfer_id_ = 1;
  std::optional<StartedSession> started_;
  std::uint64_t now_us_ = 0;
  std::uint64_t last_refresh_us_ = 0;
  std::vector<EndpointEvent> leftover_;
  std::vector<EvStun> stun_;
  std::vector<NetAddress> stun_servers_;
  std::map<ConnectionId, std::uint64_t> closing_;  // connection -> close deadline
};

class PeerLobby {
 public:
  // Each RulesetOffer is decoded with mpt::decode_canonical_ruleset and never resolved (ADR 0015
  // §3.2 step 5): an offer that does not decode, or is for another title than hello.title, is
  // refused as a host value (field ruleset).
  // `compressor` takes the host's save media; without one a StartSession with host_image is
  // refused (field save_media_mode). Not owned.
  PeerLobby(Endpoint& endpoint, ConnectionId host, Hello hello, PeerLimits limits,
            lockstep::ICompressor* compressor = nullptr);
  ~PeerLobby();  // wipes the RejoinKey it holds
  PeerLobby(const PeerLobby&) = delete;
  PeerLobby& operator=(const PeerLobby&) = delete;

  void tick(std::uint64_t now_us);

  bool setReady(bool ready);           // for the latest offer
  bool claimSeats(std::uint8_t count);  // 1-4 in all
  // This PC's game is booted for attempt `id`: sends Ready. False if that attempt is over, its
  // media is not here yet, or it was answered already.
  bool booted(StartId id);
  // It did not boot, or its player gave the start up: sends StartFailed. The host cancels the attempt,
  // and this peer stays in the room, not ready. Also while the save data is still arriving: what is
  // left of it on the way is dropped. False if that attempt is over or was answered already.
  bool bootFailed(StartId id);
  void leave();

  LobbyPhase phase() const { return phase_; }
  std::optional<PeerId> self() const { return self_; }
  const std::optional<Refuse>& refused() const { return refused_; }        // the host's Refuse
  const std::optional<KickReason>& kicked() const { return kicked_; }
  const std::optional<StartField>& refusedHost() const { return refused_host_; }  // we refused
  std::optional<CloseReason> closeReason() const { return close_reason_; }
  std::optional<ConnectFailure> connectFailed() const { return connect_failed_; }
  const std::optional<LobbyState>& lobbyState() const { return state_; }
  const std::optional<Sha256>& offerHash() const { return offer_hash_; }
  // The latest offer, decoded.
  const std::optional<mpt::TitledRuleset>& offer() const { return offer_ruleset_; }
  // As HostLobby's; a peer's pendingStart() is nullopt until its media is here, and once the
  // attempt is answered.
  std::optional<StartId> attempt() const;
  std::optional<PendingStart> pendingStart() const;
  // False once this attempt is given up.
  bool waitingForMedia() const {
    return phase_ == LobbyPhase::starting && media_wanted_ && !media_ && !boot_failed_;
  }
  const std::optional<StartedSession>& started() const { return started_; }
  // Events polled after Go: hand each to PeerDriver::deliver, then tick the driver, not the lobby.
  std::vector<EndpointEvent> takeLeftover() { return std::exchange(leftover_, {}); }
  // As HostLobby's.
  void setStunServers(std::vector<NetAddress> servers) { stun_servers_ = std::move(servers); }
  std::vector<EvStun> takeStun() { return std::exchange(stun_, {}); }

 private:
  void pump(std::uint64_t now_us);
  void handle(const EndpointEvent& e);
  void onMessage(const DeliveredMessage& m);
  void refuseHost(StartField field);
  void malformed();
  bool canAnswer(StartId id) const;
  void onTransfer(const DeliveredMessage& m);
  bool send(MsgType t, const std::vector<std::byte>& body);

  Endpoint& endpoint_;
  ConnectionId host_;
  Hello hello_;
  PeerLimits limits_;
  lockstep::ICompressor* compressor_ = nullptr;
  std::optional<lockstep::IncomingTransfer> media_in_;
  LobbyPhase phase_ = LobbyPhase::joining;
  bool hello_sent_ = false;
  std::optional<PeerId> self_;
  std::optional<Refuse> refused_;
  std::optional<KickReason> kicked_;
  std::optional<StartField> refused_host_;
  std::optional<CloseReason> close_reason_;
  std::optional<ConnectFailure> connect_failed_;
  std::optional<LobbyState> state_;
  std::vector<std::byte> offer_;
  std::optional<Sha256> offer_hash_;
  std::optional<mpt::TitledRuleset> offer_ruleset_;
  std::optional<StartSession> start_;
  StartId last_start_id_ = 0;  // the highest StartSession id seen
  bool media_wanted_ = false;
  std::optional<RejoinKey> rejoin_key_;  // this start's, from RejoinKey before Go
  bool ready_sent_ = false;              // this attempt's Ready went out
  bool boot_failed_ = false;             // this attempt's StartFailed went out
  std::optional<std::vector<std::byte>> media_;
  std::optional<StartedSession> started_;
  std::vector<EndpointEvent> leftover_;
  std::vector<EvStun> stun_;
  std::vector<NetAddress> stun_servers_;
  std::optional<std::uint64_t> close_at_;  // HostRefused: close once it is acknowledged
  std::uint64_t now_us_ = 0;
};

}  // namespace mpt::net::lobby
