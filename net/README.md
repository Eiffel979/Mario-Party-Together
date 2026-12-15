# net/

Owner: `netplay`. Online play for Mario Party Together: transport, handshake, lobby protocol and
lockstep over `Session`. The design is ADR 0015 (`docs/adr/0015-netplay-protocol-and-lockstep.md`).

| Target | Contents | Dependencies |
|---|---|---|
| `mpt::net_sim` | Deterministic network simulator (ADR 0015 §8, P2-32) | none |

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
