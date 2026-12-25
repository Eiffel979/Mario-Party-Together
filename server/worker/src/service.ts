// The room-listing service's logic (ADR 0015 section 5): room store, checks, limits and expiry.
// No I/O: the caller passes the time and the random source, so the same code runs in the Durable
// Object and in the tests. server/src/room_service.cpp is the same service in C++; the two are
// held together by server/tests (conformance and differential runs), so change both.

import { timingSafeEqual } from "node:crypto";
import { formatIp, isLocal, isUsable, parseIp, sourceKey } from "./address.ts";
import { parseObject, type Json, type JsonObject } from "./json.ts";
import { RateLimiter, type Scope } from "./limits.ts";
import { cleanName, isBlocked } from "./names.ts";
import { API_VERSION, error, precheck, route, type ApiRequest, type ApiResponse, type Route } from "./routes.ts";

export const TTL_MS = 45_000;           // no events request started for this long: expired (R15-15)
export const HEARTBEAT_S = 25;          // how long an events request is held
export const EVENT_TTL_MS = 60_000;
export const ATTEST_TTL_MS = 60_000;
export const MAX_ROOMS = 1000;
export const MAX_ROOMS_PER_SOURCE = 3;
export const MAX_CANDIDATES = 4;        // R15-13
export const MAX_PENDING_EVENTS = 16;   // per room; the oldest goes first
export const EVENTS_PER_RESPONSE = 8;   // keeps the response under 4 KiB
export const MAX_ATTESTATIONS = 4096;
export const REPORTS_TO_HIDE = 3;
export const MAX_LISTED = 50;
export const MAX_LIST_BYTES = 65_536;

interface Candidate {
  kind: string;
  ip: string;
  port: number;
}

interface Seats {
  total: number;
  humans: number;
  cpus: number;
  free: number;
}

interface JoinEvent {
  seq: number;
  join_id: string;
  candidates: Candidate[];
  punch_token: string;
  at: number;
}

// Everything the Durable Object stores for a room. It holds no rate-limit counter and no
// reporter (section 7).
export interface Room {
  id: string;
  code: string;
  token: string;
  created: number;
  lastSeen: number;
  name: string;
  visibility: string;
  state: string;
  title: string;
  summary: { preset: string; options: string[] };
  seats: Seats;
  appVersion: string;
  protocolVersion: string;
  platform: string;
  dumpSha256: string;
  buildId: string;
  moduleSha256: string;
  region: string;
  nat: string;
  hostKey: string;
  password: { salt: string; verifier: string } | null;
  candidates: Candidate[];
  seen: string[];  // the host's public addresses: its request's and attested ones
  publisher: string;  // source of the publish request: counts for the open rooms whatever a PATCH says
  hidden: boolean;
  events: JoinEvent[];
  nextSeq: number;
  poll: number;    // the number of the newest long poll
}

// Thrown by the field checks below and turned into a 422.
class Invalid extends Error {
  code: string;
  field: string;
  constructor(code: string, field = "") {
    super(code);
    this.code = code;
    this.field = field;
  }
}

const HEX32 = /^[0-9a-f]{32}$/;
const HEX64 = /^[0-9a-f]{64}$/;
const BUILD_ID = /^mp[0-9]+-[0-9a-f]{16}$/;
const TITLE = /^mp(?:10|[1-9])$/;
const REGIONS = ["eu", "na", "sa", "asia", "oce", "af"];
const APP_VERSION = /^[0-9A-Za-z.+_-]{1,96}$/;
const PLATFORM = /^[a-z0-9_-]{1,32}$/;
const PROTOCOL = /^(?:0|[1-9][0-9]{0,4})\.(?:0|[1-9][0-9]{0,4})$/;
const OPTION = /^[ -~]{1,48}$/;
const KINDS = ["server_reflexive", "upnp", "manual", "lan"];
const NATS = ["unknown", "endpoint_independent", "endpoint_dependent"];
const REASONS = ["name", "cheating", "other"];
const CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

function onlyFields(o: JsonObject, allowed: readonly string[]): void {
  for (const k of o.keys()) {
    if (!allowed.includes(k)) throw new Invalid("unknown_field");
  }
}

function text(v: Json | undefined, field: string, ok: RegExp | readonly string[]): string {
  if (typeof v !== "string" || !(ok instanceof RegExp ? ok.test(v) : ok.includes(v))) throw new Invalid("invalid", field);
  return v;
}

