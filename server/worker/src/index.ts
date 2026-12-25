// The room-listing service players use: a Cloudflare Worker in front of one Durable Object
// (ADR 0015 section 5.5). The Worker reads requests, waits in long polls and answers unknown
// paths; the object holds the rooms (service.ts).

import { DurableObject } from "cloudflare:workers";
import { normalizeSource } from "./address.ts";
import { API_VERSION, error, MAX_BODY, precheck, type ApiRequest, type ApiResponse } from "./routes.ts";
import { HEARTBEAT_S, RoomService, type Room } from "./service.ts";

const LOOK_EVERY_MS = 5_000;  // in the lobby (R15-23)
const HOLD_MS = HEARTBEAT_S * 1000;
// Rows of rooms nobody asks about any more are deleted at most this long after they expire. Every
// request already treats them as gone; the slack only saves alarms, which count as requests.
const ALARM_SLACK_MS = 60_000;

export class RoomDirectory extends DurableObject {
  service!: RoomService;
  alarmAt: number | null = null;

  constructor(ctx: DurableObjectState, env: Env) {
    super(ctx, env);
    // Rooms are stored because the platform drops an idle object's memory after about 10 seconds,
    // which is less than the 25 seconds between a running session's requests. Rate-limit counters,
    // reporters and attest tokens are not stored and start empty then (R15-25).
    ctx.blockConcurrencyWhile(async () => {
      const stored = await ctx.storage.list<Room>({ prefix: "room:" });
      this.service = new RoomService((n) => crypto.getRandomValues(new Uint8Array(n)), stored.values());
      this.alarmAt = await ctx.storage.getAlarm();
    });
  }

  // async, so that a subclass (the tests) and the stub see one signature.
  async handle(req: ApiRequest): Promise<ApiResponse> {
    const res = this.service.handle(req, Date.now());
    this.store();
    return res;
  }

  async alarm(): Promise<void> {
    this.alarmAt = null;
    this.service.expire(Date.now());
    this.store();
  }

  store(): void {
    for (const id of this.service.changed) {
      const room = this.service.rooms.get(id);
      if (room) void this.ctx.storage.put(`room:${id}`, room);
      else void this.ctx.storage.delete(`room:${id}`);
    }
    this.service.changed.clear();
    const next = this.service.nextExpiry();
    if (next !== null && this.alarmAt === null) {
      this.alarmAt = next + ALARM_SLACK_MS;
      void this.ctx.storage.setAlarm(this.alarmAt);
    }
  }
}

export interface Env {
  ROOMS: DurableObjectNamespace<RoomDirectory>;
}

// The body, or null if it is over the limit. Never holds more than one chunk past it.
async function readBody(request: Request): Promise<Uint8Array | null> {
  const chunks: Uint8Array[] = [];
  let size = 0;
  if (request.body) {
    const reader = request.body.getReader();
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      size += value.length;
      if (size > MAX_BODY) {
        await reader.cancel();
        return null;
      }
      chunks.push(value);
    }
  }
  const out = new Uint8Array(size);
  let at = 0;
  for (const c of chunks) {
    out.set(c, at);
    at += c.length;
  }
  return out;
}

export function respond(res: ApiResponse): Response {
  const headers: Record<string, string> = { "cache-control": "no-store", "x-api-version": String(API_VERSION) };
  if (res.body !== "") headers["content-type"] = "application/json";
  if (res.retryAfter !== undefined) headers["retry-after"] = String(res.retryAfter);
  return new Response(res.body === "" ? null : res.body, { status: res.status, headers });
}

async function answer(request: Request, env: Env, sleep: (ms: number) => Promise<void>): Promise<ApiResponse> {
  // The raw path and query: URL parsing would tidy dot segments and escapes that must be refused.
  const [, target] = /^[a-z]+:\/\/[^/?#]*([^#]*)/i.exec(request.url) ?? ["", "/"];
  const mark = target.indexOf("?");
  const path = mark < 0 ? target : target.slice(0, mark);
  const query = mark < 0 ? "" : target.slice(mark + 1);
  const body = await readBody(request);
  const early = precheck(request.method, path, query, body ? body.length : MAX_BODY + 1);
  if (early) return early;
  const ip = normalizeSource(request.headers.get("cf-connecting-ip") ?? "");
  if (ip === null) return error(400, "no_source_address");

  const req: ApiRequest = {
    method: request.method, path, query, body: body!, ip,
    contentType: request.headers.get("content-type") ?? "",
    authorization: request.headers.get("authorization") ?? "",
  };
  // A new stub each time: one from before the object restarted fails every later call.
  const ask = (r: ApiRequest) => env.ROOMS.get(env.ROOMS.idFromName("rooms")).handle(r);
  let res = await ask(req);
  // The long poll waits here, never in the Durable Object (R15-23). A newer poll of the room ends it
  // at its next look, or at its end during a session: a request cannot wake another one here, and a
  // waiting Worker request costs nothing.
  const poll = res.poll;
  let waited = 0;
  while (res.wait !== undefined && waited < HOLD_MS) {
    const pause = res.wait === "lobby" ? LOOK_EVERY_MS : HOLD_MS - waited;
    await sleep(pause);
    waited += pause;
    if (res.wait === "lobby" && waited < HOLD_MS) res = await ask({ ...req, poll });
  }
  return res;
}

export async function serve(request: Request, env: Env, sleep: (ms: number) => Promise<void>): Promise<Response> {
  try {
    return respond(await answer(request, env, sleep));
  } catch {
    // The object restarted or a free-plan limit was hit. Nothing about the request is logged.
    return respond(error(503, "unavailable"));
  }
}

export default {
  fetch: (request: Request, env: Env): Promise<Response> =>
    serve(request, env, (ms) => new Promise((done) => setTimeout(done, ms))),
};
