// The Worker as deployed (src/index.ts), inside the local Workers runtime, with a clock moved by
// hand and seeded ids. For the conformance suite only; it is never deployed: wrangler.toml's
// entry point is src/index.ts.
//
// Controls, the same as server/tests/test_server.cpp plus the last three:
//   header x-test-source: <ip>    the source address of this request
//   /__test/info                  what this server is
//   /__test/advance?ms=N          moves the clock, waking long polls and firing alarms in order
//   /__test/sleeping              how many long polls are waiting
//   /__test/evict                 drops the object's memory, as hibernation does
//   /__test/storage               what the object has stored
//   /__test/fail                  the object fails the next request, with the caller's address in its error

import { RoomDirectory, serve, type Env } from "../src/index.ts";
import type { ApiRequest, ApiResponse } from "../src/routes.ts";

let clock = 1_800_000_000_000;
Date.now = () => clock;

// The same stream as SeededRandom in server/tests/seeded_random.h.
let x = 1;
let seeded = false;
crypto.getRandomValues = <T extends ArrayBufferView | null>(array: T): T => {
  const out = array as unknown as Uint8Array;
  for (let i = 0; i < out.length; ++i) {
    x ^= x << 13;
    x ^= x >>> 17;
    x ^= x << 5;
    out[i] = x & 0xff;
  }
  return array;
};

export class TestDirectory extends RoomDirectory {
  failing = false;
  async fail(): Promise<void> {
    this.failing = true;
  }
  async handle(req: ApiRequest): Promise<ApiResponse> {
    if (this.failing) {
      this.failing = false;
      throw new Error(`cannot serve ${req.ip}`);
    }
    return super.handle(req);
  }
  async dueAlarm(): Promise<number | null> {
    return this.ctx.storage.getAlarm();
  }
  async fireAlarm(): Promise<void> {
    await this.ctx.storage.deleteAlarm();
    await this.alarm();
  }
  async stored(): Promise<{ rows: Record<string, unknown>; alarm: number | null }> {
    return { rows: Object.fromEntries(await this.ctx.storage.list()), alarm: await this.ctx.storage.getAlarm() };
  }
  async evict(): Promise<void> {
    await this.ctx.storage.sync();
    this.ctx.abort("test eviction");
  }
}

interface TestEnv {
  ROOMS: DurableObjectNamespace<TestDirectory>;
  SEED: string;
}

// Each long poll waits in its own request: the runtime does not let one request wake another.
const sleepers = new Set<{ at: number }>();
let busy = 0;
const tick = () => new Promise((done) => setTimeout(done, 1));

async function sleep(ms: number): Promise<void> {
  const me = { at: clock + ms };
  sleepers.add(me);
  while (clock < me.at) await tick();
  sleepers.delete(me);
}

async function settle(): Promise<void> {
  for (let quiet = 0; quiet < 2;) {
    await tick();
    quiet = busy === sleepers.size && ![...sleepers].some((s) => s.at <= clock) ? quiet + 1 : 0;
  }
}

async function advance(ms: number, env: TestEnv): Promise<void> {
  const rooms = env.ROOMS.get(env.ROOMS.idFromName("rooms"));
  const target = clock + ms;
  for (;;) {
    await settle();
    const alarm = (await rooms.dueAlarm()) ?? Infinity;
    const next = Math.min(alarm, ...[...sleepers].map((s) => s.at));
    if (next > target) break;
    clock = Math.max(clock, next);
    if (alarm <= clock) await rooms.fireAlarm();
  }
  clock = target;
}

async function control(url: URL, env: TestEnv): Promise<Response> {
  const rooms = env.ROOMS.get(env.ROOMS.idFromName("rooms"));
  switch (url.pathname) {
    case "/__test/info": return Response.json({ impl: "worker", controls: true });
    case "/__test/sleeping": return Response.json({ count: sleepers.size });
    case "/__test/storage": return Response.json(await rooms.stored());
    case "/__test/fail":
      await rooms.fail();
      return Response.json({});
    case "/__test/advance":
      await advance(Number(url.searchParams.get("ms")), env);
      return Response.json({});
    case "/__test/evict":
      await rooms.evict().catch(() => {});  // the call fails because its object is gone
      return Response.json({});
  }
  return new Response(null, { status: 404 });
}

export default {
  async fetch(request: Request, env: TestEnv): Promise<Response> {
    if (!seeded) {
      x = Number(env.SEED) >>> 0 || 1;
      seeded = true;
    }
    const url = new URL(request.url);
    if (url.pathname.startsWith("/__test/")) return control(url, env);
    const headers = new Headers(request.headers);
    headers.set("cf-connecting-ip", request.headers.get("x-test-source") ?? "127.0.0.1");
    ++busy;
    try {
      return await serve(new Request(request, { headers }), env as unknown as Env, sleep);
    } finally {
      --busy;
    }
  },
};