function integer(v: Json | undefined, field: string, min: number, max: number): number {
  if (typeof v !== "number" || v < min || v > max) throw new Invalid("invalid", field);
  return v;
}

function object(v: Json | undefined, field: string, keys: readonly string[]): JsonObject {
  if (!(v instanceof Map) || v.size !== keys.length || !keys.every((k) => v.has(k))) throw new Invalid("invalid", field);
  return v;
}

function protocolVersion(v: Json | undefined): string {
  const s = text(v, "protocol_version", PROTOCOL);
  if (s.split(".").some((n) => Number(n) > 65535)) throw new Invalid("invalid", "protocol_version");
  return s;
}

function seats(v: Json | undefined): Seats {
  const o = object(v, "seats", ["total", "humans", "cpus", "free"]);
  const total = integer(o.get("total"), "seats", 1, 4);
  const humans = integer(o.get("humans"), "seats", 1, 4);
  const cpus = integer(o.get("cpus"), "seats", 0, 4);
  const free = integer(o.get("free"), "seats", 0, 4);
  if (humans + cpus + free !== total) throw new Invalid("invalid", "seats");
  return { total, humans, cpus, free };
}

function candidates(v: Json | undefined): Candidate[] {
  if (!Array.isArray(v)) throw new Invalid("invalid", "candidates");
  if (v.length > MAX_CANDIDATES) throw new Invalid("too_many_candidates");
  const out: Candidate[] = [];
  for (const item of v) {
    const o = object(item, "candidates", ["kind", "ip", "port"]);
    const kind = text(o.get("kind"), "candidates", KINDS);
    const written = o.get("ip");
    const ip = typeof written === "string" ? parseIp(written) : null;
    const port = integer(o.get("port"), "candidates", 1, 65535);
    if (!ip || !isUsable(ip) || (kind === "lan" && !isLocal(ip))) throw new Invalid("invalid", "candidates");
    const c = { kind, ip: formatIp(ip), port };
    if (!out.some((p) => p.ip === c.ip && p.port === c.port)) out.push(c);
  }
  return out;
}

function attestTokens(v: Json | undefined): string[] {
  if (v === undefined) return [];
  if (!Array.isArray(v) || v.length > 2) throw new Invalid("invalid", "attest_tokens");
  return v.map((t) => text(t, "attest_tokens", HEX64));
}

// Query parameters: percent-decoded ASCII, "+" is a plus sign, no repeats, nothing unknown.
function parameters(query: string, allowed: readonly string[]): Map<string, string> {
  const out = new Map<string, string>();
  if (query === "") return out;
  for (const part of query.split("&")) {
    const eq = part.indexOf("=");
    const key = eq < 0 ? part : part.slice(0, eq);
    if (!allowed.includes(key)) throw new Invalid("unknown_field");
    const raw = eq < 0 ? "" : part.slice(eq + 1);
    if (out.has(key) || /%(?![0-7][0-9a-fA-F])/.test(raw)) throw new Invalid("invalid", key);
    out.set(key, raw.replace(/%([0-7][0-9a-fA-F])/g, (_, h: string) => String.fromCharCode(parseInt(h, 16))));
  }
  return out;
}

function equalSecret(a: string, b: string): boolean {
  const x = new TextEncoder().encode(a);
  const y = new TextEncoder().encode(b);
  return x.length === y.length && timingSafeEqual(x, y);
}

function hex(bytes: Uint8Array): string {
  return Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");
}

// 5 random bytes as 8 Crockford base32 characters.
function codeFrom(bytes: Uint8Array): string {
  let out = "";
  let acc = 0;
  let bits = 0;
  for (const b of bytes) {
    acc = (acc << 8) | b;
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      out += CROCKFORD[(acc >> bits) & 31];
    }
    acc &= (1 << bits) - 1;
  }
  return out;
}

// What the user typed, as Crockford's decoding rules read it. Null if it is not a code.
export function normalizeCode(typed: string): string | null {
  const s = typed.replaceAll("-", "").toUpperCase().replaceAll("O", "0").replaceAll(/[IL]/g, "1");
  return s.length === 8 && [...s].every((c) => CROCKFORD.includes(c)) ? s : null;
}

function writtenCode(code: string): string {
  return `${code.slice(0, 4)}-${code.slice(4)}`;
}

