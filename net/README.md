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
  bandwidth with a tail-drop queue limit.
- **Outages**: per link, per endpoint, partitions between groups, and `disconnect` /
  `reconnect`. A datagram is lost if its path is down when it is sent or when it is due, so a
  disconnect also loses what is in flight.
- **Reproducible**: each link has its own xoshiro256** PRNG derived from the seed and its
  endpoints, so traffic on one link never changes another, and a seed gives the same trace on
  every platform. `traceHash()` summarizes the deliveries and drops; a test pins one trace.
- **Profiles** for CI: `perfect`, `lan`, `o2` (100 ms RTT, 20 ms jitter, 2 % loss, reordering,
  duplication), `o6` (150 ms RTT) and `bad` (burst loss and a 2 Mbit/s uplink). Values are per
  direction.

Tests: `net_sim_selftest` (`tests/test_network_sim.cpp`, `tests/test_sim_rng.cpp`).
