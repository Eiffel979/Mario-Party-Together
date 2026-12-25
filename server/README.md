# server/

Owner: `netplay`. The room-listing service of ADR 0015 section 5: hosts publish rooms, players find
them and exchange endpoints. It never runs a game and never relays one.

There are two implementations of the same API v1:

| | Where | Used for |
|---|---|---|
| C++ | `include/`, `src/` | the reference, and hosting it yourself |
| TypeScript | `worker/` | the service players use: a Cloudflare Worker with one Durable Object ([worker/DEPLOY.md](worker/DEPLOY.md)) |

They share two data sets, so they accept the same names: `data/name_filter.json` (the word filter,
kept only here, R15-5) and the Unicode 15.1 tables that `tools/gen_unicode.py` generates (`--check`
says whether they are current; it needs Python 3.13). The tables are under the Unicode license
([UNICODE-LICENSE.txt](UNICODE-LICENSE.txt)).

## The C++ server

`mpt_room_service` is the logic: no sockets, and the clock and the random source come from the
caller. `mpt_room_http` puts cpp-httplib in front of it. `mpt_room_server` is the program:

    mpt_room_server [--bind ADDRESS] [--port PORT] [--source-header NAME]

- It speaks plain HTTP and binds 127.0.0.1 by default. For use over the internet put a reverse
  proxy with TLS in front of it on the same machine.
- `--source-header` names the header in which that proxy passes the client's address. The proxy
  **must overwrite** that header, not append to it: with a value the client can choose, the rate
  limits and the check of the published addresses mean nothing. A request that carries the header on
  more than one line is refused with 400, since one of the lines may be the client's. Without a
  proxy, leave it out.
- **What the proxy has to enforce.** The server closes a connection whose request has not arrived
  completely after 10 s, and holds at most one waiting events request per room. It also allows at most 32
  connections per client (IPv6: per /64), but behind a proxy it sees only the proxy's own, which do not count.
  So limit in the proxy: connections per client, the total time for reading a request, and the request
  body (4 KiB is the most the API takes). Give it a response timeout above 30 s, or it cuts the long poll.
- Rooms are kept in memory only. After a restart, hosts get 404 and publish again.
- It writes no request log. Turn off the proxy's access log too (section 7: addresses are not kept).

## Tests

| Test | What it covers |
|---|---|
| `room_service` | the C++ logic and HTTP front |
| `room_service_conformance` | `tests/conformance/api.test.mjs` against the C++ server. `npm test` in `worker/` runs the same file against the Worker in workerd, Cloudflare's runtime, and `worker/tests/service.test.mjs` |
| `room_service_differential` | random requests to both servers, which must answer alike. Only registered when the Worker's packages are installed; CI runs it on Linux |
| `room_service_client` | the app's client in `net/` over WinHTTP against the C++ server, on loopback. Empty on Linux |
| `room_service_fuzz_replay` | `fuzz/fuzz_requests.cpp` over seeded mutations. `-DMPT_SERVER_LIBFUZZER=ON` with clang makes the libFuzzer build |

The two test servers have a virtual clock and let a test choose the source address. Both are set only
through `/__test/` paths and a header that exist in the test programs, never in the real ones. All
test addresses are documentation addresses.

For the Worker, in `server/worker` (Node 22.19 or newer):

    npm ci --ignore-scripts
    npm run check          # types
    npm test               # conformance suite in workerd
    npm run check:deploy   # bundles as a deployment would; needs no account and sends nothing

To check a running server, for example after a deployment (tests that need the clock are skipped):

    MPT_ROOMS_URL=https://... node --test server/tests/conformance/api.test.mjs

## Where the two can differ

Both give the same answers to every request the tests make, except here:

- **Memory.** Cloudflare drops an idle object's memory after about 10 s. Rooms are stored and
  survive. Rate-limit counters, reporters and attest tokens are lost, so in quiet times the limits
  and the three-reports rule are weaker on the Worker. The C++ server loses everything, but only
  when it restarts.
- **A second events request for a room** ends the older one with an empty answer. The C++ server does so at
  once, because a waiting request holds a thread. In the Worker the older one ends at its next look: within
  5 s in the lobby, and at the end of its 25 s during a session. One Worker request cannot wake another,
  and a waiting one costs nothing.
- **Clock.** The Worker uses wall-clock time, the C++ server a monotonic clock.
- **Below the API.** Requests that are not valid HTTP, use unknown methods, or are far over the size
  limits are refused by cpp-httplib or by Cloudflare in their own words. Cloudflare may also change a
  URL before the Worker sees it.
- **Failures.** An internal error is `503 unavailable` on the Worker and `500 internal` in C++.
