// What the conformance tests share: the server under test, a small HTTP client and valid requests.
// Node's standard library only.
//
// The server is, in this order:
//   MPT_ROOMS_URL=<base url>      a running server, for example a deployment. It has no test
//                                 controls (source address, clock), so tests needing them are skipped.
//   MPT_ROOMS_SERVER=<program>    mpt_room_test_server, the C++ server
//   neither                       the Worker in workerd (server/worker/tests/serve.mjs; run
//                                 `npm ci --ignore-scripts` in server/worker first)
// Addresses are from the documentation ranges (RFC 5737, RFC 3849).

import assert from "node:assert/strict";
import { after, test } from "node:test";
import { joiner, room } from "./requests.mjs";
import { call as callAt, start } from "./servers.mjs";

export { hex, joiner, room } from "./requests.mjs";

let base = process.env.MPT_ROOMS_URL?.replace(/\/+$/, "");
if (!base) {
  const server = await start(process.env.MPT_ROOMS_SERVER);
  base = server.url;
  after(() => server.stop());
}

// servers.mjs's call(), to the server under test.
export const call = (method, path, options = {}) => callAt(method, path, { base, ...options });

const info = await call("GET", "/__test/info");
export const controls = info.status === 200 && info.json?.controls ? info.json : null;

// A test that needs the test controls: it picks source addresses and moves the clock. Every room,
// event and one-minute counter of one test is gone before the next starts.
export function controlled(name, fn, only) {
  const missing = !controls ? "needs a test server" : only && controls.impl !== only ? `for the ${only} only` : false;
  test(name, { skip: missing }, async (t) => {
    await advance(120_000);
    await fn(t);
  });
}

// A test any server can run, a deployment included. Keep these few and gentle: a deployment sees
// one source address, so they share its rate limits.
export function anywhere(name, fn) {
  test(name, async (t) => {
    if (controls) await advance(120_000);
    await fn(t);
  });
}

export async function advance(ms) {
  const r = await call("GET", `/__test/advance?ms=${ms}`);
  assert.equal(r.status, 200);
}

// Resolves once `count` long polls are waiting.
export async function sleeping(count) {
  while ((await call("GET", "/__test/sleeping")).json.count < count) await new Promise((done) => setTimeout(done, 2));
}

let nextSource = 0;
export function source() {
  const n = nextSource++ % 750;
  return `${["192.0.2", "198.51.100", "203.0.113"][Math.floor(n / 250)]}.${(n % 250) + 1}`;
}

export async function publish(ip, changes = {}) {
  const r = await call("POST", "/v1/rooms", { from: ip, json: room(ip, changes) });
  assert.equal(r.status, 201, r.text);
  return { ...r.json, ip };
}

export function events(host, after = 0) {
  return call("GET", `/v1/rooms/${host.room_id}/events?after=${after}`, { from: host.ip, token: host.host_token });
}

// Runs an events request that finds nothing to its end, 25 s later.
export async function quietPoll(host, after = 0) {
  const poll = events(host, after);
  await sleeping(1);
  await advance(25_000);
  const r = await poll;
  assert.deepEqual(r.json, { api_version: 1, events: [] });
}

export function join(ip, changes) {
  return call("POST", "/v1/join", { from: ip, json: joiner(ip, changes) });
}

export async function list(query = "", from = source()) {
  const r = await call("GET", `/v1/rooms${query}`, { from });
  assert.equal(r.status, 200, r.text);
  return r.json;
}

export function refused(r, status, code, field) {
  assert.equal(r.status, status, r.text);
  assert.deepEqual(r.json, { api_version: 1, error: code, ...(field ? { field } : {}) });
}
