# net/

Owner: `netplay`. Online play for Mario Party Together: transport, handshake, lobby protocol and
lockstep over `Session`. The design is ADR 0015 (`docs/adr/0015-netplay-protocol-and-lockstep.md`).

| Target | Contents | Dependencies |
|---|---|---|
| `mpt::net_sim` | Deterministic network simulator (ADR 0015 §8, P2-32) | none |
| `mpt::net_wire` | Datagram framing, message stream, reassembly, replay window (§2) | none |
| `mpt::net_crypto` | Noise NK handshake and AEAD on libsodium (§1.2) | libsodium (ISC, ADR 0012) |
| `mpt::net_transport` | Handshake on the wire, secure channel, reliable layer, sockets, endpoint (§1, §3.6, §4.4); this PC's addresses and the direct invite | the three above; ws2_32 and iphlpapi on Windows |
| `mpt::net_lobby` | Lobby of host and peer, start, `peer_tag`, automatic button delay (§3.1-3.4) | `mpt::net_transport`, `mpt::net_lockstep`, `mpt::core` |
| `mpt::net_rooms` | Client of the room-listing service (§5) | `mpt::net_transport`; nlohmann-json, libsodium; WinHTTP on Windows |

## Network simulator (`mpt/net/sim/network_sim.h`)
Every netplay test runs on it, in public CI and on the dump lane (O2, O3, O6).

- **Virtual time** in microseconds. The test calls `advanceTo` / `advanceBy`; nothing reads a
  wall clock and nothing runs on another thread.
- **Directed links** with a `LinkProfile`: latency, jitter (triangular, ±`jitter_us`), FIFO or
  not, random loss, Gilbert–Elliott burst loss, reordering by extra delay, duplication, MTU,
  and an optional per-link bottleneck (`bandwidth_bps`, its own tail-drop queue per link).
- **Per-endpoint uplink** (`UplinkProfile`): one send queue shared by all of an endpoint's
  outgoing links, like a home upload, with its own tail-drop limit. A datagram goes through
  the sender's uplink first, then through its link's bottleneck, if any.
- **Outages**: per link, per endpoint, partitions between groups, and `disconnect` /
  `reconnect`. A datagram is lost if its path is down at the moment it is sent or at the
  moment it is due; nothing else counts. An outage that covers a datagram's due time loses it,
  but one that starts and ends while it is in flight does not, so after a short disconnect
  stale datagrams still arrive, as on a real path. `disconnect` also clears the inbox.
- **Reproducible**: each link has its own xoshiro256** PRNG derived from the seed and its
  endpoints, so traffic on one link never changes another unless the two share a capped
  uplink (they then share its send queue), and a seed gives the same trace on
  every platform. `traceHash()` summarizes the deliveries and drops; a test pins one trace.
- **Profiles** for CI, all values per direction: `perfect`, `lan`, `o2` (100 ms RTT, so 50 ms
  each way; "20 ms jitter" means a triangular delay variation of ±20 ms per direction around
  that; 2 % loss, reordering, duplication), `o6` (`o2` at 150 ms RTT, nothing else changed) and
  `bad` (burst loss and a 2 Mbit/s uplink).

Tests: `net_sim_selftest` (`tests/test_network_sim.cpp`, `tests/test_sim_rng.cpp`).

## Transport (P2-31)
Layers, bottom up. None of them reads a clock: callers pass the monotonic time (§3.8).

- **Wire** (`mpt/net/wire/`): the 16-byte outer header and per-type sizes (`packet.h`), the
  decrypted data payload (ack prefix, then messages) with fragment reassembly and the 1024-packet
  replay window (`messages.h`). Every length is checked before it is read.
- **Crypto** (`mpt/net/crypto/noise.h`): `Noise_NK_25519_ChaChaPoly_BLAKE2b`, revision 34.
  Checked against a known-answer vector from an independent Python implementation and the
  published cacophony vector. `tests/data/noise_nk_25519_chachapoly_blake2b.json` holds only
  that suite's entry from cacophony's `vectors/cacophony.txt` at commit `8ee9d41e` (Unlicense,
  public domain), with its source URL inside.
- **Handshake** (`mpt/net/handshake.h`): hs_init, hs_cookie, hs_init with the cookie, then
  hs_resp. The host keeps no state before a valid cookie, and no reply is larger than its
  request. Half-open sessions are capped at 2 per address and 16 in all, evicting the oldest,
  and expire after 5 s. `SecureChannel` seals data packets with nonce = seq and the header as
  associated data.
- **Reliable layer** (`mpt/net/reliable.h`): acks in every packet, reliable ordered messages (a
  256-message window, RTO from ping RTT with backoff, fragments up to 64 KiB), unreliable
  messages with ack tags, a keep-alive at least every 250 ms, and closing on violations or
  10 s of silence.
- **Endpoint** (`mpt/net/endpoint.h`, `mpt/net/socket.h`): one non-blocking UDP socket
  (dual-stack IPv6 where available) or a simulator endpoint. It listens as host, connects as
  joiner, punches holes (every 50 ms for up to 10 s, token-checked, at most 16 at once and 2 per joiner) and passes STUN datagrams to
  the caller. `poll(now)` returns events.

Transport messages (range 0x0001-0x00FF, all unreliable):

