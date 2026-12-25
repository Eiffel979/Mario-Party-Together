// Sends the same requests to both servers and compares every answer: status, JSON body and the
// headers that matter. Same seed, so both hand out the same ids. The conformance suite says what
// is right; this finds where the two implementations differ on inputs nobody thought of.
//
//   MPT_ROOMS_SERVER=<mpt_room_test_server> node server/tests/conformance/differential.mjs [seeds] [steps]
//
// Needs `npm ci --ignore-scripts` in server/worker for the Worker's side.

import assert from "node:assert/strict";
import { REFUSED_RANGES } from "../../worker/src/unicode_ranges.ts";
import { hex, joiner, room } from "./requests.mjs";
import { call, start } from "./servers.mjs";

const program = process.env.MPT_ROOMS_SERVER;
if (!program) throw new Error("set MPT_ROOMS_SERVER to mpt_room_test_server");
const seeds = Number(process.argv[2] ?? 4);
const steps = Number(process.argv[3] ?? 1000);

function generator(seed) {
  let x = (seed * 2654435761) >>> 0 || 1;
  const below = (n) => {
    x ^= x << 13;
    x ^= x >>> 17;
    x ^= x << 5;
    return (x >>> 0) % n;
  };
  return { below, pick: (list) => list[below(list.length)] };
}

async function both(servers, method, path, options, note) {
  const [cpp, worker] = await Promise.all(servers.map((s) => call(method, path, { ...options, base: s.url })));
  const view = (r) => ({ status: r.status, body: r.json ?? r.text, retry: r.headers["retry-after"], type: r.headers["content-type"],
    version: r.headers["x-api-version"], bytes: r.bytes });
  assert.deepEqual(view(cpp), view(worker), `${note}: ${method} ${path} ${JSON.stringify(options).slice(0, 2000)}`);
  return cpp;
}

const CHARS = ["a", "z", "A", " ", "\u00a0", "\u3000", "0", "1", "5", "$", "!", "|", ".", "-", "\u0301", "\u0323", "\u0336", "\u0344",
  "\u00e9", "\u00c5", "\u1e9b\u0323", "\u0958", "\u1112", "\u1161", "\u11ab", "\ud55c", "\uac00", "\u0410", "\u0441", "\u03b1",
  "\uff21", "\u24d5", "\ufb01", "\u00df", "\u2460", "\u{1d15e}", "\u{1f3b2}", "\u{1d400}", "\u0f73", "\u0f71", "\u05b0", "\u0378",
  "\u200b", "\ue000", "\u0000", "\\", "\"", "\u007f"];
const JUNK = [undefined, null, true, 0, -1, 1.5, 4, 65535, 65536, 1e21, "", "x", "mp4", "mp10", "eu", "public", "unlisted", "running",
  "lobby", "unknown", "endpoint_dependent", "1.0", "0.65535", "192.0.2.1", "2001:db8::1", "::ffff:192.0.2.1", "fe80::1", "::1",
  "10.0.0.1", hex("0"), hex("f"), hex("0", 32), [], {}, [[]], ["x"], { preset: "x", options: [] }];

// A value like `v` with something changed somewhere in it.
function twist(v, r) {
  if (r.below(4) === 0 || v === null || typeof v !== "object") {
    if (typeof v === "string" && r.below(2) === 0) {
      const at = r.below(v.length + 1);
      return v.slice(0, at) + r.pick(CHARS) + v.slice(at + r.below(2));
    }
    return typeof v === "number" && r.below(2) === 0 ? v + r.pick([-1, 1, 65536]) : r.pick(JUNK);
  }
  const copy = Array.isArray(v) ? [...v] : { ...v };
  const keys = Object.keys(copy);
  if (keys.length === 0 || r.below(8) === 0) {
    if (Array.isArray(copy)) copy.push(r.pick(JUNK));
    else copy[r.pick(["x", "seats", "nat", "verifier", "attest_tokens"])] = r.pick(JUNK);
    return copy;
  }
  const k = r.pick(keys);
  copy[k] = twist(copy[k], r);
  return copy;
}

function randomIp(r) {
  return r.pick([`192.0.2.${1 + r.below(200)}`, `2001:db8:${r.below(9)}::${1 + r.below(9)}`, `198.51.100.${1 + r.below(200)}`]);
}