function ok(status: number, body: object): ApiResponse {
  return { status, body: JSON.stringify({ api_version: API_VERSION, ...body }) };
}

const NO_CONTENT: ApiResponse = { status: 204, body: "" };

export class RoomService {
  random: (n: number) => Uint8Array;
  rooms = new Map<string, Room>();
  codes = new Map<string, string>();                  // invite code -> room id
  reporters = new Map<string, Set<string>>();         // room id -> keyed hashes (memory only)
  attestations = new Map<string, { ip: string; at: number }>();
  limiter: RateLimiter;
  changed = new Set<string>();                        // rooms to write to or delete from storage

  constructor(random: (n: number) => Uint8Array, stored: Iterable<Room> = []) {
    this.random = random;
    this.limiter = new RateLimiter(random(32));
    for (const r of stored) {
      this.rooms.set(r.id, r);
      this.codes.set(r.code, r.id);
    }
  }

  handle(req: ApiRequest, now: number): ApiResponse {
    this.expire(now);
    const early = precheck(req.method, req.path, req.query, req.body.length);
    if (early) return early;
    const r = route(req.method, req.path) as Route;
    const scope: Partial<Record<Route["name"], Scope>> = {
      publish: "publish", list: "list", invite: "join", attest: "join", join: "join", patch: "patch", report: "report",
    };
    const limited = scope[r.name];
    if (limited) {
      const wait = this.limiter.take(limited, req.ip, now);
      if (wait > 0) return { ...error(429, "rate_limited"), retryAfter: wait };
    }
    try {
      return this.dispatch(r, req, now);
    } catch (e) {
      if (!(e instanceof Invalid)) throw e;
      return error(422, e.code, e.field === "" ? {} : { field: e.field });
    }
  }

  // Drops everything whose time has passed.
  expire(now: number): void {
    for (const r of this.rooms.values()) {
      if (now - r.lastSeen >= TTL_MS) {
        this.drop(r);
      } else if (r.events.some((e) => now - e.at >= EVENT_TTL_MS)) {
        r.events = r.events.filter((e) => now - e.at < EVENT_TTL_MS);
        this.changed.add(r.id);
      }
    }
    for (const [token, a] of this.attestations) {
      if (now - a.at >= ATTEST_TTL_MS) this.attestations.delete(token);
    }
    this.limiter.prune(now);
  }

  // When the next room or join event runs out, or null if there is nothing to expire.
  nextExpiry(): number | null {
    let next: number | null = null;
    for (const r of this.rooms.values()) {
      for (const t of [r.lastSeen + TTL_MS, ...r.events.map((e) => e.at + EVENT_TTL_MS)]) {
        if (next === null || t < next) next = t;
      }
    }
    return next;
  }

  private drop(r: Room): void {
    this.rooms.delete(r.id);
    this.codes.delete(r.code);
    this.reporters.delete(r.id);
    this.changed.add(r.id);
  }

  private dispatch(r: Route, req: ApiRequest, now: number): ApiResponse {
    const wantsBody = r.name === "publish" || r.name === "join" || r.name === "patch" || r.name === "report";
    if (!wantsBody && req.body.length > 0) return error(400, "malformed");
    if (r.name !== "list" && r.name !== "events" && req.query !== "") throw new Invalid("unknown_field");
    let room: Room | undefined;
    if ("id" in r) {
      room = this.rooms.get(r.id);
      if (!room) return error(404, "no_such_room");
      if (r.name !== "report" && !equalSecret(req.authorization, `Bearer ${room.token}`)) return error(403, "forbidden");
    }
    let body: JsonObject = new Map();
    if (wantsBody) {
      if (!/^application\/json(?:; ?charset=utf-8)?$/i.test(req.contentType)) return error(415, "unsupported_media_type");
      const parsed = parseObject(req.body);
      if (!parsed) return error(400, "malformed");
      body = parsed;
    }
    switch (r.name) {
      case "publish": return this.publish(body, req, now);
      case "list": return this.list(req, now);
      case "attest": return this.attest(req, now);
      case "join": return this.join(body, req, now);
      case "invite": return this.invite(r.code, now);
      case "events": return this.events(room!, req, now);
      case "patch": return this.patch(room!, body, req);
      case "report": return this.report(room!, body, req);
      case "close":
        this.drop(room!);
        return NO_CONTENT;
    }
  }

