// Rate limits per source address (ADR 0015 sections 5.2 and 7). Counters live in memory only, in
// a map keyed by a keyed hash of the address, and disappear with the object.

import { createHmac } from "node:crypto";
import { sourceKey } from "./address.ts";

export type Scope = "publish" | "join" | "list" | "patch" | "report";

export const LIMITS: Record<Scope, { count: number; windowMs: number }> = {
  publish: { count: 5, windowMs: 60_000 },
  join: { count: 20, windowMs: 60_000 },  // join, invite lookup and attest together
  list: { count: 60, windowMs: 60_000 },
  patch: { count: 30, windowMs: 60_000 },
  report: { count: 10, windowMs: 3_600_000 },
};

const MAX_KEYS = 10_000;

export class RateLimiter {
  key: Uint8Array;
  hits = new Map<string, { scope: Scope; times: number[] }>();
  prunedAt = 0;

  constructor(key: Uint8Array) {
    this.key = key;
  }

  hash(ip: string): string {
    return createHmac("sha256", this.key).update(sourceKey(ip)).digest("hex").slice(0, 32);
  }

  // 0 if the request is within the limit (and counted), else the seconds until one would be.
  take(scope: Scope, ip: string, now: number): number {
    const { count, windowMs } = LIMITS[scope];
    const id = `${scope}:${this.hash(ip)}`;
    let entry = this.hits.get(id);
    if (!entry) {
      if (this.hits.size >= MAX_KEYS) this.hits.delete(this.hits.keys().next().value!);
      entry = { scope, times: [] };
      this.hits.set(id, entry);
    }
    entry.times = entry.times.filter((t) => now - t < windowMs);
    if (entry.times.length >= count) return Math.max(1, Math.ceil((entry.times[0] + windowMs - now) / 1000));
    entry.times.push(now);
    return 0;
  }

  // Drops counters whose window has passed; at most one pass a second.
  prune(now: number): void {
    if (now - this.prunedAt < 1000) return;
    this.prunedAt = now;
    for (const [id, e] of this.hits) {
      e.times = e.times.filter((t) => now - t < LIMITS[e.scope].windowMs);
      if (e.times.length === 0) this.hits.delete(id);
    }
  }
}