// `ips`: the caller's address, then the one its token proves, if any.
function randomCandidates(ips, r) {
  return Array.from({ length: r.below(5) }, () => {
    const kind = r.pick(["server_reflexive", "upnp", "manual", "lan"]);
    // A foreign manual address refuses the whole request, so most are the caller's own.
    const own = kind === "manual" && r.below(8) > 0;
    // For IPv6 any address in the same /64 is the caller's own.
    const mine = r.pick(ips).replace(/^(2001:db8:[0-9a-f]+)::.*/, (all, net) => r.pick([all, `${net}::${1 + r.below(9999)}`, `${net}:0:1::1`]));
    return { kind, port: 1 + r.below(65535), ip: own ? mine :
      r.pick([mine, mine, ips[0], randomIp(r), "10.0.0.7", "fd00:0:0:1:0:0:0:1", "1:0:0:2:0:0:0:3", "2001:DB8::0:1"]) };
  });
}

// The body as text: sometimes damaged as JSON, not only as a value.
function encode(value, r) {
  let text = JSON.stringify(value) ?? "null";
  if (r.below(6) === 0) {
    const at = r.below(text.length + 1);
    text = text.slice(0, at) + r.pick(['"', "{", "}", "[", "]", ",", ":", "\\", "0", "-", ".", "e", " ", "\n", "\u0000", "\\u0000", "\\ud800"]) +
      text.slice(at + r.below(3));
  }
  return text;
}

async function run(seed) {
  const r = generator(seed);
  const servers = await Promise.all([start(program, seed), start(null, seed)]);
  const rooms = [];
  const tokens = [{ token: hex("5"), ip: "192.0.2.250" }];
  const seen = new Map();
  try {
    for (let i = 0; i < steps; ++i) {
      const from = randomIp(r);
      const known = rooms.length > 0 && r.below(10) > 0 ? r.pick(rooms) : { room_id: hex("0", 32), invite_code: "ZZZZ-ZZZZ", host_token: hex("0") };
      const twisted = (v) => (r.below(3) === 0 ? twist(v, r) : v);
      const name = Array.from({ length: 1 + r.below(12) }, () => r.pick(CHARS)).join("");
      const proof = r.below(3) === 0 ? r.pick(tokens) : null;
      const more = proof ? { attest_tokens: [proof.token] } : {};
      const ips = proof ? [from, proof.ip] : [from];
      const at = `/v1/rooms/${known.room_id}`;
      let request;
      switch (r.below(12)) {
        case 0: case 1: case 2:
          request = ["POST", "/v1/rooms", { body: encode(twisted(room(from, {
            candidates: randomCandidates(ips, r), region: r.pick(["eu", "na"]), nat: r.pick(["unknown", "endpoint_dependent"]),
            ...(r.below(2) === 0 ? { name } : {}), ...(r.below(3) === 0 ? { password: { salt: hex("1", 32), verifier: hex("2") } } : {}),
            ...(r.below(5) === 0 ? { visibility: "unlisted" } : {}), ...more })), r) }];
          break;
        case 3: case 4:
          request = ["POST", "/v1/join", { body: encode(twisted(joiner(from, {
            ...(r.below(2) === 0 ? { room_id: known.room_id } : { invite_code: known.invite_code }),
            candidates: randomCandidates(ips, r), nat: r.pick(["unknown", "endpoint_dependent"]),
            ...(r.below(2) === 0 ? { verifier: hex(r.pick(["2", "3"])) } : {}), ...more })), r) }];
          break;
        case 5:
          request = ["PATCH", at, { token: known.host_token, body: encode(twisted({
            seats: { total: 4, humans: 1 + r.below(3), cpus: 1, free: r.below(3) }, state: r.pick(["lobby", "running"]),
            candidates: randomCandidates(ips, r), ...more }), r) }];
          break;
        case 6: {
          // Only when an event after the cursor waits: an empty answer would hold the request.
          const cursor = r.pick([r.below((known.joins ?? 0) + 1), "x", "01", "", "1&after=1", "0&x=1"]);
          if (!known.waiting || cursor === known.joins) continue;
          request = ["GET", `${at}/events?after=${cursor}`, { token: known.host_token }];
          break;
        }
        case 7:
          request = ["GET", `/v1/rooms${r.pick(["", "?region=eu", "?title=mp4", "?title=mp5", "?app_version=", "?region=eu&title=mp4",
            "?region=e%75", "?region=e%7", "?region=eu&", "?=", "?region==eu", "?app_version=a%2Bb", "?app_version=%00"])}`, {}];
          break;
        case 8: request = ["GET", `/v1/invites/${r.pick([known.invite_code, known.invite_code.toLowerCase(), "x", "ABCD-EFGU"])}`, {}]; break;
        case 9: request = ["POST", "/v1/attest", {}]; break;
        case 10:
          request = ["POST", `${at}/report`, { body: encode(twisted({ reason: "name" }), r) }];
          break;
        default:
          if (r.below(3) > 0) {
            const ms = r.pick([1, 1, 900, 900, 5000, 5000, 20000, r.pick([1, 45000, 61000])]);
            await Promise.all(servers.map((s) => call("GET", `/__test/advance?ms=${ms}`, { base: s.url })));
            // Events run out after 60 s: do not ask for one that may be gone by now.
            for (const k of rooms) if (ms > 900) k.waiting = false;
            continue;
          }
          request = r.below(4) === 0 ? ["DELETE", at, { token: r.pick([known.host_token, hex("0")]) }]
            : ["GET", r.pick(["/v1/rooms/%30", "/v1/join", "/v1//rooms", at, `${at}/events/`, "/V1/rooms"]), {}];
      }
      const [method, path, options] = request;
      const answer = await both(servers, method, path, { from, ...options }, `seed ${seed} step ${i}`);
      const kind = `${method} ${path.replace(/[0-9a-f]{32}/, "ID").replace(/[?].*|invites.*/, "")} ${answer.status}${answer.json?.error === "address_not_yours" ? " address_not_yours" : ""}`;
      seen.set(kind, (seen.get(kind) ?? 0) + 1);
      if (answer.status === 201) rooms.push(answer.json);
      if (answer.json?.attest_token) tokens.push({ token: answer.json.attest_token, ip: from });
      if (path === "/v1/join" && answer.status === 200) {
        known.waiting = true;
        known.joins = (known.joins ?? 0) + 1;
        if (r.below(2) === 0) {
          const read = await both(servers, "GET", `${at}/events`, { from, token: known.host_token }, `seed ${seed} step ${i} events`);
          seen.set("events after a join", (seen.get("events after a join") ?? 0) + read.json.events.length);
        }
      }
      const gone = (method === "DELETE" && answer.status === 204) || answer.json?.error === "no_such_room";
      if (gone && rooms.includes(known) && path.includes(known.room_id)) rooms.splice(rooms.indexOf(known), 1);
      if (rooms.length > 40) rooms.shift();
    }
    return seen;
  } finally {
    await Promise.all(servers.map((s) => s.stop()));
  }
}

