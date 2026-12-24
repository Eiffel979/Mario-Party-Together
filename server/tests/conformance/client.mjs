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
import { spawn } from "node:child_process";
import http from "node:http";
import https from "node:https";
import { createInterface } from "node:readline";
import { after, test } from "node:test";
import { fileURLToPath } from "node:url";

// Starts one of the two test servers. Closing its standard input stops it.
export async function start(program, seed = 1) {
  const worker = fileURLToPath(new URL("../../worker/tests/serve.mjs", import.meta.url));
  const [command, args] = program ? [program, []] : [process.execPath, [worker]];
  const child = spawn(command, [...args, "--seed", String(seed)], { stdio: ["pipe", "pipe", "inherit"] });
  const url = await new Promise((resolve, reject) => {
    child.on("error", reject);
    child.on("exit", (code) => reject(new Error(`the server exited with ${code}`)));
    createInterface({ input: child.stdout }).on("line", (l) => resolve(l.replace("listening on ", "")));
  });
  return { url, stop: () => new Promise((done) => child.on("exit", done).stdin.end()) };
}

let base = process.env.MPT_ROOMS_URL?.replace(/\/+$/, "");
if (!base) {
  const server = await start(process.env.MPT_ROOMS_SERVER);
  base = server.url;
  after(() => server.stop());
}

// options: from (source address), token, json (a value to send), body (raw bytes or text), type,
// base (another server).
export function call(method, path, options = {}) {
  const headers = { ...options.headers };
  let body = options.body;
  if (options.json !== undefined) body = JSON.stringify(options.json);
  if (body !== undefined) {
    body = Buffer.from(body);
    headers["content-type"] = options.type ?? "application/json";
  }
  if (method !== "GET") headers["content-length"] = body?.length ?? 0;
  if (options.from) headers["x-test-source"] = options.from;
  if (options.token !== undefined) headers.authorization = `Bearer ${options.token}`;
  const url = new URL(options.base ?? base);
  return new Promise((resolve, reject) => {
    const request = (url.protocol === "https:" ? https : http).request({
      hostname: url.hostname, port: url.port, method, path, headers, agent: false,
    }, async (res) => {
      const chunks = [];
      for await (const c of res) chunks.push(c);
      const bytes = Buffer.concat(chunks);
      resolve({ status: res.statusCode, headers: res.headers, bytes: bytes.length, text: bytes.toString("utf8"),
        json: bytes.length > 0 && res.headers["content-type"] === "application/json" ? JSON.parse(bytes) : null });
    });
    request.on("error", reject);
    request.end(body);
  });
}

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

export const hex = (digit, n = 64) => digit.repeat(n);

export function room(ip, changes = {}) {
  return {
    name: "Friday party", visibility: "public", title: "mp4",
    ruleset_summary: { preset: "Star Market", options: ["20 turns", "Star cost 30"] },
    seats: { total: 4, humans: 1, cpus: 2, free: 1 },
    app_version: "0.0.0+0123456789abcdef0123456789abcdef01234567", protocol_version: "1.0", platform: "windows-x64",
    dump_sha256: hex("a"), build_id: hex("b"), module_sha256: hex("c"), region: "eu", nat: "endpoint_independent",
    host_key: hex("d"), password: null,
    candidates: ip ? [{ kind: "server_reflexive", ip, port: 40000 }] : [],
    ...changes,
  };
}

export function joiner(ip, changes = {}) {
  return { nat: "endpoint_independent", candidates: ip ? [{ kind: "server_reflexive", ip, port: 50000 }] : [], ...changes };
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