| Type | Name | Body |
|---|---|---|
| 0x0001 | Ping | `token u64` (sender's clock) |
| 0x0002 | Pong | the Ping's `token u64` |
| 0x0003 | Close | `reason u8`: 0 normal, 1 malformed, 2 timeout, 3 protocol |

An empty payload (the ack prefix alone) is an ack or a keep-alive.

Tests: `net_wire`, `net_crypto`, `net_transport` (over the simulator and real loopback UDP).

Fuzzing: `fuzz/fuzz_wire.cpp` feeds datagram parsing, the message stream, reassembly, the
replay window, the reliable layer and the direct invite. `net_fuzz_wire_replay` runs it over 200,000 seeded
mutations (plus any corpus paths given) on every compiler. Configure with
`-DMPT_NET_LIBFUZZER=ON` and clang for the libFuzzer build (CI: qa, P2-73).

## Addresses and the direct invite (P2-60)
- **`listLanAddresses()`** (`mpt/net/lan_addresses.h`): this PC's addresses that another PC can use. Only
  interfaces that are up, no loopback, no link-local. A real network card that leads to a router comes
  first, and VPNs and virtual adapters after it. `orderLanAddresses()` is that rule without the system
  call. On Linux "leads to a router" looks at the IPv4 routes only.
- **Direct invite** (`mpt/net/direct_invite.h`): one text of at most 122 characters with a version,
  one or two addresses with a port each, the host's 32-byte key and a checksum. Decoding takes any text, skips what
  pasting leaves behind and accepts only what the encoder writes. The router may have
  opened another port than this PC's, so the public and the LAN address need not have the same one. An
  invite that cannot work gives an empty text.
- Both are personal data: show them on request, and never log them.

Tests: `net_transport`; the decoder is in the fuzz target too.

## Lobby (`mpt/net/lobby/`, P2-34)
`HostLobby` and `PeerLobby` take a room from the first Hello to Go, over one `Endpoint` each. Both are
ticked by their owner and hand the endpoint to the lockstep driver after Go.

- **The host's seats**: `setHostSeats(1-3)`, in the lobby only. One seat stays open or is somebody
  else's, and nobody's ready is cleared.
- **Giving a start up**: `PeerLobby::bootFailed()` also works while the save data is still arriving. The
  host stops sending it. What was already on its way is read past until `StartCancelled`, and the next
  start gets a transfer of its own.
- **Blocked starts**: `HostLobby::blockedStarts(peer)`, counted by `peer_tag` as long as the room lives. A
  start counts for a peer that could not boot, was over the boot limit or dropped out of it, and for each
  peer that was not done when the host called the start off (or kicked that peer), if the host itself had
  booted.
- **Automatic button delay** (§3.4): `autoInputDelay(host.rttSamples(), frame_period_us, chosen)` in
  `auto_delay.h`. The jitter is the 90th percentile of the samples (nearest rank) minus their
  median, so one or two late packets change nothing. The host's own choice of 2 to 15 wins.
- **`peer_tag`** (§3.1): `makePeerTag(secret, host_key)` in `local_secret.h`. `loadLocalSecret(folder)`
  makes the secret once per installation, in `online_secret.bin`. A damaged file means a new secret, and so a
  new tag. The secret is never logged or sent.

Tests: `net_lobby`, `net_sim_fake_lobby*`.

## Room-listing client (`mpt/net/rooms/`, P2-36)
The service itself is in `server/`.

- **`RoomHost`** publishes a room and keeps one events request open, which is also its heartbeat. It hands
  over joiners, sends seat, state and candidate changes with `PATCH`, and publishes again with a new code
  if the service lost the room. While the service is unreachable it retries after 1, 2, 4, 8, then 15 s.
  `close()`, and `open()` with a room still there, remove that room first. For this they wait up to 3 s for
  a publish request that is on its way, so that no room is left behind.
- **`RoomBrowser`** lists rooms, looks invite codes up, joins and reports. `firstDifference` says which
  part of the build keeps this player out of a room.
- Neither blocks nor reads a clock: call `poll(now)` with a monotonic time, on any thread but always the
  same one. Nothing here belongs in game logic.
- Reflexive, UPnP and manual candidates of both address families are attested automatically (R15-22): the
  client looks the service's name up itself and connects to an address of the family it needs. That uses
  a WinHTTP option of Windows 10 21H1; on older versions one family's candidate may be dropped, or refused
  if it is a manual one.
- An address of the service that cannot be reached is followed by the next one: at most two of the family
  that vouches for the candidates, two of the other, then the system's own choice. Over the other family the
  service may drop candidates, and it drops a reflexive or UPnP IPv6 one if attesting it got no answer. A
  published room offers them again: 4 times after 15 s each, then every 2 minutes until that works. If they
  hold the whole request back (the service refuses it because of them, or attesting a manual IPv6 one gets no
  answer), seats and state, or the room itself, are sent without them in the meantime. A join request is not
  repeated: its dropped candidates stay out. Attesting may take 4 s for each of the two IPv6 addresses, and
  does not count towards the 10 s of the request itself. A request
  the service may already have acted on is not repeated this way.
- A manual candidate must be on the player's own public address (for IPv6: in the same /64). If not, the service refuses the request
  and the client says so with `RoomError::Kind::address_not_yours`, or `EvAddressRefused` for a room that is
  already open. That room keeps its old candidates, and other changes still go through.
- Answers are capped at 4 KiB (64 KiB and 50 rooms for the list) and range-checked. The service's own rules
  for candidate addresses (`parseCandidateIp`) and for characters in names (`text.h`) are applied again. A
  bad event is skipped; the others in the same answer count.
- `makeSystemHttpClient` returns `nullptr` on Linux until the Linux track adds libcurl (R15-3).

Tests: `net_rooms` (over a fake HTTP client) and `room_service_client` in `server/` (WinHTTP against the
real server on loopback).