// Every character whose normalization changes it, and what JavaScript and the C++ tables make of
// it next to combining marks. Hangul is sampled (its composition is arithmetic).
async function names(shard, shards) {
  const servers = await Promise.all([start(program), start(null)]);
  const refused = (cp) => {
    for (let i = 0; i < REFUSED_RANGES.length; i += 2) if (cp >= REFUSED_RANGES[i] && cp <= REFUSED_RANGES[i + 1]) return true;
    return false;
  };
  const chars = [];
  for (let cp = 0xa0; cp < 0x30000; ++cp) {
    if (refused(cp) || (cp >= 0xac00 && cp < 0xd7a4 && cp % 97 !== 0)) continue;
    const c = String.fromCodePoint(cp);
    if (c.normalize("NFKD") !== c || c.normalize("NFC") !== c || /\p{M}/u.test(c)) chars.push(c);
  }
  let sent = 0;
  try {
    for (let i = 5 * shard; i < chars.length; i += 5 * shards) {
      const from = `2001:db8:${(sent >> 8).toString(16)}:${(sent & 255).toString(16)}::1`;
      const text = chars.slice(i, i + 5);
      const name = [text.join("a"), text.join("\u0301"), text.join("\u0323")][(i / 5) % 3];
      const made = await both(servers, "POST", "/v1/rooms", { from, json: room(null, { name }) }, "names");
      if (made.status === 201) {
        await both(servers, "GET", `/v1/invites/${made.json.invite_code}`, { from }, "names");
        await both(servers, "DELETE", `/v1/rooms/${made.json.room_id}`, { token: made.json.host_token }, "names");
      }
      if (++sent % 500 === 0) await Promise.all(servers.map((s) => call("GET", "/__test/advance?ms=61000", { base: s.url })));
    }
    return sent;
  } finally {
    await Promise.all(servers.map((s) => s.stop()));
  }
}

const runs = await Promise.all(Array.from({ length: seeds }, (_, i) => run(i + 1)));
const named = await Promise.all([0, 1, 2, 3].map((shard) => names(shard, 4)));
const total = new Map();
for (const s of runs) for (const [k, n] of s) total.set(k, (total.get(k) ?? 0) + n);
for (const [k, n] of [...total].sort()) console.log(String(n).padStart(6), k);
console.log(`both servers agree: ${seeds} seeds of ${steps} steps, ${named.reduce((a, b) => a + b)} names`);
