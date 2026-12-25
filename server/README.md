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
says whether they are current; it needs Python 3.13).

## The C++ server

`mpt_room_service` is the logic: no sockets, and the clock and the random source come from the
caller. `mpt_room_http` puts cpp-httplib in front of it. `mpt_room_server` is the program:

    mpt_room_server [--bind ADDRESS] [--port PORT] [--source-header NAME]

- It speaks plain HTTP and binds 127.0.0.1 by default. For use over the internet put a reverse
  proxy with TLS in front of it on the same machine.
- `--source-header` names the header in which that proxy passes the client's address. The proxy
  **must overwrite** that header, not append to it: with a value the client can choose, the rate
  limits and the check of the published addresses mean nothing. Without a proxy, leave it out.
- Rooms are kept in memory only. After a restart, hosts get 404 and publish again.
- It writes no request log. Turn off the proxy's access log too (section 7: addresses are not kept).

## Tests

| Test | What it covers |
|---|---|
| `room_service` | the C++ logic and HTTP front |
| `room_service_conformance` | `tests/conformance/api.test.mjs` against the C++ server. `npm test` in `worker/` runs the same file against the Worker in workerd, Cloudflare's runtime |
| `room_service_differential` | random requests to both servers, which must answer alike. Only registered when the Worker's packages are installed |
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
- **Clock.** The Worker uses wall-clock time, the C++ server a monotonic clock.
- **Below the API.** Requests that are not valid HTTP, use unknown methods, or are far over the size
  limits are refused by cpp-httplib or by Cloudflare in their own words. Cloudflare may also change a
  URL before the Worker sees it.
- **Failures.** An internal error is `503 unavailable` on the Worker and `500 internal` in C++.