  // The addresses this request may speak for: its own, and those its attest tokens prove (R15-22).
  private vouched(req: ApiRequest, tokens: string[]): string[] {
    const out = [req.ip];
    for (const t of tokens) {
      const a = this.attestations.get(t);
      if (a && !out.includes(a.ip)) out.push(a.ip);
    }
    return out;
  }

  private publish(b: JsonObject, req: ApiRequest, now: number): ApiResponse {
    onlyFields(b, ["name", "visibility", "title", "ruleset_summary", "seats", "app_version", "protocol_version",
      "platform", "dump_sha256", "build_id", "module_sha256", "region", "nat", "host_key", "password", "candidates",
      "attest_tokens"]);
    const rawName = b.get("name");
    if (typeof rawName !== "string") throw new Invalid("invalid", "name");
    const visibility = text(b.get("visibility"), "visibility", ["public", "unlisted"]);
    const title = text(b.get("title"), "title", TITLE);
    const summary = object(b.get("ruleset_summary"), "ruleset_summary", ["preset", "options"]);
    const rawPreset = summary.get("preset");
    const rawOptions = summary.get("options");
    if (typeof rawPreset !== "string" || !Array.isArray(rawOptions) || rawOptions.length > 8) {
      throw new Invalid("invalid", "ruleset_summary");
    }
    const options = rawOptions.map((o) => text(o, "ruleset_summary", OPTION));
    const seatCounts = seats(b.get("seats"));
    const appVersion = text(b.get("app_version"), "app_version", APP_VERSION);
    const protocol = protocolVersion(b.get("protocol_version"));
    const platform = text(b.get("platform"), "platform", PLATFORM);
    const dumpSha256 = text(b.get("dump_sha256"), "dump_sha256", HEX64);
    // The printed form (ADR 0009, ADR 0015's amendment for #189, item 5): "mp4-0123456789abcdef".
    const buildId = text(b.get("build_id"), "build_id", BUILD_ID);
    if (!buildId.startsWith(`${title}-`)) throw new Invalid("invalid", "build_id");
    const moduleSha256 = text(b.get("module_sha256"), "module_sha256", HEX64);
    const region = text(b.get("region"), "region", REGIONS);
    const nat = text(b.get("nat"), "nat", NATS);
    const hostKey = text(b.get("host_key"), "host_key", HEX64);
    let password: Room["password"] = null;
    if (b.get("password") !== null) {
      const p = object(b.get("password"), "password", ["salt", "verifier"]);
      password = { salt: text(p.get("salt"), "password", HEX32), verifier: text(p.get("verifier"), "password", HEX64) };
    }
    const offered = candidates(b.get("candidates"));
    const tokens = attestTokens(b.get("attest_tokens"));

    if (visibility === "public" && appVersion.endsWith("-dirty")) throw new Invalid("dirty_build");
    const name = cleanName(rawName, 32);
    if (name === null || isBlocked(name)) throw new Invalid("name_rejected", "name");
    const preset = cleanName(rawPreset, 48);
    if (preset === null || [preset, ...options].some(isBlocked)) throw new Invalid("name_rejected", "ruleset_summary");
    const seen = this.vouched(req, tokens);
    const own = vouchedOnly(offered, seen);
    const source = sourceKey(req.ip);
    let open = 0;
    for (const r of this.rooms.values()) {
      if (r.publisher === source || r.seen.some((ip) => sourceKey(ip) === source)) ++open;
    }
    if (open >= MAX_ROOMS_PER_SOURCE) return error(429, "too_many_rooms");
    if (this.rooms.size >= MAX_ROOMS) return error(503, "service_full");

    const id = hex(this.random(16));
    let code = codeFrom(this.random(5));
    while (this.codes.has(code)) code = codeFrom(this.random(5));
    const token = hex(this.random(32));
    const room: Room = {
      id, code, token, created: now, lastSeen: now, name, visibility, state: "lobby", title,
      summary: { preset, options }, seats: seatCounts, appVersion, protocolVersion: protocol, platform, dumpSha256,
      buildId, moduleSha256, region, nat, hostKey, password, candidates: own, seen,
      publisher: source, hidden: false, events: [], nextSeq: 1, poll: 0,
    };
    this.rooms.set(id, room);
    this.codes.set(code, id);
    this.changed.add(id);
    return ok(201, {
      room_id: id, invite_code: writtenCode(code), host_token: token, heartbeat_s: HEARTBEAT_S, ttl_s: TTL_MS / 1000,
    });
  }

