# ADR 0015: Netplay protocol, lockstep, room-listing service and NAT traversal

**Status:** Accepted (architect, 2026-12-15) after qa-reviewer's full-tier review and re-check. Rulings R15-1 to R15-25 and the user's decision U-2 are folded in. The values netplay chose last (a 5 s Durable Object check in the lobby, one per request during a session, a 60 s attest token sharing the 20/min join limit) are accepted. The Cloudflare limits marked unverified in §5.5 are measured or settled in P2-36.
Author: netplay, 2026-12-13 (P2-30 for P2-02, `docs/phases/phase-2.md`). Approved by: (pending, architect).

## Context
Phase 2 adds online play for MP4 (`docs/phases/phase-2.md` §1, §3). The rules this ADR has to fit:
- **`Session` is not changed** (ruling R-1). Netplay drives `Session::step()` with complete `InputFrame`s, as the shell does, and never calls the runtime except through `Session` (O8).
- **Host authority** (CLAUDE.md rule 5). The host chooses ruleset, seed, seats and input delay, and its trail is the truth.
- **Determinism** (CLAUDE.md rule 4). Wall-clock time may be used by the network layer (timeouts, RTT), never to decide which frame an input applies to (plan §3.1).
- **Free hosting only, no TURN relay** (user, D-3). **Windows-only exit**, and a peer on another platform is refused until E3c (D-2). **Room names are free text of up to 32 characters with a basic word filter, no chat** (U-1).
- **Privacy** (O10): the server keeps only room metadata and public endpoints, drops them when a room closes, and a peer's address is shown only to peers that join its room.
- **Limits** (ruling R-4): `kMaxPlayers` stays 4, no spectators and no video streaming in Phase 2. The protocol leaves room for both (§3.9).
- **Recovery and rejoin wait for ADR 0014** (G2b, ruling R-3). This ADR defines the detection and the states; ADR 0014 fills in what "recover" sends.
- **License** (ADR 0012 §2): every dependency must be GPL-3.0-compatible and gets a row in ADR 0012's table.

## Decision

### 1. Transport

1. **Our own small UDP transport on the OS socket API** (Winsock 2 on Windows, BSD sockets elsewhere), in `net/`. One UDP socket per process carries everything: STUN, hole punching, the handshake and the session. Using one socket matters: the NAT mapping that STUN discovers and punching opens is the one the session then uses.
2. **Encryption with libsodium** (ISC). The handshake is the **Noise NK** pattern (`Noise_NK_25519_ChaChaPoly_BLAKE2b`, Noise spec rev. 34) built from libsodium primitives (X25519, ChaCha20-Poly1305 IETF, BLAKE2b). It is checked against the published Noise test vectors for that suite. NK means the joiner knows the host's static public key in advance (from the invite code or the join response, §5.3) and the host is authenticated; the joiner is anonymous at the crypto layer.
   - **The host's static key is per room.** A host makes a fresh X25519 key pair when it opens a room and drops it when the room closes. No key is stored on disk or in the repository.
   - **Every datagram after the handshake is encrypted and authenticated.** The cleartext header (§2.1) is the AEAD's associated data. The nonce is the 64-bit packet sequence number, which never repeats per direction and key. A receiver keeps a 1024-packet replay window (as WireGuard and DTLS do) and drops repeats and anything older.
   - **Anti-amplification and state exhaustion.** The host answers a first handshake message from an unknown address with a stateless cookie (a keyed BLAKE2b MAC of the source address and a 2-minute time bucket, key made at room start) and allocates nothing until the joiner echoes it. **A cookie from the current or the previous time bucket is accepted** (R15-13), so a joiner at a bucket boundary is not refused. The joiner's first message is padded so that no reply is larger than the request it answers.
   - **Half-open handshakes are capped** (R15-13): at most 2 per source address and 16 per host at once. A handshake that does not complete within 5 s is dropped. When a cap is full, a new `hs_init` with a valid cookie **evicts the oldest half-open handshake** (of that address for the per-address cap, of the host for the global one), as a SYN cache does, so a flood cannot lock out real joiners (R15-20).
3. **Two delivery classes over one connection**, with acks in every packet (the latest received sequence plus a 32-bit bit field of the ones before it):
   - **Unreliable, newest-wins:** inputs (with redundancy, §3.3), pings.
   - **Reliable, ordered:** control, lobby and handshake messages, checkpoints, and **bulk transfers** (save media now; states under ADR 0014) split into chunks with a sliding window and a send-rate cap.
4. **Datagram size:** at most 1200 bytes of UDP payload. That fits the IPv6 minimum MTU (1280) and the common tunnelled paths, so no path-MTU discovery is needed. Larger messages are fragmented by the reliable layer.
5. **Seams for tests:** the transport talks to an `IDatagramSocket` and an injected monotonic clock. The real socket and `std::chrono::steady_clock` are one implementation; the network simulator (§8) and its virtual clock are the other. Every protocol test in public CI runs on the simulator.

#### Alternatives considered for the transport (license check against GPL-3.0-only, ADR 0012 §2)
| Option | License | Fit | Verdict |
|---|---|---|---|
| **Own UDP layer + libsodium** | ISC (libsodium) | Full control of the parser (fuzzed, O10), one socket for STUN, punching and session, encryption of every byte after the handshake. Costs: we write reliability, fragmentation and the Noise handshake (about 2–3 k lines with tests). | **Chosen.** |
| ENet | MIT | Mature reliability and fragmentation, vcpkg port. No encryption, and no hook to encrypt outgoing datagrams without patching ENet (it calls `enet_socket_send` directly). | Rejected: encryption would need a fork. |
| Valve GameNetworkingSockets | BSD-3-Clause; needs protobuf (BSD-3-Clause) and OpenSSL 3 (Apache-2.0) or libsodium | Encryption, reliability, and P2P through ICE with our own signalling. Heavy build on both CI OSes, owns the socket (STUN, UPnP and punching move inside it), a large parser surface we do not own. | Strongest alternative. Rejected for build weight and parser ownership; revisit if our reliability layer proves costly. |
| yojimbo / netcode | BSD-3-Clause | Built for dedicated servers with connect tokens from a web backend, not for a player host behind NAT. | Rejected. |
| DTLS (OpenSSL or mbedTLS) | Apache-2.0 | Encryption only, certificate handling for ephemeral hosts, no reliability. | Rejected. |
| libjuice (ICE) | MPL-2.0 | Could replace our own punching in P2-37. MPL-2.0 is GPL-3.0-compatible through its secondary-license clause, but it is not on ADR 0012's list. | Not used (architect, R15-1): we have our own STUN and punching (§4). |

### 2. Packet format and versioning
All integers are little-endian, as in ADR 0002 rule 1. `PadState` keeps its 32-byte wire layout.

#### 2.1 Outer datagram
| Field | Size | Notes |
|---|---|---|
| `magic` | 2 | `0x4D 0x54` ("MT"). STUN packets are told apart by RFC 8489's rules (first two bits 0 and the magic cookie `0x2112A442` at offset 4), so they share the socket. |
| `wire_version` | 1 | Version of this outer framing and the crypto suite. Starts at 1. |
| `type` | 1 | `hs_init`, `hs_cookie`, `hs_resp`, `data`, `punch`, `version_refused`. Unknown types are dropped. |
| `conn_id` | 4 | Chosen by the receiver at handshake time; 0 in `hs_init` and `punch`. |
| `seq` | 8 | Per-direction packet number, also the AEAD nonce. |
| body | ≤ 1168 | Encrypted for `data`; handshake payload for `hs_*`. 16 bytes of header, at most 1168 of body and the 16-byte tag make the 1200-byte maximum (R15-8). |
| tag | 16 | Poly1305 tag, for `data` and the Noise messages. |

A datagram shorter than its type's fixed size or longer than 1200 bytes is dropped before any parsing. A `wire_version` the host does not speak gets one `version_refused` (only after a valid cookie, never larger than the request) with the host's version, so the joiner can say "the host runs a different version".

#### 2.2 Inside a `data` packet
`ack u64`, `ack_bits u32`, then messages, each `msg_type u16`, `flags u8` (bit 0 reliable, bit 1 critical, bit 2 fragment), `length u16`, and the body. Reliable messages also carry `rel_seq u16`. A message's `length` must fit in what is left of the packet.

**Fragments (R15-8).** Only reliable messages are fragmented. A fragment carries, before its body, `frag_msg_id u16` (per connection, increasing), `frag_index u16` and `frag_count u16`. Rules:
- `2 ≤ frag_count ≤ 64` and `frag_index < frag_count`; every fragment of one message has the same `msg_type`, `flags` and `frag_count`; the reassembled message is at most 64 KiB (§2.4).
- **At most 4 reassemblies in progress per connection.** A fragment that would start a fifth is a protocol error.
- **Reassembly timeout: 10 s from the last fragment received** for that message (R15-19). The reliable layer resends lost fragments, so a live peer keeps the timer from running out; a timeout closes the connection with its own reason, `timeout`, not `malformed`, because it usually means a dead path rather than a bad peer.
- Any other fragment violation is a protocol error and closes the connection with `malformed`. Either way, buffers are freed at once.
- Bulk transfers (§1.3) are not fragments: they are chunked by the application into pieces that each fit one datagram.

#### 2.3 Versioning rules
- **`wire_version`** changes for any change to §2.1, §2.2 or the crypto suite. No negotiation: both sides must be equal.
- **`protocol_version` (major.minor, u16 each)** covers the message catalogue. It is the first field of `Hello` (§3.1). A different major is a refusal. A peer with a higher minor never sends a message type the other side's minor lacks. An unknown `msg_type` with the critical flag ends the connection with "protocol mismatch"; without it, the message is skipped.
- **Message type numbers are never reused.** Ranges: 0x0001–0x00FF transport, 0x0100–0x01FF handshake and lobby, 0x0200–0x02FF lockstep, 0x0300–0x03FF recovery (ADR 0014), 0x0400–0x04FF reserved for streaming mode (§3.9), 0x0500–0x05FF moderation, 0xF000–0xFFFF debug builds only (refused in release builds).
- `protocol_version` is independent of `kCoreContractVersion`, which is its own handshake field.

