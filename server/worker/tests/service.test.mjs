// What the HTTP conformance suite cannot reach in the Worker's room service: a full service and what
// the random source is used for. server/tests/test_room_service.cpp has the same for the C++ server.

import assert from "node:assert/strict";
import { test } from "node:test";
import { room } from "../../tests/conformance/requests.mjs";
import { MAX_ROOMS, RoomService, TTL_MS } from "../src/service.ts";

const ip = (n) => `2001:db8:${(n >> 16).toString(16)}:${(n & 0xffff).toString(16)}::1`;

function publish(service, n, now = 0) {
  const body = new TextEncoder().encode(JSON.stringify(room(null)));
  const r = service.handle({ method: "POST", path: "/v1/rooms", query: "", contentType: "application/json", authorization: "", body, ip: ip(n) }, now);
  return { status: r.status, json: JSON.parse(r.body), text: r.body };
}

function counting() {
  let x = 0;
  return (n) => Uint8Array.from({ length: n }, () => ((x = (x * 1103515245 + 12345) >>> 0) >>> 16) & 0xff);
}

test("full at 1000 rooms, and free again when they expire", () => {
  assert.equal(MAX_ROOMS, 1000);
  const service = new RoomService(counting());
  for (let i = 0; i < 1000; ++i) assert.equal(publish(service, i).status, 201, `room ${i + 1}`);
  const full = publish(service, 5000);
  assert.deepEqual([full.status, full.json], [503, { api_version: 1, error: "service_full" }]);
  assert.equal(publish(service, 5000, TTL_MS).status, 201);
  assert.equal(service.rooms.size, 1);
});

test("the room id, the code and the host token are separate random draws", () => {
  const draws = [];
  const service = new RoomService((n) => {
    const b = new Uint8Array(n).fill(draws.length + 1);
    draws.push(n);
    return b;
  });
  const { json } = publish(service, 1);
  assert.deepEqual(draws, [32, 16, 5, 32]);  // the counters' key, then the room's
  assert.equal(json.room_id, "02".repeat(16));
  assert.equal(json.host_token, "04".repeat(32));
});