  private events(r: Room, req: ApiRequest, now: number): ApiResponse {
    const after = parameters(req.query, ["after"]).get("after") ?? "0";
    if (!/^(?:0|[1-9][0-9]{0,8})$/.test(after)) throw new Invalid("invalid", "after");
    if (req.poll === undefined) {
      r.lastSeen = now;
      ++r.poll;
      this.changed.add(r.id);
    } else if (req.poll !== r.poll) {
      return ok(200, { events: [] });  // a newer poll took over
    }
    const seq = Number(after);
    if (r.events.some((e) => e.seq <= seq)) {  // the host has these
      r.events = r.events.filter((e) => e.seq > seq);
      this.changed.add(r.id);
    }
    const events = r.events.slice(0, EVENTS_PER_RESPONSE)
      .map((e) => ({ seq: e.seq, join_id: e.join_id, candidates: e.candidates, punch_token: e.punch_token }));
    if (events.length > 0) return ok(200, { events });
    return { ...ok(200, { events }), wait: r.state === "running" ? "running" : "lobby", poll: r.poll };
  }

  private patch(r: Room, b: JsonObject, req: ApiRequest): ApiResponse {
    onlyFields(b, ["seats", "state", "nat", "candidates", "attest_tokens"]);
    if (!["seats", "state", "nat", "candidates"].some((k) => b.has(k))) throw new Invalid("invalid", "body");
    const seatCounts = b.has("seats") ? seats(b.get("seats")) : r.seats;
    const state = b.has("state") ? text(b.get("state"), "state", ["lobby", "running"]) : r.state;
    const nat = b.has("nat") ? text(b.get("nat"), "nat", NATS) : r.nat;
    const offered = b.has("candidates") ? candidates(b.get("candidates")) : null;
    const tokens = attestTokens(b.get("attest_tokens"));
    if (offered) {
      const seen = this.vouched(req, tokens);
      r.candidates = vouchedOnly(offered, seen);
      r.seen = seen;
    }
    r.seats = seatCounts;
    r.state = state;
    r.nat = nat;
    this.changed.add(r.id);
    return NO_CONTENT;
  }

  private entry(r: Room, now: number): object {
    return {
      room_id: r.id, name: r.name, title: r.title, ruleset_summary: r.summary, seats: r.seats, state: r.state,
      region: r.region, app_version: r.appVersion, protocol_version: r.protocolVersion, platform: r.platform,
      dump_sha256: r.dumpSha256, build_id: r.buildId, module_sha256: r.moduleSha256,
      password_required: r.password !== null, ...(r.password ? { password_salt: r.password.salt } : {}),
      age_s: Math.floor((now - r.created) / 1000),
    };
  }

  private list(req: ApiRequest, now: number): ApiResponse {
    const q = parameters(req.query, ["title", "region", "app_version"]);
    const title = q.has("title") ? text(q.get("title"), "title", TITLE) : null;
    const region = q.has("region") ? text(q.get("region"), "region", REGIONS) : null;
    const version = q.has("app_version") ? text(q.get("app_version"), "app_version", APP_VERSION) : null;
    const matching = [...this.rooms.values()].filter((r) => r.visibility === "public" && !r.hidden &&
      (title === null || r.title === title) && (region === null || r.region === region) &&
      (version === null || r.appVersion === version));
    matching.sort((a, b) => b.created - a.created || (a.id < b.id ? -1 : 1));
    const encoder = new TextEncoder();
    const head = `{"api_version":${API_VERSION},"rooms":[`;
    let size = head.length + '],"truncated":false}'.length;
    const entries: string[] = [];
    for (const r of matching) {
      const e = JSON.stringify(this.entry(r, now));
      const bytes = encoder.encode(e).length + (entries.length > 0 ? 1 : 0);
      if (entries.length === MAX_LISTED || size + bytes > MAX_LIST_BYTES) break;
      size += bytes;
      entries.push(e);
    }
    return { status: 200, body: `${head}${entries.join(",")}],"truncated":${entries.length < matching.length}}` };
  }

  private invite(typed: string, now: number): ApiResponse {
    const code = normalizeCode(typed);
    const id = code === null ? undefined : this.codes.get(code);
    return id === undefined ? error(404, "no_such_room") : ok(200, this.entry(this.rooms.get(id)!, now));
  }