#### 2.4 Parser rules (O4, O10)
- A message is decoded from a bounded span. Every length is checked against what is left before it is read. No allocation is sized by a peer's value beyond a per-type cap (lobby messages 4 KiB, a reassembled reliable message 64 KiB, a bulk object at most its declared size, which is itself capped: save media 16 MiB; states are capped by ADR 0014).
- Nothing reaches game state except a complete, validated `InputFrame` from the host (§3.3) and, under ADR 0014, a validated state. Malformed, truncated, replayed or oversized input is dropped and counted, never asserted on.
- A decryption failure is dropped silently and counted. Repeated failures are never answered. *(They are no longer rate-limited per address: see the amendment for #153, item 4.)*
- The parser has a fuzz target in CI (P2-73) over the outer framing, the inner message stream and every message decoder. **Its scope includes the ruleset canonical decoder** (ADR 0016, rules/), because a peer decodes the host's ruleset bytes (R15-9).

### 3. Session protocol

#### 3.1 Handshake (§3.2 of the plan)
After the Noise handshake the joiner sends `Hello`. The host compares each field with its own and answers `Welcome` or `Refuse`.

| `Hello` field | Rule |
|---|---|
| `protocol_version` | Same major (§2.3). |
| `app_version` | Same string. It is the project version plus the full source commit hash, with a `-dirty` suffix for a build from a tree with uncommitted changes (R15-4). **It is stamped at build time** by a custom command that re-reads git on every build, so a commit or an edit after configuring is never missed. A build with no `.git` (for example from a source archive) counts as `-dirty` (R15-11). A `-dirty` build joins and hosts by invite code only (§5.2). |
| `core_contract_version` | Equal to the host's `kCoreContractVersion`. |
| `platform` | OS and architecture, e.g. `windows-x64`. Must equal the host's while `kCrossPlatformNetplay` is false. It stays false until E3c is met; turning it on is an amendment to this ADR (D-2). |
| `title` | The host's `TitleId` (`mp4` in Phase 2). |
| `dump_sha256` | Equal to the host's (`VerifiedDump::sha256`). |
| `build_id` | Equal to the host's module `build_id` (ADR 0009, covering pins, patches, recipe and toolchain). |
| `module_sha256` | Equal to the host's: the SHA-256 of the game module file the app loaded (amendment for #189). |
| `unpinned` | Must be false. An `unpinned` build never joins (ADR 0009). The host refuses to open a room from an `unpinned` build too. |
| `role` | `player` only in Phase 2 (`spectator` is reserved, R-4). |
| `peer_tag` | `BLAKE2b-128(key = local_secret, message = host static key)` (R15-12). `local_secret` is 32 random bytes made once per installation, stored locally and never sent. The tag is stable for one room, so a ban holds if the peer comes back, but tags for two rooms cannot be linked to each other or to the installation. Used only for kick and ban in that room (§6). |
| `room_password` | Present only if the room has one. Sent inside the encrypted channel. |

`Refuse` carries a reason code, the field name, the host's value and the joiner's value, so the UI can say exactly what differs ("Your MP4 build differs from the host's: …"). Reason codes: `protocol`, `app_version`, `core_contract`, `platform`, `title`, `dump`, `build_id`, `module` (amendment for #189), `unpinned`, `ruleset_hash`, `save_media_hash`, `password`, `room_full`, `banned`, `kicked`, `host_ending`, `malformed`, `timeout` (a connection closed by a timeout, §2.2), and from the peer's side `host_values` (§3.2). The UI shows the same checks before a join from the room browser, using the listing's fields (§5.2), so most refusals happen before any connection.

#### 3.2 Lobby and session start
1. `Welcome` gives the joiner a peer id. The host then sends `LobbyState` (seats, who is ready, measured pings, the ruleset summary) whenever it changes.
2. Seats: up to `kMaxPlayers` (4). Each seat is `human(peer id, local pad index)`, `cpu` or `empty`. A peer may hold more than one human seat.
   - **No player names in Phase 2** (R15-14). Seats are shown by label only: "Player 2" and the seat's character. The room name is the only free text in the protocol (§5.4).
3. **Start.** The host sends `StartSession`: the ruleset's canonical bytes and their hash (ADR 0016), the seed (`ResolvedRuleset::seed` and `RuntimeConfig::seed`), the seat table, `input_delay` (§3.4), `checkpoint_interval = 60`, and the save-media mode: `host_image` (size and SHA-256, the bytes follow as a bulk transfer) or `blank`.
   - **Public joins always use `blank`** (R15-9, R15-21). Whether a join is public is decided **by how this peer joined, never by what the host claims**: a peer that joined from the room browser is public and accepts only `blank`; a peer that joined by invite code or direct address is private and may accept `host_image`. The peer knows which it did, so a host cannot talk it into a save image by calling a listed room private. Before a private joiner is ready, the lobby says that the session runs on the host's save, not the joiner's.
4. **Each peer checks the host's values before anything else** (R15-9): `input_delay` within 2–15 (and `SetInputDelay.new_delay` later, R15-17), `checkpoint_interval == 60`, a seat count of at most `kMaxPlayers`, `session_mode == lockstep`, `host_image` only if this peer joined by invite code or direct address (R15-21), and a save-media size within its cap (§2.4). Any other value is refused by the peer with `HostRefused{reason, field}` (reason `host_values`), and the peer leaves. A peer never trusts the host's values for safety, only for game state.
5. Each peer decodes the host's canonical ruleset bytes and checks their hash; it never resolves them, because resolving depends on the installed titles and the host resolves once (ADR 0016 option 5; the bytes arrive as `RulesetOffer`, see the P2-34 amendment, items 3 and 16). It then receives and hashes the save media, and loads it into a session-only store. It answers `Ready{ruleset_hash, save_media_hash}`. A peer whose hashes differ is refused with `ruleset_hash` or `save_media_hash` and never steps a frame (O4).
6. **Save media is never written back** to the joiner's own saves. The session's save writes (`Session::takeSaveMedia`) go to the session store only and are discarded at the end. The host may keep its own writes as it does offline (ADR 0004).
7. When every peer is ready the host sends `Go{start_frame = 0}`. Each peer starts `Session` with the agreed config and the save media.

#### 3.3 Lockstep and input exchange
- **Star topology through the host.** Peers send their own seats' inputs to the host. The host builds each frame's complete `InputFrame` and sends it to every peer as `ConfirmedInputs`. Only host↔peer pairs need a NAT path, and there is one source of truth for inputs. A peer steps frame *f* only when it holds the host's `InputFrame` for *f*; the host steps *f* when it has every human seat's input for *f*.
- **What crosses the wire is `PadState`s**, never anything derived from local state. CPU and empty seats get all-released pads (plan §3.1) whose fields, **`connected` included, equal what the offline shell produces** for that seat type, so an online party and its offline replay step identical `InputFrame`s (R15-14).
- **Redundancy (R15-7):** each `Inputs` and `ConfirmedInputs` message starts at the **oldest frame not yet acknowledged** and carries as many consecutive frames as fit in one datagram (at most 64), so a lost packet costs nothing if the next one arrives. The message holds `first_frame u64`, `frame_count u8` and a seat mask, then per frame and seat either one byte `0` (same as the previous frame **in this message**) or `1` followed by the 32-byte `PadState`. **The first frame of every message is sent in full** (a `1` for every seat), so a message never depends on another message as its delta base and can be decoded alone.
- **Second datagram (R15-18):** when the oldest unacknowledged frames fill the first datagram before reaching the newest frame, the sender adds a second input message in its own datagram that **ends at the newest frame** (and starts as far back as fits). The newest input therefore always leaves at once, even when acknowledgements lag, as with four seats whose pads change every frame at high RTT.
- **P2-33 acceptance check (R15-18):** a `net_sim_fake_*` run at the `o6` profile with 4 human seats whose pads change every frame finishes with every peer's trail equal to the host's, and the share of frames that wait for input is reported and stays under 1 % (as O9).
- **Bounds:** a peer never sends input more than `input_delay + 64` frames ahead of the last confirmed frame; the host drops anything outside that window.
- **Waiting:** when the next confirmed frame is missing, the frame waits; nothing is guessed. Waits are counted apart from frame-time stalls (`--stats`, O9). After 2 s of waiting the overlay says which seat is late.
- **Catch-up (R15-14)** *(narrowed by the amendment for #195: only frames the peer owes are caught up, and time spent waiting is not owed)*: a peer that holds more than one confirmed frame it has not stepped (it fell behind, for example after a stall) steps **up to 2 frames per pacer tick** until it is level, presenting only the last. This changes only when frames are stepped, never their inputs, so determinism is unaffected.

#### 3.4 Input delay
- **A host-fixed session constant**, sent in `StartSession`. A local input sampled at local frame *t* applies to frame *t + D*.
- The host picks *D* from the pings it measured in the lobby: `D = clamp(ceil(worst / frame_period) + 1, 2, 15)`, where `worst` is the largest `median + 2·jitter` of any peer over its last 50 pings, and a peer's `jitter` is its 90th percentile RTT (nearest rank) minus its median (amendment for P2-60, item 16). The lobby shows *D* in frames and milliseconds before the start (O6). The host may override it within 2–15. **Input delay is 2–15 everywhere** (R15-17): the host never picks 1, and peers refuse any other value both in `StartSession` and in `SetInputDelay.new_delay` (`host_values`, §3.2).
- **Changes only at an announced frame.** The host sends `SetInputDelay{new_delay, effective_frame}` with `effective_frame` at least `old_delay + 30` frames after the last frame it confirmed. **`effective_frame` is the first frame the new delay applies to** (R15-14): frame *f* takes the input sampled at local frame *f − D_old* if *f* < `effective_frame`, and *f − D_new* otherwise. From that formula (R15-17): **if *D* grows**, frames from `effective_frame` on take samples that earlier frames already took, so the *D_new − D_old* samples from *effective_frame − D_new* to *effective_frame − 1 − D_old* are each applied twice; **if *D* shrinks**, the *D_old − D_new* samples from *effective_frame − D_old* to *effective_frame − D_new − 1* are never applied and are dropped. Either way the host's `ConfirmedInputs` stays the truth. A peer's own RTT never changes the frame an input applies to.

#### 3.5 Checkpoints and desync detection
- After stepping a frame *f* with `f % 60 == 0`, every peer sends `Checkpoint{frame, stateHash()}` (reliable) to the host, and the host broadcasts its own hash for *f*.
- **Missing checkpoints hold the session back** (R15-14): the host never confirms a frame more than 2 checkpoint intervals (120 frames) past a checkpoint for which any peer's hash has not arrived. Detection can therefore not fall further behind than that, even when a peer's checkpoint messages are lost or delayed.
- **A mismatch is a desync**, detected at the first checkpoint at or after the divergence (at most 60 frames later, O3). The host broadcasts `Desync{frame, host_hash}`, and the session goes to `paused(desync)`.
- **Until ADR 0014 is Accepted** (G2b), the only action after a desync is that the host ends the session cleanly (`ended(desync)`) with its replay saved. ADR 0014 defines what a resync sends (raw state or re-simulation from the host's input log) and when it is allowed.
- **Debug aid:** debug builds may ask a peer for the deep hash of a frame (ADR 0008 §9) through a 0xF0xx message, to bisect a desync.

#### 3.6 Session states, pause and disconnect
```
lobby ─▶ starting (StartSession, media transfer, Ready) ─▶ running ⇄ paused(reason) ─▶ ended(reason)
```
- **Liveness:** every connection sends at least one packet per 250 ms (a keep-alive if there is nothing else). RTT comes from ping/pong on the network layer's clock.
- **Late peer:** nothing for 2 s: the overlay shows "waiting for Player *n*" (seat labels, no names). The session is still `running`; frames wait.
- **Lost peer:** nothing for 10 s, or a clean `Leave`: the host broadcasts `Pause{reason = peer_lost, seat}` and the session is `paused(peer_lost)` for everyone (O6). The host may end the session (`ended(host_ended)`), with its replay saved. Rejoin follows ADR 0014 once it is Accepted (P2-35).
- **Lost host:** nothing from the host for 10 s: the peer goes to `ended(host_lost)`. **No host migration during a session in Phase 2.** If the host leaves the lobby, the room closes.
- **Desync:** §3.5.
- The game's own pause menu is ordinary input and does not change the session state.
- Every transition is a reliable message from the host, applied at a frame boundary.

#### 3.7 Replays and trails
The host records an ordinary ADR 0006 replay from the `ConfirmedInputs` it steps (P2-38), and every peer keeps its own hash trail. This is unchanged by the protocol; the header fields are ADR 0016's.

#### 3.8 Wall-clock rule
The network layer reads a monotonic clock for timeouts, retransmits, pacing and RTT. Nothing it reads from that clock reaches `Session`: the only inputs to `Session` are the host's `InputFrame`s, and the only control is which frame is stepped next.

#### 3.9 Room for later features
- **Spectators** (R-4): `Hello.role = spectator` and a spectator receiving `ConfirmedInputs` without a seat. Not accepted in Phase 2.
- **More than 4 seats:** the seat table carries its own count; any count above `kMaxPlayers` is refused today.
- **Streaming mode** (PLAN §4 fallback): `StartSession.session_mode` is `lockstep = 0`; `stream = 1` and message range 0x0400 are reserved for video/audio frames from the host and inputs only from peers.

### 4. NAT traversal and signalling
1. **Candidates.** Each side gathers: its server-reflexive endpoint from public STUN (RFC 8489 Binding requests from the game socket), a UPnP-IGD mapping if the router offers one (P2-37), and a manually configured public address and port. A LAN candidate is exchanged only when the service sees both sides behind the same public address.
   - **At most 4 candidates per side** (R15-13). The service rejects a request with more (`422`).
   - **The service checks candidates against the request** (R15-13, R15-22): a server-reflexive or UPnP candidate's IP must equal the request's source IP (for IPv6: be in the same /64; changed by the amendment for P2-36), so nobody can point a host's punching at a third party. The check applies only to candidates **of the request's address family**: a request over IPv6 cannot vouch for an IPv4 candidate, nor the reverse. LAN candidates (only used under the same-public-address rule) are exempt. Manual candidates must match too, and a foreign one refuses the request (changed by the amendment for P2-36).
   - **Attesting the other family (R15-22).** A client with candidates of both families first calls `POST /v1/attest` over a route that carries only that family: the hostname `v4.<service host>` has only A records, `v6.<service host>` only AAAA records. The service answers with an `attest_token` (random, valid 60 s, stored with the IP it saw). The publish or join request then carries up to two tokens, and a reflexive candidate of the other family is accepted only if it equals an attested IP (for IPv6: is in the same /64). A candidate that is neither of the request's family nor attested is dropped (not an error). *To verify in P2-36:* whether Cloudflare can serve a hostname with only A (or only AAAA) records for a Worker; if not, the client resolves the service name itself and connects to an address of the wanted family, keeping the hostname for TLS. Which route is used is written into the deploy recipe.
2. **STUN servers** are a configurable list with public defaults (for example Google's and Cloudflare's). They see the player's address; that is unavoidable and stated in the settings text.
3. **NAT type.** A client asks two STUN servers from the same socket. Different mapped ports mean endpoint-dependent mapping ("symmetric"). If both sides are symmetric and neither has UPnP or a manual port, the join is refused before punching with "Both networks block direct connections; forward a port on one side" (D-3: no TURN).
4. **Punching.** The service gives both sides the other's candidates and a random 16-byte `punch_token` (§5.2). Both send `punch` datagrams carrying the token to every candidate every 50 ms for up to 10 s. A `punch` without the right token is ignored. The first candidate that answers is used for the Noise handshake.
5. **No service needed:** a joiner can connect to `address:port` plus the host key fingerprint (the long invite form, §5.3), for manual port-forward and LAN play.

### 5. Room-listing service (`server/`)

#### 5.1 What it is
A small HTTPS JSON API. It never runs a game, never relays game traffic, and holds only soft state: if it restarts, hosts re-publish when their events request (the heartbeat, §5.2) returns `404` and nothing else is lost. The reference implementation is a single C++ process in `server/` (self-hosted, tests and fuzzing). TLS is terminated by the hosting platform or by a reverse proxy in front of it; the process holds no certificate or key in the repository.

#### 5.2 API v1
All paths start with `/v1`. Requests and responses are JSON, at most 4 KiB, validated strictly (unknown fields rejected). Every response carries `api_version`.

| Method and path | Who | Request | Response |
|---|---|---|---|
| `POST /v1/rooms` | host | `name`, `visibility` (`public` or `unlisted`), `title`, `ruleset_summary` (preset name and up to 8 short option strings), `seats` (total, humans, cpus, free), `app_version`, `protocol_version`, `platform`, `dump_sha256`, `build_id`, `module_sha256`, `region` (coarse, chosen by the host: `eu`, `na`, `sa`, `asia`, `oce`, `af`), `host_key` (X25519 public key), `password` (`null` or `{salt, verifier}`), `candidates` (host endpoints) | `room_id`, `invite_code`, `host_token`, `heartbeat_s`, `ttl_s` |
| `GET /v1/rooms/{id}/events?after=n` | host (`host_token`) | long poll, held up to 25 s. **This is also the heartbeat** (R15-15). | join events: `join_id`, joiner `candidates`, `punch_token`; or `404` (re-publish) |
| `PATCH /v1/rooms/{id}` | host (`host_token`) | `seats` | `204`, or `404` |
| `DELETE /v1/rooms/{id}` | host (`host_token`, required, R15-10) | | `204`; `403` without the right token |
| `GET /v1/rooms?title=&region=&app_version=` | anyone | | public rooms: `room_id`, `name`, `title`, `ruleset_summary`, `seats`, `region`, `app_version`, `protocol_version`, `platform`, `dump_sha256`, `build_id`, `module_sha256`, `password_required`, `password_salt` (password rooms only, R15-10), `age_s`. **No addresses.** |
| `GET /v1/invites/{code}` | joiner | | the same fields as one listing entry, for any open room with that code (public or unlisted), including `password_salt` (R15-10). **No addresses.** `404` if no such room. |
| `POST /v1/attest` | anyone, on `v4.` or `v6.` | | `attest_token` (60 s), binding the source IP the service saw (§4.1) |
| `POST /v1/join` | joiner | `room_id` or `invite_code`, `verifier` (if the room has a password), `candidates` | `join_id`, `host_key`, host `candidates`, `punch_token` |
| `POST /v1/rooms/{id}/report` | anyone | `reason` (`name`, `cheating`, `other`) | `204` |

- **`-dirty` builds are never listed** (R15-4): the service refuses `visibility = public` from an `app_version` ending in `-dirty` (`422 dirty_build`), and the client does not offer it. `unlisted` rooms (invite code) are allowed.
- **Heartbeat (R15-15):** the host keeps one events long poll open at all times; there is no separate heartbeat endpoint. Starting an events request refreshes the room. **A room expires when no events request has started for 45 s**, and is deleted at once on `DELETE`. Join events expire after 60 s.
- **Where the long poll waits (R15-23):** in the stateless Worker, never inside the Durable Object. The Worker asks the Durable Object for new events when the request starts and then every 5 s while the room is in the lobby; while a session runs (the host sets `state: running` with `PATCH`), it asks only at the start. The Durable Object answers each check at once and never holds a request open, because a request it holds keeps it active and billed for duration (§5.5). Join latency is at most 5 s in the lobby and 25 s during a session (rejoin, ADR 0014).
- **The room browser refreshes on request or every 30 s while it is open**, not faster, to stay inside the free tier (§5.5).
- **Invite codes** are 8 Crockford base32 characters (`ABCD-EFGH`), random, valid while the room lives.
- **Join checks before joining:** the browser greys out rooms whose `title`, `dump_sha256`, `build_id`, `module_sha256`, `app_version`, `protocol_version` or `platform` differ from the local install, and says which. `ping` cannot be shown before a join without revealing the host's address (§7), so the browser shows `region`, and the lobby shows the measured ping after the join.
- **Password rooms:** the host publishes a random salt and `verifier = BLAKE2b(salt ‖ password)`. The salt is public (`password_salt` in the listing and in the invite lookup); the verifier never leaves the service. A joiner reads the salt, computes and sends its own verifier, and gets the host's address only if it matches; the host checks the password again inside the encrypted channel. Room passwords are low-value and live only as long as the room.
- **Rate limits per source address:** publish 5 per minute and at most 3 open rooms, join, invite lookup and attest 20 per minute together, list 60 per minute, `PATCH` 30 per minute (added by the amendment for P2-36), report 10 per hour. Over the limit: `429`.
- **Reports:** a room reported by 3 distinct addresses within its lifetime is hidden from the list (still joinable by code). Reporter addresses are kept only as keyed hashes (§7) for that count and are dropped with the room.

#### 5.3 Host key distribution
The join response carries the host's static key, so a joiner from the browser trusts the service for it. For private play, the **long invite form** `ABCD-EFGH-<fingerprint>` (the first 80 bits of BLAKE2b of the key, base32) lets the joiner verify the key without trusting the service, and works with a direct address too. The UI shows the short form by default and offers the long form under "copy secure invite".

#### 5.4 Room names (U-1)
Up to 32 Unicode scalar values after NFC normalization and trimming. No control characters, no bidirectional overrides, no zero-width characters. A basic word filter: the name is NFKC-case-folded, separators removed, and common look-alike digits and symbols mapped to letters, then matched against a short blocked list kept in `server/` and owned by netplay (R15-5). Only the service holds and enforces the list; there is no client-side copy. A rejected name gets `422 name_rejected`, and the UI shows that refusal and asks the host for another name. No chat, no other free text anywhere in the protocol.

#### 5.5 Hosting: Cloudflare Workers with Durable Objects (user decision U-2)
**Decided by the user (U-2): Cloudflare Workers with Durable Objects.** The user has created the account.
- **Deployment** is a GitHub Actions job that uses a scoped Cloudflare API token and the account ID, which the user stores as secrets of the protected environment. **Agents never see, request or handle the token**; the job reads it only from the secrets. Nothing about the account other than what the job needs is committed.
  - **The deploy job runs only from `main`** (on a push, or started by hand: amendment for P2-36, item 16), in a GitHub environment with a protection rule (the user approves each deployment), so no branch, pull request or fork can deploy or read the secrets (R15-24).
  - **The account ID is never in `wrangler.toml`**; the job passes it from the secret. The compliance scanner looks for Cloudflare API token patterns anywhere and for an `account_id` key in `wrangler.toml`; that scanner change is qa's (P2-73).
- **The Worker and the deploy job are P2-36**, built after this ADR is accepted (R15-2).
- **Free-plan limits** (checked 2026-12-15; Cloudflare's [Workers limits](https://developers.cloudflare.com/workers/platform/limits/) page, modified 2026-11-25, and [Durable Objects pricing](https://developers.cloudflare.com/durable-objects/platform/pricing/) page, modified 2026-12-11):
  - Workers: 100,000 requests a day, 10 ms CPU per request, no wall-clock limit for an HTTP request, and time spent waiting on I/O does not count as CPU. *Not verified:* that a timer wait (`setTimeout`) inside a long poll is treated like I/O wait; the page names network and storage waits only. P2-36 measures it.
  - Durable Objects: 100,000 requests a day and 13,000 GB-s of duration a day (about 104,000 s at the 128 MB an object is billed for), 5 million rows read and 100,000 rows written a day. Duration is wall-clock time while the object runs or sits in memory unable to hibernate; idle objects that can hibernate are not billed; **pending I/O keeps an object active for up to 15 minutes**. Limits reset at 00:00 UTC, and an exceeded limit makes further operations fail.
  - **Why the wait is in the Worker (R15-23):** a long poll held inside the Durable Object would keep it active for the whole 25 s. One room open all day would then cost about 10,800 GB-s, most of the daily 13,000, for a single room.
- **Capacity (R15-23, corrected).** One party, counted generously: a 10-minute lobby (24 events requests, each with 5 Durable Object checks: 24 Worker and 120 Durable Object requests), a 90-minute session (216 events requests with one check each), about 10 requests for publish, seat changes, joins, invite lookups and close, and 10 minutes of browsing by the joiner at one refresh per 30 s (20 more). That is about 270 Worker and 370 Durable Object requests, so **the Durable Object request limit binds at roughly 270 parties a day** (about 230 with alarms counted: amendment for P2-36, item 14). Duration does not bind if each Durable Object request keeps the object active for under about 1 s (370 s a party, against 104,000 s a day). *Not verified:* how long an object stays billable after answering a request; P2-36 measures it from the dashboard. When a limit is hit, requests fail until 00:00 UTC; invites by direct address (§4.5) keep working.

The comparison that led to U-2 (D-3: free only; the user creates any account, netplay never does; facts as checked on 2026-12-13, re-checked before O1):

| Option | Free limits that matter | Runs our C++ server as is | Card for sign-up | Always on | Notes |
|---|---|---|---|---|---|
| **Cloudflare Workers + Durable Objects (SQLite)** (chosen) | 100,000 Worker and 100,000 Durable Object requests per day (about 230 parties a day: amendment for P2-36, item 14); SQLite-backed Durable Objects are on the free plan (since 2025-04), 5 GB storage per account; limits reset daily at 00:00 UTC and fail closed when exceeded. | No: Workers run JavaScript/TypeScript (or Wasm). Needs a second implementation of §5.2 (small: about 7 endpoints). | No | Yes, no cold start | HTTPS and DDoS protection included. Long polls count as one request each. Inbound UDP is not possible, and none is needed (§4). |
| Render free web service | 750 instance hours per workspace per month (one always-on instance); spins down after 15 min without traffic, about 1 min to wake; the file system is lost on spin-down. Requests are not counted, so capacity is CPU-bound. | Yes (container). | Check at sign-up | No | Soft state (§5.1) survives restarts, but the first publish after an idle spell waits about a minute. |
| Google Cloud e2-micro (Always Free) | One e2-micro VM per month in certain US regions; small free egress. | Yes | Yes | Yes | We patch the OS and set up TLS (Caddy and a domain or an IP certificate). US-only location is fine for a listing service. |
| Oracle Cloud Always Free | Ampere A1 limits were reportedly reduced in 2026 (about 2 OCPU, 12 GB). Idle instances (95th-percentile CPU under 20 % over 7 days) may be reclaimed. | Yes | Yes | At risk | A listing service is idle by nature, so reclamation is a real risk. |
| Fly.io | No free allowance for new organizations (as far as known; verify). | Yes | Yes | — | Not free: excluded under D-3. |
| Self-hosted on the user's PC | Free. | Yes | No | Only while the PC is on | A port-forward exposes the user's home address to every client. Cloudflare Tunnel avoids that but needs a Cloudflare account. Allowed for tests now; counts for O1 only if U-2 says so. |

Netplay recommended Cloudflare because it is the only option that is always on, free without a card, and has no server to patch.

**Implementations (R15-2, U-2).** The service that players use is a TypeScript Worker in `server/worker/`, with a Node job in CI. The C++ process in `server/` stays the reference and the self-hosted service. One HTTP conformance suite in `server/tests/`, run against any base URL, tests both.

### 6. Moderation
- **Kick:** the host removes a peer (`Kicked`, then close). Allowed in the lobby; during a session it is the same as a lost peer (§3.6).
- **Ban:** kick plus a room-local ban of that `peer_tag` (§3.1) and source address for the room's lifetime. Nothing is shared with the service.
- **Room password:** §5.2 and §3.1.
- **Report:** §5.2.

### 7. Privacy (O10)
1. **The service stores only** room metadata (§5.2), the host's and pending joiners' public candidates, and rate-limit counters. Room data and candidates are deleted when the room closes or expires; join events after 60 s.
2. **Addresses are given out only by `POST /v1/join`**, to a joiner who named the room (by id or code) and, for a password room, gave the right verifier. The host learns a joiner's address only from that joiner's join event. `GET /v1/rooms` never contains an address.
3. **Rate-limit and report state** keys source addresses by a keyed hash. The key is random per process start and never stored; counters are dropped after 1 hour.
   - **Architect's reading of O10 (R15-12, reworded by R15-25):** these keyed-hash counters are allowed, but they live in memory only, never in durable storage, for at most 1 hour. In the Cloudflare Worker (U-2) they are **an in-memory counter map inside the Durable Object**, keyed by a hash key that the object makes at random and never exports, pruned after 1 hour, and **simply lost if the object is evicted**. Nothing is written to the object's SQLite storage.
4. **No host message ever carries one peer's address to another peer** (R15-12). With the star topology (§3.3) peers never need each other's address; `LobbyState`, `StartSession` and every other host message carry seats, peer ids and pings only.
5. **No request logs with addresses.** The C++ server logs counts and errors only. Hosted platforms' own access logs are documented in the deploy recipe, with how to turn them off or shorten them where the platform allows.
6. **No secrets in the repository.** Host tokens, cookie keys and hash keys are random at runtime. Deploy settings come from the platform's environment, not from committed files (qa compliance rule, P2-73).
7. **Clients** reveal their address to the STUN servers they use and, by joining, to the host and service. LAN addresses are exchanged only under §4.1's same-network rule.

### 8. Network simulator (P2-32)
`net/` contains a deterministic network simulator used by every netplay test (`net_sim_*`, O2, O3, O6):
- Virtual time in microseconds; the test advances it. No wall clock and no threads.
- Directed links between endpoints with: base latency, jitter (triangular over ±`jitter_us`), random loss and Gilbert–Elliott burst loss, extra-delay reordering, duplication, an MTU, and an optional per-link bottleneck with its own queue.
- A per-endpoint uplink: one send queue shared by all of an endpoint's links, like a home upload, with tail drop.
- Outages of a link, an endpoint or a partition, and disconnect/reconnect. A datagram is lost if its path is down at the moment it is sent or at the moment it is due; an outage that starts and ends while it is in flight does not touch it, so stale datagrams arrive after a short disconnect.
- Its own integer PRNG (SplitMix64 seeding xoshiro256**). Each link's stream is seeded by chaining the seed and both endpoint ids through SplitMix64, so links never share a stream and traffic on one link never changes another, unless the two links share a capped uplink and so its send queue. A seed gives the same delivery trace on every OS and compiler; the tests pin the `o2` and `bad` traces.
- Named profiles for CI, values per direction: `lan`; `o2` = 100 ms RTT (50 ms each way), **"20 ms jitter" read as a per-direction delay variation, triangular over ±20 ms around the base latency** (R15-16), 2 % loss, reordering and duplication; `o6` = `o2` at 150 ms RTT with nothing else changed; `bad` = burst loss, heavier reordering and duplication, and a 2 Mbit/s uplink.

### 9. Dependencies
Each dependency is added to `vcpkg.json` only in the PR that first uses it, and that PR drafts its row in ADR 0012's table for architect's approval (R15-1). The root `CMakeLists.txt` builds `net/` already (`add_subdirectory(net)`); `server/` is added with P2-36.

| Dependency | Lands with | License | Used by |
|---|---|---|---|
| libsodium | P2-31 (vcpkg `libsodium`) | ISC | `net/` crypto |
| cpp-httplib | P2-36 (vcpkg `cpp-httplib`) | MIT | `server/` reference process |
| miniupnpc | P2-37 (vcpkg `miniupnpc`) | BSD-3-Clause | UPnP-IGD |
| WinHTTP | P2-36/P2-37 | Windows system library (GPL-3.0 §1 system library exception); no new dependency | the app's HTTPS client for the listing service, on Windows (R15-3) |
| libcurl | the Linux track | curl license (GPL-compatible); its own ADR 0012 row then | the app's HTTPS client on Linux (R15-3) |
| nlohmann-json | already a dependency | MIT | `server/` and the listing client |

## Consequences
- `net/` owns a reliability layer and a Noise handshake. Both are small but security-relevant: qa's fuzz jobs (P2-73) and the Noise test vectors are the guard.
- Netplay is a layer above `Session`. Nothing in `core/` changes.
- **Trust in the host (R2-2, R15-9).** A peer runs on bytes the host chose: the ruleset, and in invite and password rooms the host's save image. Public rooms always start from blank media, every host value is range-checked by the peer (§3.2), and the ruleset decoder is fuzzed. Raw state transfer and its trust rule are ADR 0014's.
- A desync before ADR 0014 ends the session cleanly instead of recovering. That is enough for NET-M1 and NET-M2 and is replaced in P2-35.
- Peers on two symmetric NATs cannot play without a port-forward (D-3).
- The API has two implementations (the Cloudflare Worker players use, U-2, and the C++ reference), held together by one conformance suite.
- The free tier caps the service at roughly 230 parties a day, bound by Durable Object requests (§5.5; amendment for P2-36, item 14).
- Ping is not shown in the room browser before a join; region is.

## Architect rulings (2026-12-13)
- **R15-1 Dependencies.** The root `add_subdirectory(net)` stays as committed. Each dependency is added only in the PR that first uses it: libsodium with P2-31, cpp-httplib with P2-36, miniupnpc with P2-37. Each PR drafts its ADR 0012 row for architect's approval. libjuice is not used (§1, §9).
- **R15-2 Worker.** A TypeScript Worker in `server/worker/` only if the user chooses Cloudflare for U-2, then with a Node CI job and the shared conformance suite. Until then, the C++ reference server only (§5.5). *The user chose Cloudflare (U-2), so the Worker is built in P2-36.*
- **R15-3 HTTPS client.** WinHTTP now (system library, no new dependency). libcurl comes with the Linux track, with its own ADR 0012 row (§9).
- **R15-4 `app_version`.** Project version plus the full source commit hash, stamped at configure time. A build from a dirty tree gets `-dirty`, joins by invite code only and is never listed publicly (§3.1, §5.2). *Amended by R15-11: stamped at build time.*
- **R15-5 Blocked words.** Netplay's list in `server/`, enforced by the service only. The UI shows the service's refusal; no client copy (§5.4).
- **R15-6 Confirmed as drafted:** star topology through the host (§3.3); before ADR 0014, a desync ends the session cleanly with the replay saved (§3.5); no host migration (§3.6); no ping in the room browser (§5.2); spectators, more than 4 seats and streaming are reserved in the protocol and refused (§3.9).

## Rulings on qa's full-tier review (architect, 2026-12-15)
- **R15-7 Input redundancy (A1).** A message starts at the oldest unacknowledged frame and carries what fits in one datagram; its first frame is always sent in full (§3.3).
- **R15-8 Body and fragments (A2).** Body at most 1168 bytes; fragment id, index and count; at most 4 reassemblies per connection; 10 s reassembly timeout (§2.1, §2.2).
- **R15-9 Trust in the host's bytes (A3).** Public rooms use blank save media; `host_image` only in invite and password rooms, with a notice; peers range-check the host's values; the ruleset decoder is fuzzed (§2.4, §3.2, Consequences).
- **R15-10 Listing (A4).** `password_salt` in the listing and in the invite lookup; `DELETE` needs `host_token` (§5.2).
- **R15-11 `app_version` stamping (A5).** Stamped at build time by a command that re-reads git; no `.git` means `-dirty` (§3.1).
- **R15-12 Privacy (A6).** A per-room `peer_tag` replaces `install_id`; O10's hashed counters live in memory only, keyed, for at most 1 hour (in the Worker: an in-memory map in the Durable Object, lost on eviction, R15-25); no host message carries one peer's address to another (§3.1, §7).
- **R15-13 Abuse limits (A7).** At most 4 candidates per side; reflexive candidates must match the request's source IP (IPv6: its /64), and so must manual ones (changed by the amendment for P2-36; LAN is exempt); half-open handshakes capped per address and per host; the previous cookie bucket is accepted (§1.2, §4.1).
- **R15-14 Lockstep details (A8).** Seat labels, no player names; `effective_frame` is the first frame of the new delay; at most 2 checkpoint intervals past a missing checkpoint; catch-up at up to 2 frames per tick; CPU and empty seats match the offline shell's pads (§3.2–§3.6).
- **R15-15 Heartbeat and capacity (A9).** The events long poll is the heartbeat; the free-tier capacity is stated (§5.2, §5.5).
- **R15-16 O2 jitter.** "20 ms jitter" is a per-direction delay variation, triangular over ±20 ms (§8).

## Final rulings before acceptance (architect, 2026-12-15)
- **R15-17 Input delay range.** 2–15 everywhere; the host never picks 1; peers check `SetInputDelay.new_delay` too. Growing the delay repeats *D_new − D_old* samples, shrinking it drops *D_old − D_new* (§3.4).
- **R15-18 Newest input.** A second input datagram ending at the newest frame follows when the oldest unacknowledged frames fill the first; P2-33 is accepted with a `net_sim_fake_*` run at `o6` with 4 changing seats (§3.3).
- **R15-19 Reassembly timeout.** 10 s from the last fragment received; closes with `timeout`, not `malformed` (§2.2).
- **R15-20 Half-open cap.** A full cap evicts the oldest half-open handshake instead of ignoring new ones (§1.2).
- **R15-21 Visibility.** Decided by how the peer joined (browser: public, blank media only; invite code or direct address: private), never by the host's claim (§3.2).
- **R15-22 Address families.** The source-IP check covers only candidates of the request's family; the other family is attested over a v4-only or v6-only route (§4.1).
- **R15-23 Long poll and capacity.** The long poll waits in the stateless Worker, not in the Durable Object; capacity is about 230 parties a day (first estimated at 270; amendment for P2-36, item 14), bound by Durable Object requests, with sources and unverified points marked (§5.2, §5.5).
- **R15-24 Deploy job.** From `main` only (a push, or by hand: amendment for P2-36, item 16), behind a GitHub environment protection rule; the scanner checks for Cloudflare tokens and an `account_id` in `wrangler.toml` (qa) (§5.5).
- **R15-25 O10 wording.** An in-memory, keyed counter map in the Durable Object, lost if the object is evicted (§7).
- Docs: links are independent unless they share a capped uplink (§8, `net/`).

## User decision
- **U-2 (2026-12-15): Cloudflare Workers with Durable Objects.** The user created the account. Deployment is a GitHub Actions job using a scoped API token and the account ID that the user stores as secrets of the protected environment; agents never see, request or handle the token. The Worker and the deploy job are built in P2-36, after this ADR is accepted (§5.5).

## Amendment for P2-33: session-state messages (drafted by netplay, 2026-12-16; accepted by architect, 2026-12-16)
Building the lockstep session states (§3.6) needed message numbers and a few rulings the text above left open. The coordinator's rulings of 2026-12-16 are folded in. Nothing has shipped, so `protocol_version` does not change. qa's review of #155 added the `End.frame` rules in item 2, the send-failure rule in item 4, and items 6 and 7 (coordinator rulings of 2026-12-17).

1. **Message numbers (§2.3 lockstep range).** All three are reliable, critical, and sent at a frame boundary.

   | Type | Name | Direction | Body |
   |---|---|---|---|
   | 0x0207 | `Pause` | host → peer | `reason u8`, `seat_mask u8`, `frame u64` (10 bytes) |
   | 0x0208 | `End` | host → peer | `reason u8`, `frame u64` (9 bytes) |
   | 0x0209 | `Leave` | peer → host | empty |

   - `Pause.reason`: `peer_lost = 1`. `Pause.seat_mask` names every seat of the lost peer, so a peer holding two seats is named in full; it is never 0 and has no bit at or above `kMaxPlayers`.
   - `End.reason`: `host_ended = 1`, `desync = 2` (the host ended after a desync, §3.5), `halted = 3` (the host's title halted or faulted).
   - Any other reason, mask or body size is malformed. Every body a decoder accepts re-encodes to the same bytes (fuzzed, §2.4).
2. **`frame` is the first frame no peer may step** (qa B1). After a `Pause` or `End` the host confirms nothing more but keeps sending the frames it already confirmed, so every peer steps up to `frame` and stops there, and all trails end at the same frame.
   - For `Pause` and for `End{host_ended}` or `End{desync}`, `frame` is the first frame the host did not confirm.
   - For `End{halted}`, `frame` is the first frame the host did not successfully step. The host never sends it, and its hash is in no trail. Peers never step it or any later frame, even frames they already hold.
   - On `End`, a peer sets its stop frame to `End.frame`, steps up to it whatever it was paused at, then ends and closes. An `End.frame` below the peer's next frame, or above `next + D + 64 + 120` (more than the peer's inputs and the checkpoint hold let the host confirm), is malformed.
   - After `End` the host keeps sending confirmed frames until each peer has closed, or for 5 s at most, then closes the rest.
3. **States (§3.6).**
   - A lost peer (10 s of silence, `Leave`, or a protocol break, item 4) is dropped by the host, which broadcasts `Pause{peer_lost}`; everyone is `paused(peer_lost)`. A peer that holds no seat pauses nothing.
   - A `Desync` (§3.5) is itself the move to `paused(desync)`; no `Pause` is sent.
   - Until P2-35 the host's only way on from a pause is `End`: `ended(desync)` after a desync, else `ended(host_ended)`. Peers close their connection once they reach `End.frame` (item 2).
   - A peer sends `Leave` when its user leaves, when it refuses a host value (`host_values`, R15-9, R15-17) and when its own title halts, so the host drops it at once instead of after 10 s.
   - **No `Resume` yet:** leaving a pause for `running` needs rejoin or resync and comes with ADR 0014 (P2-35), whose messages use the 0x0300 range.
4. **A protocol fault belongs to the peer, not the session.** A malformed or unknown critical message from one peer closes that peer's connection (`malformed` or `protocol`) and is handled as a lost peer: the session pauses for the others instead of ending.
   - A reliable message that cannot be queued (the link's queue is full) is never dropped silently (qa A5). On the host that peer is lost; on a peer the host is lost.
5. **Reserved: late-peer notice.** The "waiting for Player *n*" overlay after 2 s (§3.6) needs the host to tell peers which seat is late. That message is reserved for frontend-ui's overlay item (P2-62) and has no number yet.
6. **Playout pacing (§3.3).** *(Replaced by the amendment for #195.)* A peer plays out a fixed lag behind its tick count. Each tick on which it is running, could step and has no confirmed frame waits one tick and pulls its target back one frame for good, up to 8 frames of lag. A tick held by a pause or by `End` is not a wait and does not grow the lag. Lag decay is a follow-up.
7. **Input delay changes (§3.4, qa A1, A2).**
   - The host announces one change at a time. It refuses a new `changeInputDelay` while its last change is still pending (its `effective_frame` is after the host's next frame).
   - A peer keeps an ordered list of changes, because a peer behind the host can receive the next change before the previous one is in force there. `D(f)` is the delay of the last change whose `effective_frame` is at or before `f`. A change leaves the list once it is in force for every frame still to come.
   - A peer refuses a change with `host_values` (and `Leave`) when its delay is outside 2–15, when its `effective_frame` is not after the last pending change's (out of order), or when `effective_frame < next + max(D, new_delay)` with `next` the peer's next frame and `D` its current delay (too early: samples for those frames have gone out, and a growing delay needs `new_delay` frames of them). An honest host always passes, because its lead is `D + 30` and a delay grows by 13 at most.
   - *(#167 B2; accepted by architect, 2026-12-22)* The host confirms no frame from `effective_frame − max(D_old, D_new)` on until every peer has acknowledged the change. From there on, samples go to other frames than they did before the change: a growing delay re-targets them from `effective_frame − D_new`, a shrinking one from `effective_frame − D_old`. `D_old` is the delay in force just before `effective_frame` under the host's schedule, a change still pending included.

## Amendment for #153: transport hardening (drafted by netplay; accepted by architect, 2026-12-21; items 3-5 redrafted after qa's review of #159)
qa's review of P2-31 (#152) asked for these limits on the host's unauthenticated work. They tighten §1.2, replace §2.4's rate limit on repeated failures (item 4) and change no message, so `protocol_version` does not change.

1. **Source keying.** Rate limits and the half-open cap count per *source*: an IPv4 address, or an IPv6 /64, whatever the port (and, for IPv6, the scope id). Per-source state is kept in memory for at most 4096 sources. A full table forgets the least recently used source, in constant time (#159 A1).
2. **Handshake rate limit.** A valid-cookie `hs_init` that needs Noise work (3 X25519 operations and HKDF) spends one token of its source: 8 at once, then one per 250 ms. Over the limit it is dropped silently. A resent `hs_init` that the half-open table has already answered is answered again for free and spends nothing.
3. **Half-open caps.** §1.2's cap of 2 per source address counts per address *and port*. On top of it there are at most 8 per source (item 1), so one router's joiners cannot fill the table, and 16 in all. A newcomer evicts the oldest entry it is over a cap for. Eviction is not harmless. An evicted joiner already holds its `hs_resp` and does not resend, so it looks connected until its link times out after 10 s, and then the app has to retry. The caps are set so that honest joiners never reach them: up to 8 joiners behind one IPv4 address can be half-open at once (qa B2, #159).
4. **No failure budget.** The source of an unauthenticated datagram can be forged, so a budget kept per source can be spent by a spoofer in a player's name. In qa's tests it kept that player from joining (#159 B1). The draft's per-source failure budget is therefore withdrawn. Every path that costs work has a bound that a spoofer cannot spend for someone else:
   - A well-formed `hs_init` without a valid cookie is always answered while the host accepts joiners. The answer costs at most three keyed hashes, and it is smaller than the request.
   - An `hs_init` with a valid cookie spends its source's Noise tokens (item 2), and only after the cookie checks. A cookie binds the address and port it was sent to, so an off-path spoofer cannot get one in the victim's name. **Remaining limit:** someone who really shares the player's source (the same public IPv4 address, for example behind one carrier NAT, or the same IPv6 /64) can still spend its Noise tokens and its half-open places. Anyone with several real sources of their own can also fill the 16 shared places and evict a joiner, so §1.2's "a flood cannot lock out real joiners" holds only against forged sources (#161).
   - Data for an unknown `conn_id` costs one lookup.
   - Data for a known `conn_id`, half-open or established, costs one AEAD attempt.
5. **A known `conn_id` is always read, from any address.** Data for a known `conn_id` is decrypted wherever it comes from, so a NAT rebinding always reaches its connection, even to an address a spoofer is flooding. A connection follows a new address only on an authenticated packet newer than any before it. A joiner that names a link-local IPv6 host without a scope (scope 0) accepts that host's handshake replies on any scope and then talks to the scope they came from (#153 A4).
6. **Drop counters (§2.4).** Every endpoint counts dropped datagrams by reason: `malformed`, `unknown_conn`, `auth_failed`, `replayed`, `bad_cookie`, `rate_limited`. Each connection also counts its own `auth_failed` and `replayed`. The counters are local diagnostics and are never sent.
7. **Ping token (§2.3, 0x0001).** The token is the sender's microseconds since the link was made, not its raw monotonic clock, so it does not reveal the machine's uptime. Only the sender reads it, so peers are unaffected.

## Amendment for P2-34: handshake and lobby messages (drafted by netplay, 2026-12-21; accepted by architect, 2026-12-23)
Building the handshake and lobby (§3.1, §3.2, §6) needed message numbers and rulings that the text above left open. The coordinator's rulings of 2026-12-21 are folded in: on nine questions (items 2-10), on three choices made while building (items 11-13), and on three questions raised from the build (items 14-16). Nothing has shipped, so `protocol_version` stays 1.0.

1. **Message numbers.** All are reliable and critical. Every decoder reads a bounded span and accepts only bodies that re-encode to the same bytes (fuzzed, §2.4). A `str8` is a `u8` length followed by that many bytes.

   | Type | Name | Direction | Body |
   |---|---|---|---|
   | 0x0101 | `Hello` | joiner → host | `major u16`, `minor u16`, `app_version str8`, `core_contract u32`, `platform str8`, `title u8`, `dump_sha256 [32]`, `build_id [32]`, `module_sha256 [32]` (amendment for #189), `flags u8` (1 = unpinned, 2 = password follows), `role u8`, `peer_tag [16]`, then `room_password str8` if flag 2 |
   | 0x0102 | `Welcome` | host → joiner | `peer_id u16` (1-65535) |
   | 0x0103 | `Refuse` | host → joiner | `reason u8`, `host_value str8`; then the host closes |
   | 0x0104 | `LobbyState` | host → peer | `offer_hash [32]`, `save_media_mode u8`, `input_delay u8`, `seat_count u8` + seats, `peer_count u8` + `{peer u16, ready u8, ping_ms u16}` in ascending peer order |
   | 0x0105 | `StartSession` | host → peer | `start_id u16`, `session_mode u8`, `ruleset_hash [32]`, `seed u64`, `seat_count u8` + seats, `input_delay u8`, `checkpoint_interval u8`, `save_media_mode u8`, `save_media_size u64`, `save_media_sha256 [32]` |
   | 0x0106 | `Ready` | peer → host | `start_id u16`, `ruleset_hash [32]`, `save_media_hash [32]` (all zero for blank media) |
   | 0x0107 | `Go` | host → peer | `start_id u16`, `start_frame u64` (always 0) |
   | 0x0108 | `HostRefused` | peer → host | `reason u8` (always `host_values`), `field u8` |
   | 0x0109 | `RulesetOffer` | host → peer | the canonical ruleset bytes alone (ADR 0016), 1 to `kMaxCanonicalRulesetBytes` |
   | 0x010A | `SetReady` | peer → host | `ready u8`, `ruleset_hash [32]` |
   | 0x010B | `ClaimSeats` | peer → host | `count u8` (1-4) |
   | 0x010C | `StartCancelled` | host → peer | `start_id u16` |
   | 0x0501 | `Kicked` | host → peer | `reason u8`: kicked = 1, banned = 2; then the host closes |

   - A seat is `{kind u8, peer u16, local_pad u8}` with kind `empty = 0`, `human = 1`, `cpu = 2`. Only a human seat names a peer and a pad. The table carries its own count (§3.9). Decoders read at most 16 entries and the checks refuse more than `kMaxPlayers`.
   - Only reasons that compare a value send one: `protocol`, `app_version`, `core_contract`, `platform`, `title`, `dump`, `build_id`, `module` (amendment for #189), `unpinned`, `ruleset_hash` and `save_media_hash`. `in_session` (item 15) sends none. That value is at most 128 bytes of printable ASCII, with hashes in lowercase hex. Every other reason sends an empty value. A `Refuse` that breaks either rule is malformed.
   - `HostRefused.field` values: `session_mode = 1`, `ruleset = 2`, `seats = 3`, `input_delay = 4`, `checkpoint_interval = 5`, `save_media_mode = 6`, `save_media_size = 7`.
   - Blank media sends a size of 0 and an all-zero digest. Anything else with `blank` is malformed.
2. **Two readies, and the first is bound to an offer.** `SetReady{ready, ruleset_hash}` is lobby readiness.
   - The host ignores a `SetReady` whose hash is not the current offer's. A ready sent just before a ruleset change therefore never counts for the new rules.
   - A ruleset or save-mode change clears every peer's ready. A seat change clears it only for the peers whose seats changed.
   - `StartSession` needs every peer lobby-ready.
   - `Ready{ruleset_hash, save_media_hash}` and `Go` stay as §3.2 describes.
3. **The ruleset crosses as `RulesetOffer`, and `StartSession` names it by hash** (this amends §3.2.3).
   - The peer computes the hash itself from the offer's bytes.
   - If `StartSession.ruleset_hash` is not the latest offer the peer holds, the peer answers `host_values` (field `ruleset`).
   - `StartSession` as first written, carrying the bytes along with its other fields, could not hold a maximum-size ruleset: 64 KiB of bytes plus the fields would exceed the 64 KiB reassembly cap (qa, #163). `RulesetOffer` fixes that. It carries the canonical bytes alone, so a ruleset of exactly `kMaxCanonicalRulesetBytes` (64 KiB) fits the cap, and a test sends one. `StartSession` names the offer only by its hash.
   - The peer decodes each offer with core's `decode_canonical_ruleset` and never resolves it (§3.2 step 5). An offer it cannot decode, or one for another title than the room's, is refused as `host_values` (field `ruleset`) as soon as it arrives. The host's `setRuleset` takes only bytes that decode for the room's title. Both sides check the title, so a ruleset for another title than the room's never starts a session. Cross-title parties (Phase 5) will change this rule. Its first offer comes from the room's configuration, which the caller must make with `encode_canonical_ruleset`.
4. **The refused field is implicit.** `Refuse` sends only the host's value, because the joiner knows its own. It never echoes a password or a `peer_tag`.
5. **New reason `role = 19`** for a `spectator` Hello. Spectators stay reserved (R-4).
6. **Seats.**
   - `Welcome` gives the joiner one `empty` seat at once, so no lobby peer is ever seatless.
   - With no `empty` seat, a Hello gets `room_full`.
   - CPU seats can't be claimed. The host opens one by setting it to `empty`. A seat a peer holds is that peer's to give up.
   - `ClaimSeats{count}` asks for a different total. A claim that can't be met in full changes nothing, and `LobbyState` stays the truth. A smaller count gives back the highest pads.
   - A peer's local pad indices are always 0 to count − 1, and the checks refuse any other table.
7. **Save media** reuses ADR 0014's `TransferBegin`/`TransferChunk` with `kind = save_media` and is capped at 16 MiB (§2.4). *(accepted by architect, 2026-12-23)* In detail:
   - The values are `kind = save_media = 4` and `purpose = lobby_start = 3`, used only together. A session refuses both as `wrong_kind`.
   - The host compresses the image once and sends it to every peer right after `StartSession`, paced like a recovery transfer (P2-35 item 10).
   - The header has `frame` 0 and no `title`, `format_version`, `build_id` or `platform` (all 0): `Hello` has already checked the build. `raw_size` and the SHA-256 are the ones `StartSession` announced. `compressed_size` is between 1 and 16 MiB + 128 KiB, which is zstd's bound for an incompressible image of the largest size.
   - A peer checks the header before taking any of the body. It decompresses into exactly `raw_size` bytes and checks the SHA-256, then answers `Ready`. A wrong header, a wrong body, a chunk out of order or for another transfer, a second image, or an image when none is awaited is malformed.
   - A peer that cannot take an image (it has no compressor) refuses `host_image` with `HostRefused{save_media_mode}`.
   - A `Ready` that arrives before the host has sent the last chunk is malformed.
   - A peer that joined publicly refuses `host_image` from `StartSession`, before any body arrives.
   - A host uses `host_image` only if the room was never publicly listed. *(accepted by architect, 2026-12-23)* Listing the room (`markListed`) is for good: it drops a `host_image`, clears every ready, and cancels an attempt that is sending the image. `setSaveMedia` refuses an image from then on.
   - It is built and checked with P2-35's transfer code (`makeTransfer`, `IncomingTransfer`, `checkTransfer`) under the caps above. No other path hands a peer the bytes.
8. **Kick and ban.**
   - `Kicked{reason}` is sent, then the host closes the connection.
   - The ban set holds the peer's `peer_tag` and its source address (IPv4 without port, IPv6 /64). It is checked at Hello and holds at most 256 entries, with the oldest dropped first.
   - **An address ban also keeps out everyone else behind the same address** (a shared NAT or one household). A host who wants to remove one person should kick, not ban.
9. **Room password: plaintext inside the Noise channel**, as §3.1 says. A direct-address joiner has no listing to read a salt from.
   - The password is 1-64 bytes of UTF-8 after NFC. The app normalises it, and the decoder refuses invalid UTF-8.
   - It is compared in constant time over a fixed 65-byte buffer, so neither its bytes nor its length show.
   - It is wiped after use and never logged.
   - A missing password and a wrong one both give `password`. A refusal closes the connection, so each guess costs a handshake token.
10. **Timeouts and ids.**
    - A connection that sends no valid Hello within 5 s is closed with `timeout`.
    - Peer ids are `u16`, 1-65535. They are never reused within a room and are given only at `Welcome`. When they run out, a Hello gets `room_full`.
    - There is no separate peer cap, because every peer holds a seat.
    - At most 8 connections wait for Hello. When that is full, the oldest is closed.
    - **Check order at Hello:** well-formed (else `malformed`), `in_session` (item 15), `protocol`, `banned`, `password`, `role`, then the compared fields in §3.1's order, then `room_full`. The first failure is the one reported.
    - A second Hello, a message before Hello, or a lobby message in the wrong state is that peer's protocol fault (P2-33 amendment, item 4). Honest races are allowed: a `SetReady` or `ClaimSeats` that crosses `StartSession` is ignored, not treated as a fault.
11. **A Refuse, Kicked or HostRefused arrives before the Close.** `ReliableLink::close` sends only the Close, which would overtake a message still queued. The sender therefore waits until the message is acknowledged, or 2 s at most, then closes. Messages on that connection are ignored in the meantime.
    - At most 16 connections wait to close this way. When one more is refused, the one closest to its deadline closes at once, and its message may not arrive. With at most 8 connections waiting for Hello and 3 lobby peers (the host holds a seat), a refusal storm cannot grow host state past these bounds.
    - *(accepted by architect, 2026-12-23)* The records the host keeps for its UI and tests are bounded too: the lobby's refusals and peer refusals, and the session gate's refusals and rejoins, each keep the newest 32 and count the rest (`RecentLog`).
12. **Field alphabets.** These fields are refused as `malformed` rather than compared, so the UI never shows bytes a peer chose:
    - `app_version`: 1-96 of `[0-9A-Za-z.+_-]`;
    - `platform`: 1-32 of `[a-z0-9_-]`;
    - `title`: `mp1`-`mp10` only.
13. **Handing over to lockstep.**
    - After `Go`, the lobby gives the seat table, the peers' connections, the seed, the input delay, the ruleset bytes and the save media to `HostDriver`/`PeerDriver`.
    - Events polled in the same batch as `Go` are kept and passed to the driver (`deliver`), so lockstep messages that arrive right behind `Go` are not lost.
    - `LobbyState.ping_ms` is the host's smoothed RTT in milliseconds, or 0xFFFF before the first sample.
    - *(accepted by architect, 2026-12-23)* **A Go can be overtaken.** The host's driver starts at `Go`, and its unreliable `ConfirmedInputs` can reach a peer before a `Go` that was lost and is being resent. A peer that is `starting` and has sent its `Ready` keeps those (only `ConfirmedInputs`, the one unreliable message a host sends; reliable ones arrive in order, after `Go`) with the events above, up to the same 4096, and hands them to its driver after `Go`. A `StartCancelled` drops them. Anything else out of place is still malformed. Lockstep's resend does not cover a dropped one: the transport acknowledges it, so the host would not send its frames again. So past the bound the peer closes the connection as malformed instead of dropping it. *(reason corrected, accepted by architect, 2026-12-24)* An honest host stays well under it: it resends unacknowledged frames every tick, so a peer frozen at `Go` gets about 60 of these a second until its link times out after 10 s, roughly 600 (qa measured 541). A test hands every process over the moment its own lobby reports `started`, over 160 rooms on o2, o6 and bad.
14. **Every start attempt is numbered, and a cancel is explicit.**
    - `start_id` rises by one per attempt in a room, starting at 1, and is never reused. A room that has used 65535 attempts cannot start again.
    - The host cancels an attempt with `StartCancelled{start_id}` and goes back to the lobby, clearing every ready. It does this when a peer leaves or is dropped between `StartSession` and `Go`, or when the host's user backs out.
    - A cancel also stops the save-media transfer for that attempt. A peer drops the media it was waiting for.
    - The host ignores a `Ready` whose id is not the current attempt's. A peer ignores a `Go` or `StartCancelled` for an older attempt.
    - *(accepted by architect, 2026-12-23)* `starting` has no time limit of its own: a peer that keeps its link alive but never sends `Ready` holds the attempt until the host's user cancels it or kicks that peer. `notLoaded()` names the peers whose `Ready` is missing, for the UI. `start()` returns false if the attempt was cancelled inside the call (a peer whose `StartSession` could not be queued is dropped, which cancels it).
    - A `StartSession` whose id is not above every earlier one is malformed. So is any `Ready`, `Go` or `StartCancelled` with an id newer than any issued. *(accepted by architect, 2026-12-24)* A `StartCancelled` goes only to members that were sent that `StartSession`: the host sends it to every member first and drops those it could not queue it for afterwards.
    - The id closes this race: a `SetReady` that crossed the first `StartSession` arrives after a quick cancel and counts as ready again, and the host starts a second time before the first attempt's `Ready` arrives. That stale `Ready` names attempt 1 and is ignored, so the peer is not marked loaded and `Go` waits for its real `Ready`. A test sends exactly this order.
15. **New reason `in_session = 20`**, with an empty host value. `host_ending` would tell the user something false.
    - While the room is **starting**, the host refuses with it both a new connection and a Hello from a connection that was already waiting when the start began. Welcoming that Hello would give it a seat that never receives `StartSession`, and `Go` would never be sent.
    - While the session is **running**, the same refusal comes with a small component that owns every connection nobody else does after `Go`: new ones, ones still waiting for Hello, and ones still closing after a refusal. It keeps the lobby's limits (5 s for Hello, 8 waiting, 16 closing). It answers `in_session`, or passes a returning peer to `HostDriver::rejoin()` under ADR 0014's rules. It is `lobby::SessionGate`, and item 17 says how it tells a returning player from anyone else.
16. **An offer the peer cannot decode is refused at once** with `HostRefused{ruleset}`, as item 3 says, not only at `StartSession`.
17. *(accepted by architect, 2026-12-23, #168)* **A returning player proves that it held the seat.** Noise NK authenticates the host to the joiner, not the joiner to the host. A Hello's `peer_tag` names an installation, but it is not a secret: the host keeps it in its ban list and may log it. So nothing today stops another joiner from taking a lost seat.
    - **Mechanism.** Just before `Go`, the host sends each peer its own `RejoinKey{key [32]}` (0x010D, host → peer, reliable and critical). The key is 32 random bytes and holds for that session only. The peer keeps it in memory with the session; the host keeps the key of every peer it seated. A player coming back sends a `Hello` whose new flag `rejoin = 4` adds `{peer u16, key [32]}` after any password. After `Go`, the component that owns unclaimed connections (item 15) runs the lobby's Hello checks first. It then compares the key with the one it gave that peer, in constant time, and only on a match passes the connection to `HostDriver::rejoin()`, which applies ADR 0014's rules. A missing or wrong key gets `in_session`, the same answer a newcomer gets, so a guess learns nothing. Before `Go` the lobby ignores the field.
    - **Accepted rejoin.** *(accepted by architect, 2026-12-23)* When `HostDriver::rejoin()` takes the connection, it sends `RejoinAccepted` (0x0305, P2-35's table) before the first `TransferBegin` on it. It sends nothing when it refuses. The body is the schedule from the pause frame on: `input_delay`, the delay in force at the pause frame, and the change still pending after it as `new_delay` and `effective_frame` (both 0 when there is none). That is the whole schedule: the host holds one pending change at most (qa A1), and a returning player steps nothing before the pause frame except, when it joins publicly, the input log, which is already per frame. So a player that missed a `SetInputDelay` before it lost its link, or whose app lost its state, ends with the same schedule as everyone else, and the app builds the rejoining `PeerDriver` with any valid delay (the session's first). The peer takes it once, only while rejoining and before any transfer, and refuses anything else as malformed: a transfer before it, a second one, one to a peer that is not rejoining, a delay outside 2-15, or a `new_delay` of 0 with a frame (or a change without one). It sits in the 0x0300 range, not the lobby's, because the lockstep driver sends and reads it on the connection it already owns.
    - **Checks.** A peer takes one `RejoinKey` per attempt, between `StartSession` and `Go`; one outside an attempt, a second one, or a `Go` before it is malformed. A `StartCancelled` drops it, and the next attempt gets a new key. A `rejoin` peer of 0 is malformed. Both sides wipe the key when they are done with it, and the host wipes the copy in a `Hello` after comparing. *(accepted by architect, 2026-12-23)* That covers what the lobby, the gate and the driver hold: the peer's key on every reset and when its lobby goes away, the `Hello` it built, the host's keys in its lobby's and gate's destructors, and the re-encoded copy a decoder makes to check a body. It does not cover copies in the transport (send and receive buffers, retransmit queues, the Noise channel's plaintext), which `net/` does not wipe; nor the key in `StartedSession`, which the app owns once it takes it.
    - **Bans.** *(accepted by architect, 2026-12-23)* A proven key lets a returning player past an address ban (it may share an address, a household or a NAT, with someone banned), never past a ban of its own `peer_tag`. A wrong or missing key gets the same answers as before, so guessing learns nothing new.
    - **A rejoiner that is refused.** *(accepted by architect, 2026-12-23)* Its `PeerDriver` takes the gate's `Refuse` while its claim is not yet accepted, checked as the lobby checks it (`lobby::rejoinRefusal()`), and ends as `refused` with the reason. So the app can tell `in_session` (try again once the seat is lost) from a fault. A bad body, or a `Refuse` after `RejoinAccepted`, is malformed.
    - **What it stops.** A stranger, or another player in the room, cannot take a lost seat by sending the right `peer_tag` or peer id. Neither can someone who can see the network: the key crosses only inside Noise channels to the authenticated host. A peer can rejoin only as itself, and only while its seat is lost.
    - **What it does not stop.** Anyone who reads the key off the player's machine, or whom the player gives it to, can take the seat while it is lost. The key stays valid for the whole session and is not rotated after a rejoin. The host itself is trusted (it is authoritative anyway). A player whose app lost the key, for example after a crash, cannot rejoin. Flooding the 8 places that wait for a `Hello` can still push an honest returning connection out before it sends its `Hello` (#168); the joiner then has to retry. The handshake rate limits of the #153 amendment slow such a flood but do not prevent it.
18. *(accepted by architect, 2026-12-23)* **LobbyState and offers are coalesced.** Every change, a member's or the host's, only marks them as due. Each tick the host sends each member at most its due offer, then at most one `LobbyState`, in that order, so a state never names an offer that member does not hold. An offer waits while the member's link already holds 256 KiB, and only the latest goes out. A `SetReady` that changes nothing marks nothing. `start()` waits until every member holds the current offer. So no caller can fill a slower member's 1 MiB queue; tests flood with SetReady, ClaimSeats and the host's own changes at 8, 32 and 128 calls a tick for 60 s.

## Amendment for P2-35: desync recovery and rejoin messages (drafted by netplay; accepted by architect, 2026-12-22)
ADR 0014 rules 6-10 decide when a state, an input log or a trail may cross; this amendment gives them messages in the reserved 0x0300 range. All are reliable and critical. Nothing has shipped, so `protocol_version` does not change.

1. **Messages.**

   | Type | Name | Direction | Body |
   |---|---|---|---|
   | 0x0301 | `TransferBegin` | host → peer | the header of one bulk object (item 2), 100 bytes; 132 with `module_sha256` (amendment for #189) |
   | 0x0302 | `TransferChunk` | host → peer | `transfer_id u32`, `offset u64`, 1 to 16 KiB of the compressed object |
   | 0x0303 | `Synced` | peer → host | `frame u64`, `hash u64`: loaded or re-simulated to `frame` |
   | 0x0304 | `Resume` | host → peer | `frame u64`: running again from `frame` |
   | 0x0305 | `RejoinAccepted` | host → peer | `input_delay u8`, `new_delay u8`, `effective_frame u64`: the rejoin was taken (P2-34 item 17) |

2. **`TransferBegin`** carries rule 10's header: `transfer_id u32` (not 0), `kind u8` (`state = 1`, `input_log = 2`, `trail = 3`, and *(accepted by architect, 2026-12-23)* `save_media = 4`), `purpose u8` (`recovery = 1`, `rejoin = 2`, and *(accepted by architect, 2026-12-23)* `lobby_start = 3`, the P2-34 amendment's item 7), `title u8` and `format_version u32` (0 unless `kind` is `state`), `frame u64`, `build_id` (32 bytes), `module_sha256` (32 bytes, amendment for #189), `platform u8`, `raw_size u64`, `compressed_size u64`, and the SHA-256 of the raw bytes. Any other value or size is malformed, and every accepted body re-encodes to the same bytes.
3. **A peer checks the header before taking any of the body** and refuses with `host_values` and `Leave`:
   - when `build_id`, `platform`, `title` or `format_version`, or for a state `module_sha256` (amendment for #189), differ from its own;
   - when a state is offered to a public peer (rule 6), or an input log or trail is offered for anything but a rejoin (a private peer accepts one too: re-simulating is the safer path);
   - when `frame` is outside what it can accept: for a recovery, between its next frame and `next + D + 64 + 120`;
   - when `frame`, for any kind and purpose, is past `kMaxTransferFrame`. That is as far as the trail cap reaches: floor(1 MiB / 24) = 43,690 checkpoints of 60 frames, 2,621,400 frames (about 12 hours at 60 fps). It bounds what a hostile host can make a peer hold: an input log of that many frames, or a peer's own trail resized to a loaded state's frame. The host does not offer a rejoin past it (`HostDriver::rejoin` returns false), and a desync past it ends the session as rule 8 does when a recovery is not allowed. *(#167 A8; accepted by architect, 2026-12-22)* A host may set a lower cap of its own (`HostRecovery::max_transfer_frame`); the smaller of the two applies;
   - when a size is over its cap: a state's raw size over the build's documented size, or compressed over 32 MiB until P2-11 measures it; an input log over 128 MiB raw or 32 MiB compressed; a trail over 1 MiB raw, or other than 24 bytes per checkpoint frame before `frame`.
4. **Chunks** of one object arrive in order, one object at a time. *(#167 A4; accepted by architect, 2026-12-22)* A rejoin carries one input log and one trail; a second of either is refused with `host_values` and `Leave`. A chunk for another transfer, out of order or past `compressed_size` is malformed. The receiver decompresses into a buffer of exactly `raw_size` and refuses on a size mismatch, an overflow or a wrong SHA-256 (rule 10). Memory is bounded by `raw_size`, which the header check has capped: decompression is one pass straight into that buffer, so it allocates no window, whatever window a frame declares (item 12).
5. **The objects.**
   - A state is the runtime's `SaveState` at the sync frame.
   - The input log is the confirmed inputs of frames `[0, frame)` as consecutive records of `u16 length` and an `InputBlock` (§3.3) of up to 64 frames for every seat.
   - The trail is ADR 0006's record, `{frame u64, state_hash u64, party_digest u64}` (24 bytes), for every checkpoint frame before `frame`, in order. `party_digest` is the host Director's digest. A receiver cannot rebuild it from the other fields, so a re-simulating peer compares both its own state hash and its own party digest with the trail.
6. **Recovery (rule 8).** On a desync, when every connected peer is private and the session has had fewer than two recoveries, the host saves at its pause frame and sends every peer the state with `purpose = recovery`. It compresses the state once and sends the same bytes to each peer. A peer that is rejoining in the same pause (item 7) gets nothing more: it is already getting, or holds, the host's state at that frame, because the host has not stepped since, and it resumes with the others. Each peer loads it and answers `Synced` with its hash. A peer whose hash differs from the host's is dropped like a lost peer. When a recovery is not allowed, the host sends `End{desync}`.
7. **Rejoin (rule 9).** A lost peer that returns on a new connection gets, by how it joins this time, the state at the pause frame (private) or the input log and the trail (public). A public peer re-simulates unpaced from frame 0, checking every checkpoint's state hash and party digest against the trail. It leaves at the first mismatch (`resim_failed`), and otherwise answers `Synced`. *(#167 A3; accepted by architect, 2026-12-22)* A rejoiner that gets `End` before it has synced ends at once with `host_ended`, whatever `End.frame` says: it holds no frame of the session to step to it.
8. **Resume.** The host sends `Resume{frame}` once no peer is still loading or re-simulating and every human seat's peer is connected. *(#167 B1; accepted by architect, 2026-12-22)* It also waits until every connected peer that did not sync in this pause holds every `Pause` sent to it, as the link's delivery reports show; otherwise the `ConfirmedInputs` after the `Resume` could reach that peer before its `Pause` and step it past the pause frame. *(accepted by architect, 2026-12-23, #171)* A dead link is lost through the link timeout, which ends the wait. A peer that keeps its link alive but never acknowledges its `Pause` is not lost: it holds the pause until the host ends the session or the app closes that peer's connection. A limit on that wait comes with #168. A peer with no seat counts for neither once it is lost: losing it (it left, timed out, broke the protocol or failed rule 8's hash check) never pauses anyone, and if it was the last one syncing, the host resumes at once. In Phase 2 a session does not resume with a human seat away: there is no CPU takeover yet, so a seat whose peer never returns keeps the session paused until the host ends it. Peers that loaded or re-simulated continue from `frame`. The others must be paused at that pause frame and step on from it. A `Resume` at any other frame, or while an object is still arriving, is malformed. After a load, a peer sends the pads that its skipped local frames would have sampled for frames from `frame` on, so the host's confirmation does not wait on them.
9. **The host keeps the checkpoint set current.** A lost peer leaves it at once (#156 A6). A rejoined peer is added back when its `Synced` matches. Comparisons start again at the first checkpoint frame from `frame` on.
10. **Bulk pacing.** The host queues chunks only while the link holds less than 256 KiB, so a transfer never fills the reliable queue. A chunk that cannot be queued loses that peer (A5).
11. **Default.** Recovery and rejoin are switched on per session (`enableRecovery` in `net/`). Without them the session keeps the pre-0014 rules: `End{desync}` on a desync, no rejoin. Tests use both. A real session turns them on once P2-11 gives every runtime a stable `build_id` and state format, and the amendment for #189 (its item 11) is met. Until then the shell leaves them off, because rule 10's header check has nothing trustworthy to compare.
12. **Compression.** zstd 1.5.7 at level 3 (ADR 0014 rule 10) behind an `ICompressor` interface; tests use an identity backend. zstd is in `vcpkg.json` with its ADR 0012 row. Each object is one zstd frame with its content size and a checksum. A receiver refuses anything else: more than one frame, trailing bytes, a skippable frame, a missing content size or one other than `raw_size`. zstd's window limit (`ZSTD_d_windowLogMax`) applies only to its streaming API, so it is not used; memory is bounded as item 4 says.

## Amendment for P2-37: STUN and UPnP timing (drafted by netplay; accepted by architect, 2026-12-22)
§4.1-4.3 name the candidates but no timing. These rules fix it. They change no message, so `protocol_version` does not change. P2-37 is not complete with them: the follow-ups are in #166.

1. **STUN retransmission (RFC 8489 §6.2.1, shortened).** A Binding request is sent at once, then resent at 0.5, 1.5 and 3.5 s: the timeout starts at 500 ms and doubles, with at most 4 sends. With no matching answer 5 s after the first send, the query fails (`timeout`). At most 8 queries wait at once. An answer counts only if its transaction id is one still waiting and it comes from the server it was sent to.
2. **NAT type (§4.3)** comes from such queries to at least two servers, sent from the game socket. Equal mapped addresses count as endpoint-independent only when the two servers have different IPs. Different mapped addresses always count as endpoint-dependent.
3. **Keepalive.** While a room waits, the game socket refreshes its binding with the server every 15 s, one refresh at a time. NATs drop idle UDP bindings after as little as 30 s (RFC 4787 asks for at least 2 minutes; many give less). A different mapped address means the published candidate is stale and is published again. Two failed refreshes in a row mean the server is lost.
4. **UPnP lease.** The mapper asks the router for a UDP mapping of the game socket's port with a 3600 s lease. A router that only grants permanent leases gets a lease of 0 (until removed). The miniupnpc backend does not read back the lease the router granted, so a router that silently grants less may drop the mapping before the renewal (#166).
5. **UPnP timeout.** One add, discovery included, gets 10 s. After that the mapper reports `failed` and offers no candidate. A later answer to it is undone.
6. **UPnP renewal.** The mapper renews at half the lease the backend reports, never for a lease of 0. A renewal that gets the same port keeps the candidate. One that gets another port replaces it, and the old mapping is removed. One that fails or times out takes the candidate away and removes the old mapping, best effort.
7. **UPnP removal.** All router calls run in order on one worker thread. `stop`, a timeout or destroying the mapper cancel any add in progress. The worker undoes a cancelled add as soon as the router answers, before its next call, so the undo can never close a port that a newer add got. An add that finished but was never collected is removed too, and so is the mapping held when the mapper is destroyed.
8. **Exit limit.** The worker does not keep the process alive. At exit the shell calls `stop` and then `flush`, which waits at most 2 s for the queued router calls. A router slower than that keeps the mapping until its lease ends, at most 1 h. On a router that only grants permanent leases, it stays until the router restarts or the user removes it.

## Amendment for #189: the join check compares the module's bytes (accepted by architect, 2026-12-24, with qa's review of #193 folded in)
**Why.** `build_id` is a hash of the module build's *inputs*. An input nobody listed gives two PCs equal ids and different module bytes. #187 found two such inputs in review: the launcher and the CRT libraries. A raw state carries code addresses of the module (ADR 0014), so a state from a PC with other bytes would run wrong code, and lockstep between them could desync with no visible cause. This check compares the *result* of the build. Nothing has shipped, so `protocol_version` does not change.

1. **The value.** `module_sha256` is the SHA-256 of the whole game module file (for MP4 on Windows, the DLL) that this process loaded. ADR 0009's reproducible build makes it equal on two PCs with equal inputs (O5).
2. **It describes the loaded file, not a file that was there earlier.** On Windows the module loader opens the file for reading with `FILE_SHARE_READ` only, hashes it through that handle, calls `LoadLibraryExW`, and closes the handle only after `FreeLibrary` or a failed load. Until then nobody can write, replace, rename or delete the file. A second load in the process returns the first hash. A hash from the build manifest or a cache is never used. The build folder cannot be renamed either, so a rebuild from another process must check for a module in use before it starts, not fail at its last step. Linux has no such lock; its rule comes with the Linux track (D-2).
3. **It is known before the lobby.** The app loads the module before it publishes a room or sends `Hello`. If the module cannot be loaded or hashed, the app neither hosts nor joins, and says why. The `core/include` contracts and `kCoreContractVersion` do not change. `ShellTitle` (`core/shell/titles.h`) gains an optional hook that loads the title's module for a `VerifiedDump` without creating a game, and returns its SHA-256 or an error. MP4 implements it with `load_module`. No hook means the title cannot be played online. The shell hands the value to `net/` as plain bytes, next to `build_id`.
4. **`Hello`** carries `module_sha256 [32]` directly after `build_id`. The host compares it directly after `build_id`, so a different `build_id` is still reported as that. A difference is refused with the new reason `module = 21`, and `kMaxRefuseReason` becomes 21. The reason carries the host's value in lowercase hex (P2-34 amendment, item 1). An all-zero hash in `Hello` is malformed.
5. **`build_id` on the wire.** ADR 0009 defines `build_id` as a SHA-256 shown truncated, but the loaded module reports only the printed form (`mp4-` and 16 hex digits). `Hello`, and `TransferBegin` for every kind except `save_media` (all zero, P2-34 amendment, item 7), therefore carry the SHA-256 of the printed id's ASCII bytes. The value in a `build_id` refusal is that hash too. The UI may show it only as a short code next to the local one computed the same way, never as the build ID. The room listing carries the printed id itself.
6. **`TransferBegin`** carries `module_sha256 [32]` directly after `build_id`, so its body is 132 bytes. For `kind = state` it is the sender's module, and the receiver compares it before taking any of the body and refuses with `host_values` and `Leave` (P2-35 amendment, item 3). For every other kind it is all zero and is not compared. An all-zero value for a state, or any other value for another kind, is malformed. `Hello` has checked the module already; this second check keeps the state's own identity complete, as ADR 0014 rule 10 asks.
7. **The state itself.** MP4's state header gains the module hash, and `loadState` refuses a state from other module bytes, as part of its first check, the build fingerprint (ADR 0014 rule 4). This also covers a state saved on the same PC before a rebuild. The header has only 8 spare bytes, so it grows, and the build's documented raw size with it. The state format version moves, and it is an input of `build_id`: every MP4 build is rebuilt once, and the golden trails get a new identity.
8. **The room listing** carries `module_sha256` (64 lowercase hex digits) in publish, list and invite answers (§5.2), and the room browser compares it before a join.
9. **What the player is told.** Equal `build_id` with other module bytes means a build input we do not know about, so the text must not claim a cause: "Your MP4 build is not identical to the host's, although both have the same build ID. Install the same Visual Studio update on both PCs, restart Mario Party Together, and rebuild MP4 from scratch on both." It does not mention the app version, which was compared earlier and is equal. "From scratch" means `BuildRequest::force_rebuild`: an ordinary build finds the cached module, because its key has not changed. The app must offer that before this text is used (P2-23, P2-60). Both hashes, shortened to 12 digits, are shown for a bug report.
10. **What it does not do.** The joiner reports its own hash, so this guards against accidents, not against a modified client. Host authority and desync detection cover that (§3.5). It also does not cover other images in the process: `webgpu_dawn.dll`, which each PC builds itself, the CRT, the GPU driver and system DLLs. None of their addresses may enter a state (ADR 0014 rule 3, ADR 0009 item 8). That does not hold yet for Dawn builds (#188).
11. **When.** Items 1 to 7 land, and #188 is fixed, before `enableRecovery` is switched on in a real session (#168) and before the two-PC run (O5, O1). Item 8 lands with P2-36.

**Tests:** a one-byte difference in the module with an equal `build_id` is refused with `module`, before any lobby message; different `build_id`s are still refused with `build_id`; truncated bodies and an all-zero hash in `Hello` or in a state's `TransferBegin` are malformed; an input log, a trail and save media with an all-zero hash are accepted; a state with another module hash is refused with the runtime unchanged; and a write to, or replacement or rename of, the module file while it is loaded fails.

## Amendment for P2-36: the room-listing service (drafted by netplay; accepted by architect, 2026-12-24)
§5 names the endpoints and their fields but leaves these points open, or P2-36 found that they need to change. Both implementations and the conformance suite in `server/tests/conformance/` follow this text. Nothing has shipped, so the API stays v1.

1. **List size** (ruled by architect, 2026-12-24). Requests and every other response stay at or under 4 KiB. Only `GET /v1/rooms` may be larger: at most 50 rooms and at most 65,536 bytes of JSON, whichever comes first. Filters are applied, and hidden and expired rooms dropped, before the caps. Order: newest first, then `room_id`. An entry is never cut. The boolean `truncated` is true when any matching room was left out. The client enforces the same caps while it reads, and fails cleanly on a larger body.
2. **`build_id`** in publish, list and invite answers is the printed id (amendment for #189, item 5): the room's title, a hyphen and 16 lowercase hex digits.
3. **Errors** are `{"api_version": 1, "error": code}`, with `field` where one field is to blame. They never repeat what the caller sent. 400 `malformed`, `no_source_address`; 403 `forbidden`, `password_required`, `wrong_password`; 404 `not_found`, `no_such_room`; 405 `method_not_allowed`; 409 `nat_blocked`; 413 `too_large`; 414 `uri_too_long`; 415 `unsupported_media_type`; 422 `invalid`, `unknown_field`, `dirty_build`, `name_rejected`, `too_many_candidates`, `address_not_yours`; 429 `rate_limited` (with `Retry-After`), `too_many_rooms`; 503 `service_full`, `unavailable`. Every answer has `x-api-version: 1` and `cache-control: no-store`. The host token travels as `Authorization: Bearer`.
4. **JSON is read strictly:** integers only, no duplicate or unknown keys, at most 8 levels deep, valid UTF-8 without a byte order mark.
5. **Candidates** are `{kind, ip, port}`, at most 4, with `kind` one of `server_reflexive`, `upnp`, `manual`, `lan`. `server_reflexive`, `upnp` and `manual` must be an address the request can speak for: its source, or one its attest tokens prove (§4.1). IPv4 addresses must be equal. For IPv6 the same /64 is enough, as for rate limits and "the same public address", because a device has several addresses in it and its sockets may send from different temporary ones. A foreign `server_reflexive` or `upnp` candidate is dropped. A foreign `manual` one refuses the whole request with 422 `address_not_yours`, field `candidates`, and nothing is stored or changed: the player typed it and should learn why. **This replaces R15-13's exemption for manual candidates.** Any caller can label an address `manual`, so with the exemption a joiner could make a host send punches to a third party or into its own LAN, and a listed room could do the same to every joiner. A forwarded port is on the player's own public address; an unusual route can still use a direct address (§4.5). `lan` must be a private, link-local or loopback address, and is exchanged only when both sides have the same public address, which for IPv6 means the same /64. IPv4-mapped, unspecified and multicast addresses are refused.
6. **`nat`** (`unknown`, `endpoint_independent`, `endpoint_dependent`) is required in publish and join. Two `endpoint_dependent` sides with no `upnp` or `manual` candidate and different public addresses get 409 `nat_blocked`, before either learns the other's address (§4.3).
7. **`PATCH`** takes `seats`, `state` (`lobby`, `running`), `nat` and `candidates` with `attest_tokens`, all or nothing. It does not refresh the room. At most 30 a minute per source. The listing includes `state`.
8. **Events** carry `seq`; `?after=` acknowledges everything up to it. At most 16 wait per room, the oldest is dropped first, and one answer has at most 8. **A room has one waiting events request.** A new one ends the older with an empty answer: at once in the C++ server, where each holds a thread, and at its next look in the Worker, where it costs nothing.
9. **`host_key`** is given only by `POST /v1/join`, as in the §5.2 table. The listing does not carry it.
10. **Names.** The preset name (48 characters) and the option strings (8 of 1 to 48 printable ASCII characters) pass the name rules or the word filter too, since they are free text to anyone who calls the API. Code points unassigned in Unicode 15.1, private-use characters and variation selectors are refused, so that both implementations normalize alike.
11. **Limits.** Counters use a sliding window, and count IPv6 by /64. "3 open rooms" counts, for each room, the source that published it, for as long as the room lives, and every address seen in its latest publish or `PATCH` with `candidates`, attested ones included. So a `PATCH` from another address can add to the count but never frees the publisher's place. The service holds at most 1,000 rooms.
12. **What the Worker stores** (§5.5, §7.3). Cloudflare discards the memory of an idle object after about 10 s ([lifecycle page](https://developers.cloudflare.com/durable-objects/concepts/durable-object-lifecycle/), modified 2026-12-22), which is less than the 25 s between a running session's requests. Rooms, with their seen addresses and waiting events, are therefore rows in the object's storage, deleted at most 60 s after they expire. Counters, reporters and attest tokens stay in memory only. **Consequence:** when the service is quiet, the rate limits and the three-reports rule are weaker than written.
13. **No `v4.` and `v6.` names** (R15-22). Only Enterprise zones can turn IPv6 off, and only for the whole zone. The fallback in §4.1 applies: the client resolves the service name itself, picks an address of the wanted family and keeps the host name for TLS.
14. **Capacity** (R15-23, corrected). Alarms count as Durable Object requests: about 57 a party. That makes about 430 a party and **about 230 parties a day**, instead of 270. Rows written, about 240 a party, do not bind.
15. **Still not verified**, because it needs a real deployment: whether a timer wait counts as CPU time, the CPU time of a full list, the duration and requests of a real party, and the creation of the object on a free account. `server/worker/DEPLOY.md` says how to measure each.
16. **The deploy job can be started by hand** (R15-24, changed; accepted by architect, 2026-12-24). `workflow_dispatch` is allowed next to pushes, so that the first deployment does not depend on re-running a skipped run. Everything else holds: only `refs/heads/main`, only with the repository variable `ROOM_SERVICE_DEPLOY`, and only after the environment's approval. The checks and tests run in a job without the environment, and the deploy job needs it. The actions are pinned by commit.
17. **Known limits**, accepted for a free service:
    - **One caller can use up the day's quota.** 100,000 Durable Object requests a day are about 1.2 a second. Refused requests count too, because the limits are checked in the object. After that the service fails until 00:00 UTC; hosted games go on, and a direct address (§4.5) still works.
    - **IPv6 holders with more than a /64 get more than one share.** Every limit counts by /64, so a /56 has 256 shares and a /48 has 65,536.
    - **Rows may outlive their 60 s** (item 12). The alarm that deletes them is a Durable Object request too. If the daily limit stops it, rows with addresses stay until the object can run again, after 00:00 UTC. They are never given out: every request drops expired rooms first.

## Amendment for #195: a wait is not owed (accepted by architect, 2026-12-24)
Replaces item 6 of the P2-33 amendment (playout pacing). No message and no input delay changes.

1. **Problem.** Both sides counted every tick as a frame owed. The host never forgave a tick it had waited, and a peer at most 8. After one stall, a late start or enough clock drift, the side that had waited chased frames that could not exist yet: it stepped each one the moment it arrived, without a jitter buffer, so it stepped 0 frames on about 20 to 35 % of its ticks at `o2` and `o6`, each followed by a 2-frame tick, for the rest of the session.
2. **Rule, on the host and on peers.** A side owes one frame per running tick. A tick that steps nothing because the next frame is missing (inputs, the checkpoint hold or a delay change) moves its target back to that frame, for good and without a limit.
3. **Who gives way.** The side that is ahead in time, because only it waits. With several peers the host follows the latest one, and the other peers follow the host. The buffer comes back through a few single waits, not one long freeze. The slowest clock sets the pace of the game.
4. **Moving forward again.** A peer that ends 600 running ticks in a row with the next frame already confirmed steps one extra frame. This no longer needs an earlier wait of its own, so a peer that started or came back late also gives the host its time back, and a peer with a slightly slow clock catches up by itself. The host never moves forward on its own.
5. **Consequences.** After a wait, a side no longer catches up with a 2-frame tick, so the game stays that much behind real time. The host's waits also shorten the shell's sound queue for good; the shell has to top it up (#201). Input delay is unaffected: it is counted in frames on each PC's own clock. On a link too slow for its delay both sides keep giving way, and the game runs evenly but slower. In the simulator it lost up to 8 percentage points of speed against the old rule and waited on far fewer ticks. The remedy there is a larger delay (§3.4). Accepted: an even, slower game is easier to play than one that jerks at nearly full speed.
6. **Determinism.** The rule decides when a frame is stepped, from tick counts and which frames are here. It never decides what goes into a frame (§3.8).

## Amendment for #183: a PC boots its game before it sends Ready (drafted by netplay; accepted by architect, 2026-12-25)
Follows architect's ruling of 2026-12-25 on #183. Changes §3.2 steps 5 and 7, and items 1, 13 and 14 of the P2-34 amendment. Nothing has shipped, so `protocol_version` stays 1.0.

**Why.** MP4 with graphics boots in about 3 s on an idle PC and 8 to 13 s on a loaded one. That happens after `Go`, on the main thread, while nobody polls the network, and a link counts as lost after 10 s of silence. In the simulator a 13 s boot after `Go` ended the game: the host paused with `peer_lost`, the peer ended with `host_lost`.

1. **Order.**

   | Moment | Host | Peer |
   |---|---|---|
   | Before the lobby | loads the module (#189 item 3) | the same |
   | `StartSession` | sends it, starts the media transfers, then boots | takes and checks the media first, with its UI live, then boots |
   | Boot returns | marks itself booted | sends `Ready` |
   | Every `Ready` is in **and** the host has booted | sends `RejoinKey` and `Go` | on `Go`: builds its driver around the booted `Session` |

   - Everything the `Session` needs is final at `StartSession`: dump, seed, ruleset bytes and save media. Seats, connections and input delay belong to the driver, not to the boot.
   - `Ready` now means "hashes checked and game booted". Its body does not change. All PCs boot at the same time, so a start takes as long as the slowest PC, not the sum.
   - `Go` boots nothing. Any previous session is ended before the boot (ADR 0002 rule 10), and a `Go` without a booted `Session` for its `start_id` is an error, never a late boot.
   - The booted `Session` is not stepped, and no input is sampled, before `Go`. How long it waits reaches no game state (§3.8).
2. **The network during the boot.** A helper thread ticks the room while the main thread is inside `Session::start`.
   - **What moves.** Everything that uses the endpoint, as one unit: the lobby, the endpoint and its socket, and for a host also `RoomHost` and the STUN keepalive. `RoomHost` belongs to it because a room expires 45 s after its last events request started, and one request can take 25 s: a main thread blocked for more than 20 s could lose the listing. Its events are kept for the main thread. The lobby drops `EvStun` today (`HostLobby::handle`), so a keepalive over the game socket gets no answers while a lobby runs; the lobby must pass those events on. It keeps only those from the STUN servers the app names (`setStunServers`): any address can send such a datagram, and only 64 are kept between two ticks, so a stranger could crowd out the real answers. The app does not act on a single `lost()`.
   - **No locks.** The main thread touches none of it between starting the thread and joining it. Starting and joining order all memory between the two. The boot gets its own copy of the `SessionConfig`, made before the thread starts.
   - **What the helper may do.** Tick every 16 ms with `SDL_GetTicksNS() / 1000`, the same clock as the main thread's ticks before and after the boot; SDL documents it as safe from any thread. No game code, no UI, no other SDL call.
   - **Checked in the code.** The lobby and the endpoint call nothing back into the app, print nothing and read no clock. They use the ordinary heap, Winsock, libsodium after its start-up and core's ruleset decoder, none of which belongs to a thread. `Resolver`, `UpnpPortMapper` and the HTTP client have their own workers and hand results over in `poll`. `ICompressor` is used only by the thread that ticks: the boot's `SessionConfig` holds plain values and refers to no compressor.
   - **The helper always ends.** It is joined on every way out of the boot, also on an exception. An exception inside the helper is kept, and after the join it closes the room. An exception out of the boot counts as a failed boot, and so does a helper that cannot be started.
   - **`Go` cannot happen on the helper.** The host sends none before its own boot, and a peer gets none before its `Ready`. So `started()`, the rejoin key and the leftover events stay on the main thread.
3. **After the boot,** the main thread joins the helper, handles the window's events, and only then looks at the room, in this order:
   1. The player closed the window meanwhile: leave the room (a host closes it). No `Ready`.
   2. The room is closed: drop the `Session` and show the reason.
   3. The attempt is over, or its `start_id` is not the one this boot was for: drop the `Session`. If a newer attempt is waiting, boot again for it. A peer can get one during a boot through the crossed `SetReady` of item 14.
   4. The player gave the start up: one of those events cancelled it, stopped the session or started another one. The `Session` is dropped, and the attempt ends without removing anyone. A peer sends `StartFailed`, with the same `boot_failed` as a failed boot (no reason code of its own), and stays in the room, not ready. A host cancels the attempt. `OnlineBootResult::given_up` and `BootAnswer::given_up` keep it apart from a failure on this PC.
   5. The boot failed: item 5.
   6. Otherwise the peer sends `Ready`, and the host marks itself booted, which can send `Go`.

   **Giving up later,** while a booted PC waits for the others: a stop or an offline start drops the `Session`, and the shell knows no room to tell. The room's owner must then end the attempt when `online_boot` turns to `none`. A host cancels it. A peer has already sent its `Ready` and can only leave the room: an attempt takes one answer, so a `StartFailed` after it is malformed (item 5).
4. **Handover after `Go`.** Lobby and driver use the same endpoint and the same main thread, so nothing moves between threads. In the loop iteration in which `started()` appears, the room's owner takes `takeLeftover()` and, on the host, `handOff()`, moves the endpoint into `OnlineParts`, destroys the lobby without ticking it again and calls `start_online`. The shell creates the `OnlineGame` and ticks it at the top of the next iteration. The gap is about a frame, where it used to be a boot. Item 13's rules for leftover and early `ConfirmedInputs` stay.
   - The STUN keepalive stops here. The game's own traffic keeps the NAT mapping open, and during a game nothing passes on STUN answers.
5. **Failure and cancel.** `Session::start` cannot be interrupted, so everything below takes effect when it returns.

   | Case | What happens |
   |---|---|
   | A peer's boot fails | It sends `StartFailed` and stays in the room, not ready. The host cancels the attempt. |
   | The host's boot fails | It cancels the attempt and shows the reason locally. |
   | The player gives up during the boot | As for a failed boot, but without an error on that PC (item 3). |
   | `StartCancelled` or a lost link during a boot | The helper's lobby takes it at once; the `Session` is dropped after the join (item 3). |
   | A window closed during a boot | Handled right after the boot. The others wait until then. If the player ends the process instead, the link is lost after 10 s and the attempt is cancelled, as for any lost member. |
   | One PC takes too long | 120 s after `StartSession`, or after the last media chunk was queued for that peer, the host cancels the attempt. The host's own boot has the same limit. Nobody is removed: the slow PC is back in the lobby, not ready, once its boot returns. |

   - **The save-media transfer has no time limit** (architect on qa's review of #208): a slow line is not a slow boot, and the 120 s count only from the last chunk. The host sees who is missing and can cancel or kick; for a peer that keeps blocking starts the UI also offers the ban. `HostLobby::receivingMedia()` names the peers that still get the image, so that the UI can tell "receiving the save data" from "loading".
   - **New message** `StartFailed` (0x010E, peer → host, reliable and critical): `start_id u16`, `reason u8` (`boot_failed = 1`). It carries no text, because an error text can hold a path with the player's user name. An id never issued, a second one for the attempt, or one after `Ready` is malformed. One for an earlier attempt is ignored.
   - This replaces item 14's "`starting` has no time limit of its own". Cancelling or kicking by hand still works, at any time. The limit is one constant. Architect set it to 120 s instead of the proposed 60 s, because a cold boot has not been measured and a PC over the limit could never play; the measurement may lower it. `notLoaded()` names the PCs still missing, and also the host itself (peer 0) until it has booted.
   - The module stays loaded for the process, and a runtime gives back its hold when it is destroyed. So a new start in the same room boots again without loading anything. A failed or cancelled `Session` is never reused.
6. **What the player sees.** The main thread is blocked, so the shell draws one frame with "Loading the game" before the boot. After 5 s Windows may mark the window "Not Responding", as with a slow offline start today. After its own boot a PC is live again: the host shows "Waiting for ..." with the names from `notLoaded()`, a peer shows "Waiting for the other players" until the "who is late" message exists (#183).
7. **Interfaces.** `core/include` does not change: `ITitleRuntime`, `ITitleAdapter`, `Session` and `kCoreContractVersion` stay. Changes in `core/shell`:
   - `UiHost::boot_online(OnlineBoot)`, new. `OnlineBoot` holds the `SessionConfig`, the `start_id`, the function the helper calls with the time, and one that gets the result on the main thread after the join. `answer_boot` applies item 3's order to a lobby.
   - `UiHost::drop_online_boot()`, new: drops a booted `Session` whose attempt is over.
   - `UiHost::start_online` takes the `start_id` and `OnlineParts` without a `SessionConfig`, and uses the booted `Session`. `OnlineStart` goes away. A missing or different boot fails and calls `OnlineGame::abandon`; a running offline game, or a `Session` that waits for another attempt, stays.
   - `SessionStatus::online_boot` says `booting` or `waiting` (for the others), apart from `running`.

   In `net/`: both lobbies expose the pending start (id, seed, ruleset, media); `PeerLobby` sends `Ready` when told that the boot is done instead of by itself; `HostLobby` waits for its own boot; and `StartedSession` keeps each seat's `local_pad` (#183).
8. **Booting on a worker thread instead: not now.** It would be the better end state, because the window would stay live and the network could stay on the main thread. But MP4's ABI requires that all calls to the module come from one thread (`game_abi.h`), and stepping stays on the main thread. Our own code shows no hard obstacle: aurora and the SDK layer have no thread-local state, and each step takes the stack of the thread that calls it. Dawn and the GPU drivers were not checked. It needs a ruling by runtime-gc-wii and a full reference party booted on one thread and stepped on another. Nothing here stands in its way: `boot_online` would keep its shape.
9. **#196 (holding the title bar): not solved by this.** The helper works because the main thread enters the boot at a known point and does not touch the network until it comes back. A held title bar blocks inside `SDL_PollEvent` at any moment, and during a game the network tick steps the `Session`, which must not run on a helper. Keeping only the links alive would not help either: the held PC would send no inputs, so everyone would still wait. #196 needs its own fix, probably running the shell's loop from inside Windows' move loop on the main thread. A held title bar in the lobby has the same cause. All this is from reading; nobody has tried #196 by hand yet.

**Tests.**
- `net/`, simulator: no `Go` before the host has booted, in either order; `Ready` only after the boot; each case of item 5; the 120 s limit with and without media; a second attempt during the first one's boot; `StartFailed` in the wrong state, truncated and fuzzed; `local_pad` after a seat change.
- `core/shell`, simulated clock: a fake title whose boot returns only after the helper has advanced the room by 3 s or 15 s. At 15 s, past the link timeout, both links live and the game starts with its first frames on time. Also cancel, lost link, failed boot and a window closed during a boot, each followed by a second start that works.
- Two real processes over loopback, with real boots of 3 s and 15 s. This is the only test of the real thread and clock. Without the helper the 15 s case must fail. In it one PC boots for 15 s and the other for 0.5 s: two PCs that block for the same time do not notice the silence, because each wakes to the other's waiting datagrams.
- **The two-PC run must show:** one cold (empty pipeline cache) and one warm start; each PC's boot time and the time from `Go` to its first frame; no `peer_lost` during the start; one start cancelled by the host during a boot, then a good start in the same room. A cold boot has not been measured.

**Work split.**

| Step | Owner | Content | After |
|---|---|---|---|
| 1 | netplay | `net/`: items 1, 3 and 5, `StartFailed`, `local_pad`, passing on `EvStun`, tests | this amendment |
| 2 | core/shell (lent to netplay by architect) | item 7, the helper, the slow fake title, the two-process test | step 1 and #203 merged |
| 3 | frontend-ui, P2-60 | one object that owns lobby, endpoint and `RoomHost` and has one tick; the texts of item 6 | step 2, #204 |
| 4 | netplay, runtime-gc-wii | the two-PC run | step 3, P2-15, P2-39 |

- **#183:** steps 1 and 2 close its points 1 to 3. The "who is late" message and the transfer progress stay open there.
- **#168:** not touched. A player whose app is still running has its `Session` already. One that has to boot again should boot before it connects. The 600 frames per tick of re-simulation block the network in the same way, but the helper cannot cover them, because the driver itself is stepping the game.

## Amendment for P2-60: the room screens and the room owner (accepted by architect, 2027-01-01)
**Why.** P2-60 is built in two halves: the screens (`ui/`) and the code behind them, the room owner (`core/shell`). Their boundary is `ui/model/include/mpt/ui/model/online_room.h`. Writing it showed gaps in this ADR. Nothing has shipped, so `protocol_version` does not change.

1. **The room owner** lives in `core/shell` and is built inside the shell, which has the titles and the save store. It alone owns the endpoint, the room service client, the STUN and UPnP clients, the lobby, the boot and the handover. The shell ticks it in every loop iteration, whatever screen is up. While a room exists it is also the only writer of the seat and controller assignment.
2. **Direct invite (changes §4.5 and the long form in §5.3).** Noise NK needs the host's whole static key before the first packet, so an 80-bit fingerprint is not enough to join. The direct invite is one text to copy and paste, with a version, one or two addresses, each with its own port, and the full 32-byte key, and a checksum for typing and pasting mistakes. Its text form is netplay's, and the screens treat it as opaque.
   - Its addresses are the public one, if a port is open there (UPnP or manual), and this PC's LAN address. With the LAN address alone it works on the same network only, and the screen says so. So two PCs in one home need neither the service nor an open port.
   - It is shown and copied only when the host asks, because it holds their address. It never goes into a log.
   - The code with a fingerprint (`ABCD-EFGH-<fingerprint>`) is not built in Phase 2. Someone who does not trust the service for the key uses the direct invite.
3. **LAN candidates** (§4.1) need the PC's own LAN addresses, which nothing lists yet. Netplay adds that. Only addresses of interfaces that are up, and no loopback or link-local ones.
4. **`StartFailed` while the save data is still arriving** is valid. A guest who calls the start off then stays in the room, not ready, as in item 3 of the amendment for #183. The host stops sending that data.
5. **The host's own seats** can change in the lobby, as a guest's can: at least one, and one seat stays open for somebody else. It clears nobody's ready: a seat change does that only for the PC whose seats changed (amendment for P2-34), and the host has none.
6. **Seats are counted, not chosen.** A PC gets the first open seat and gives back the one it claimed last.
7. **Passwords** are 1 to 32 printable ASCII characters in Phase 2, for hosts and guests. They are their own NFC form, so the app needs no normalizer. Anything else is refused at the text field.
8. **At `Go` the host removes the room from the service,** as long as rejoining is off (#168). `setRunning` comes back with it.
9. **After a game the room is over.** Its endpoint went into the game. The screen for a new room is filled in with the last settings.
10. **Starts a player blocked** are counted by `peer_tag`, so leaving and coming back does not reset the count. A start counts for a player who could not boot, was too slow, or left during it. If the host calls the start off or removes the player, it counts for whoever was not done, but only once the host's own PC had booted.
11. **Closing the app** waits at most 2 s for goodbyes, the removal from the list and the router's port. What is not done then expires by itself: 45 s for the listing, the lease time for the port.
12. **Service address.** A build setting. Empty means no room service: the screens say so, and direct invites work.
13. **Not offered in Phase 2:** the host's own save data (`use_own_save`), until the save slot is read for it, and switching a room between public and private.
14. **Privacy text (§7).** "Online play" says in one line that checking the connection shows the player's public address to the address-check servers.
15. **Ready and controllers.** "Ready" carries the number of the rules the player saw, and the owner drops it if newer rules have arrived. Whether a seat has a controller is judged once per tick of the owner, after all commands since the last one. `online_room.h` has the exact rules.
16. **Automatic input delay (changes §3.4).** The RTT spread is the 90th percentile minus the median, not the largest minus the smallest: that gave up to 17 frames at `o2`, and one late ping counted for 50 pings. One frame is added, because without it the simulator waited on 1.2 to 3.1 % of the ticks at `o2` and `o6`, where the bar is under 1 %. With it, `o2` gets 10 and `o6` 13 frames, and the waiting stays under 1 %, with little to spare for four PCs at `o6`. These are simulator results; the first internet sessions decide whether the extra frame is right.