  private attest(req: ApiRequest, now: number): ApiResponse {
    if (this.attestations.size >= MAX_ATTESTATIONS) this.attestations.delete(this.attestations.keys().next().value!);
    const token = hex(this.random(32));
    this.attestations.set(token, { ip: req.ip, at: now });
    return ok(200, { attest_token: token, ttl_s: ATTEST_TTL_MS / 1000 });
  }

  private join(b: JsonObject, req: ApiRequest, now: number): ApiResponse {
    onlyFields(b, ["room_id", "invite_code", "verifier", "nat", "candidates", "attest_tokens"]);
    if (b.has("room_id") === b.has("invite_code")) throw new Invalid("invalid", "room_id");
    let id: string | undefined;
    if (b.has("room_id")) {
      id = text(b.get("room_id"), "room_id", HEX32);
    } else {
      const code = normalizeCode(text(b.get("invite_code"), "invite_code", /^[0-9A-Za-z-]{1,16}$/));
      if (code === null) throw new Invalid("invalid", "invite_code");
      id = this.codes.get(code);
    }
    const verifier = b.has("verifier") ? text(b.get("verifier"), "verifier", HEX64) : null;
    const nat = text(b.get("nat"), "nat", NATS);
    const offered = candidates(b.get("candidates"));
    const tokens = attestTokens(b.get("attest_tokens"));

    const r = id === undefined ? undefined : this.rooms.get(id);
    if (!r) return error(404, "no_such_room");
    if (r.password) {
      if (verifier === null) return error(403, "password_required");
      if (!equalSecret(verifier, r.password.verifier)) return error(403, "wrong_password");
    }
    const seen = this.vouched(req, tokens);
    const mine = vouchedOnly(offered, seen);
    const hostKeys = r.seen.map(sourceKey);
    const sameNetwork = seen.some((ip) => hostKeys.includes(sourceKey(ip)));
    if (!sameNetwork && closed(nat, mine) && closed(r.nat, r.candidates)) return error(409, "nat_blocked");
    const visible = (list: Candidate[]) => list.filter((c) => c.kind !== "lan" || sameNetwork);

    const event: JoinEvent = {
      seq: r.nextSeq++, join_id: hex(this.random(8)), candidates: visible(mine), punch_token: hex(this.random(16)),
      at: now,
    };
    r.events.push(event);
    if (r.events.length > MAX_PENDING_EVENTS) r.events.shift();
    this.changed.add(r.id);
    return ok(200, {
      join_id: event.join_id, host_key: r.hostKey, candidates: visible(r.candidates), punch_token: event.punch_token,
    });
  }

  private report(r: Room, b: JsonObject, req: ApiRequest): ApiResponse {
    onlyFields(b, ["reason"]);
    text(b.get("reason"), "reason", REASONS);
    if (!r.hidden) {
      let who = this.reporters.get(r.id);
      if (!who) this.reporters.set(r.id, who = new Set());
      who.add(this.limiter.hash(req.ip));
      if (who.size >= REPORTS_TO_HIDE) {
        r.hidden = true;
        this.reporters.delete(r.id);
        this.changed.add(r.id);
      }
    }
    return NO_CONTENT;
  }
}

// Candidates count only for an address the request can speak for, so nobody can point a peer at a
// third party (R15-13, R15-22, P2-36 amendment item 5). A foreign manual one is refused, because the
// player typed it and should learn why; foreign reflexive and UPnP ones are dropped. LAN candidates
// have their own rule. IPv6 is compared by /64: a device sends from changing temporary addresses.
// Throws before the caller has changed anything.
function vouchedOnly(list: Candidate[], seen: string[]): Candidate[] {
  const keys = seen.map(sourceKey);
  const own = list.filter((c) => c.kind === "lan" || keys.includes(sourceKey(c.ip)));
  if (list.some((c) => c.kind === "manual" && !own.includes(c))) throw new Invalid("address_not_yours", "candidates");
  return own;
}

// Section 4.3: a side whose NAT gives every peer another port, with nothing open by UPnP or by hand.
function closed(nat: string, list: Candidate[]): boolean {
  return nat === "endpoint_dependent" && !list.some((c) => c.kind === "upnp" || c.kind === "manual");
}
