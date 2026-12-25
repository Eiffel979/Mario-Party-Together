// HTTP conformance suite for the room-listing API v1 (ADR 0015 section 5.2), for both
// implementations. client.mjs says how to choose the server.
//
//   node --test server/tests/conformance/api.test.mjs

import assert from "node:assert/strict";
import {
  advance, anywhere, call, controlled, events, hex, join, joiner, list, publish, quietPoll, refused, room, sleeping, source,
} from "./client.mjs";

// The text with the hex digit at `i` changed.
const changed = (text, i) => text.slice(0, i) + (text[i] === "0" ? "1" : "0") + text.slice(i + 1);

const NO_ROOM = "0".repeat(32);

anywhere("round trip: publish, look up, join, receive the join, close", async () => {
  const host = await call("POST", "/v1/rooms", { json: room(null, {
    visibility: "unlisted", candidates: [{ kind: "lan", ip: "192.168.0.10", port: 40000 }] }) });
  assert.equal(host.status, 201, host.text);
  assert.equal(host.headers["cache-control"], "no-store");
  assert.equal(host.headers["x-api-version"], "1");
  const { room_id, invite_code, host_token, ...rest } = host.json;
  assert.deepEqual(rest, { api_version: 1, heartbeat_s: 25, ttl_s: 45 });
  assert.match(room_id, /^[0-9a-f]{32}$/);
  assert.match(host_token, /^[0-9a-f]{64}$/);
  assert.match(invite_code, /^[0-9A-HJKMNP-TV-Z]{4}-[0-9A-HJKMNP-TV-Z]{4}$/);

  const found = await call("GET", `/v1/invites/${invite_code}`);
  assert.equal(found.status, 200);
  assert.equal(found.json.room_id, room_id);

  const joined = await call("POST", "/v1/join", { json: joiner(null, {
    invite_code, candidates: [{ kind: "lan", ip: "192.168.0.7", port: 50000 }] }) });
  assert.equal(joined.status, 200, joined.text);
  assert.equal(joined.json.host_key, hex("d"));
  assert.deepEqual(joined.json.candidates, [{ kind: "lan", ip: "192.168.0.10", port: 40000 }]);
  assert.match(joined.json.join_id, /^[0-9a-f]{16}$/);
  assert.match(joined.json.punch_token, /^[0-9a-f]{32}$/);

  const got = await call("GET", `/v1/rooms/${room_id}/events?after=0`, { token: host_token });
  assert.equal(got.status, 200);
  assert.deepEqual(got.json, { api_version: 1, events: [{
    seq: 1, join_id: joined.json.join_id, candidates: [{ kind: "lan", ip: "192.168.0.7", port: 50000 }],
    punch_token: joined.json.punch_token }] });

  // Nobody can hand out an address that is not theirs.
  refused(await call("POST", "/v1/join", { json: joiner(null, {
    invite_code, candidates: [{ kind: "manual", ip: "192.0.2.10", port: 1 }] }) }), 422, "address_not_yours", "candidates");

  const closed = await call("DELETE", `/v1/rooms/${room_id}`, { token: host_token });
  assert.equal(closed.status, 204);
  assert.equal(closed.bytes, 0);
  refused(await call("GET", `/v1/invites/${invite_code}`), 404, "no_such_room");
});

anywhere("unknown paths, wrong methods and oversized requests", async () => {
  for (const path of ["/", "/v1", "/v1/rooms/", "/v2/rooms", "/v1/rooms/xyz", `/v1/rooms/${NO_ROOM}/nothing`,
    `/v1/rooms/${"A".repeat(32)}`, "/v1/invites/", "/v1/invites/ABCD%2DEFGH", "/v1/invites/ABCDEFGHJKMNPQRST"]) {
    refused(await call("GET", path), 404, "not_found");
  }
  for (const [method, path] of [["PUT", "/v1/rooms"], ["DELETE", "/v1/rooms"], ["GET", "/v1/join"], ["GET", "/v1/attest"],
    ["POST", "/v1/invites/ABCD-EFGH"], ["GET", `/v1/rooms/${NO_ROOM}`], ["POST", `/v1/rooms/${NO_ROOM}/events`],
    ["OPTIONS", "/v1/rooms"]]) {
    refused(await call(method, path), 405, "method_not_allowed");
  }
  refused(await call("GET", `/v1/rooms?title=${"a".repeat(1100)}`), 414, "uri_too_long");
  refused(await call("POST", "/v1/join", { body: " ".repeat(4097) }), 413, "too_large");
  refused(await call("POST", "/v1/join", { body: " ".repeat(60_000) }), 413, "too_large");
});

controlled("a body of exactly 4096 bytes is read, one more is not", async () => {
  const ip = source();
  const text = JSON.stringify(room(ip));
  const pad = (n) => text + " ".repeat(n - text.length);
  assert.equal((await call("POST", "/v1/rooms", { from: ip, body: pad(4096) })).status, 201);
  refused(await call("POST", "/v1/rooms", { from: ip, body: pad(4097) }), 413, "too_large");
});

controlled("malformed JSON is refused", async () => {
  const good = JSON.stringify({ reason: "name" });
  const bodies = ["", " ", "null", "[]", "1", '"x"', "{", "}", "{}}", `${good} x`, `${good}${good}`, "{'reason':'name'}",
    '{"reason":"name",}', '{"reason":"name","reason":"name"}', '{"reason" "name"}', '{reason:"name"}',
    '{"reason":"na\nme"}', '{"reason":"\\x"}', '{"reason":"\\ud800"}', '{"reason":"\\udc00\\ud800"}', '{"reason":"\\u12"}',
    '{"reason":1.0}', '{"reason":1e2}', '{"reason":01}', '{"reason":-}', '{"reason":+1}', '{"reason":9007199254740992}',
    '{"reason":123456789012345678901234567890}', '{"reason":NaN}', '{"reason":tru}', `\ufeff${good}`, `${good}\0`,
    `{"reason":${"[".repeat(8)}${"]".repeat(8)}}`, `{"reason":${"[".repeat(2000)}`, "/**/{}",
    Buffer.from([0x7b, 0x22, 0xff, 0x22, 0x3a, 0x31, 0x7d]), Buffer.from('{"reason":"\xc0\xaf"}', "latin1"),
    Buffer.from('{"reason":"\xed\xa0\x80"}', "latin1")];
  const host = await publish(source());
  const report = (options) => call("POST", `/v1/rooms/${host.room_id}/report`, { from: source(), ...options });
  for (const body of bodies) {
    const r = await report({ body });
    assert.equal(r.status, 400, `${JSON.stringify(String(body))}: ${r.text}`);
    refused(r, 400, "malformed");
  }
  for (const type of ["text/plain", "application/json; charset=latin1", "application/jsonp", ""]) {
    refused(await report({ body: good, type }), 415, "unsupported_media_type");
  }
  const spaced = ' \t\r\n{ "reason" : "\\u006eame" } ';
  assert.equal((await report({ body: spaced, type: "Application/JSON; charset=UTF-8" })).status, 204);
  refused(await call("POST", "/v1/attest", { from: source(), body: "{}" }), 400, "malformed");
});

controlled("publish refuses every bad field by name", async () => {
  const seats = (total, humans, cpus, free) => ({ total, humans, cpus, free });
  const c = (kind, ip, port = 40000) => [{ kind, ip, port }];
  const cases = {
    name: [undefined, null, 5, ["x"]],
    visibility: [undefined, "private", "PUBLIC", true],
    title: [undefined, "mp0", "mp11", "mp04", "smp", "mp4 "],
    ruleset_summary: [undefined, "x", {}, { preset: "x" }, { preset: "x", options: "y" }, { preset: 1, options: [] },
      { preset: "x", options: Array(9).fill("y") }, { preset: "x", options: ["y".repeat(49)] }, { preset: "x", options: [""] },
      { preset: "x", options: ["caf\u00e9"] }, { preset: "x", options: ["a\tb"] }, { preset: "x", options: [], extra: 1 }],
    seats: [undefined, 4, seats(4, 1, 1, 1), seats(5, 1, 2, 2), seats(4, 0, 2, 2), seats(4, 5, -1, 0), seats(0, 0, 0, 0),
      { total: 4, humans: 4 }, { ...seats(4, 1, 2, 1), x: 0 }, seats("4", 1, 2, 1)],
    app_version: [undefined, "", "1.0 beta", "x".repeat(97), "1.0\n"],
    protocol_version: [undefined, "1", "1.", "01.0", "1.0.0", "65536.0", "1.65536", 1, "1.0\n"],
    platform: [undefined, "", "Windows", "x".repeat(33)],
    dump_sha256: [undefined, hex("A"), hex("a", 63), hex("a", 65), hex("g")],
    build_id: [undefined, "", null, hex("b"), hex("b", 16), `mp4-${hex("B", 16)}`, `mp4-${hex("b", 15)}`, `mp4-${hex("b", 17)}`,
      `mp5-${hex("b", 16)}`, `mp4-${hex("b", 16)}\n`],
    module_sha256: [undefined, hex("C"), hex("c", 63), hex("c", 65), "", null, 7],
    region: [undefined, "us", "EU", ""],
    nat: [undefined, "symmetric", null],
    host_key: [undefined, hex("d", 63), null],
    password: [undefined, "secret", {}, { salt: hex("1", 32) }, { salt: hex("1", 31), verifier: hex("2") },
      { salt: hex("1", 32), verifier: hex("2", 63) }, { salt: hex("1", 32), verifier: hex("2"), x: 1 }],
    candidates: [undefined, null, {}, [null], ["192.0.2.1:1"], [{ kind: "manual", ip: "192.0.2.1" }],
      [{ kind: "manual", ip: "192.0.2.1", port: 1, x: 1 }], c("relay", "192.0.2.1"), c("manual", "192.0.2.1", 0),
      c("manual", "192.0.2.1", 65536), c("manual", "192.0.2.1", "1"), c("manual", "192.0.2.256"), c("manual", "192.0.2.01"),
      c("manual", "192.0.2"), c("manual", "192.0.2.1.1"), c("manual", "example.org"), c("manual", ""), c("manual", 3),
      c("manual", "0.0.0.0"), c("manual", "0.1.2.3"), c("manual", "224.0.0.1"), c("manual", "255.255.255.255"),
      c("manual", "::"), c("manual", "ff02::1"), c("manual", "::ffff:192.0.2.1"), c("manual", "::ffff:c000:201"),
      c("manual", "::192.0.2.1"), c("manual", "[2001:db8::1]"), c("manual", "2001:db8::1%1"), c("manual", "2001:db8:::1"),
      c("manual", "2001:db8::1::2"), c("manual", "1:2:3:4:5:6:7"), c("manual", "1:2:3:4:5:6:7:8:9"), c("manual", "1::2:3:4:5:6:7:8"),
      c("manual", ":1:2:3:4:5:6:7"), c("manual", "1:2:3:4:5:6:7:"), c("manual", "12345::1"), c("manual", " 192.0.2.1"),
      c("lan", "192.0.2.1"), c("lan", "2001:db8::1"), c("lan", "172.32.0.1")],
    attest_tokens: [null, "x", [hex("1"), hex("2"), hex("3")], [hex("1", 63)], [1]],
  };
  for (const [field, values] of Object.entries(cases)) {
    for (const value of values) {
      const ip = source();
      const r = await call("POST", "/v1/rooms", { from: ip, json: room(ip, { [field]: value }) });
      assert.equal(r.json?.field, field, `${field} = ${JSON.stringify(value)}: ${r.status} ${r.text}`);
      refused(r, 422, "invalid", field);
    }
  }
  const ip = source();
  refused(await call("POST", "/v1/rooms", { from: ip, json: room(ip, { motd: "hi" }) }), 422, "unknown_field");
  refused(await call("POST", "/v1/rooms", { from: ip, body: '{"__proto__":{"name":"x"}}' }), 422, "unknown_field");
  const five = Array.from({ length: 5 }, (_, i) => ({ kind: "manual", ip: "192.0.2.1", port: 1000 + i }));
  refused(await call("POST", "/v1/rooms", { from: ip, json: room(ip, { candidates: five }) }), 422, "too_many_candidates");
  assert.deepEqual((await list()).rooms, []);
});

controlled("the listing has every field the browser compares, and no address or key", async () => {
  const ip = source();
  const v6 = "2001:db8:1::9";
  const { attest_token } = (await call("POST", "/v1/attest", { from: v6 })).json;
  const host = await publish(ip, { attest_tokens: [attest_token], candidates: [{ kind: "server_reflexive", ip, port: 40000 },
    { kind: "manual", ip: v6, port: 40001 }, { kind: "lan", ip: "10.1.2.3", port: 40002 }] });
  await advance(3_500);
  const listed = await call("GET", "/v1/rooms", { from: source() });
  const expected = {
    room_id: host.room_id, name: "Friday party", title: "mp4",
    ruleset_summary: { preset: "Star Market", options: ["20 turns", "Star cost 30"] },
    seats: { total: 4, humans: 1, cpus: 2, free: 1 }, state: "lobby", region: "eu",
    app_version: "0.0.0+0123456789abcdef0123456789abcdef01234567", protocol_version: "1.0", platform: "windows-x64",
    dump_sha256: hex("a"), build_id: `mp4-${hex("b", 16)}`, module_sha256: hex("c"), password_required: false, age_s: 3,
  };
  assert.deepEqual(listed.json, { api_version: 1, rooms: [expected], truncated: false });
  const looked = await call("GET", `/v1/invites/${host.invite_code}`, { from: source() });
  assert.deepEqual(looked.json, { api_version: 1, ...expected });
  for (const r of [listed, looked]) {
    for (const secret of [ip, v6, "10.1.2.3", "4000", host.host_token, host.invite_code, hex("d"), "candidates", "host_key"]) {
      assert.ok(!r.text.includes(secret), `${secret} in ${r.text}`);
    }
  }
});

controlled("no refusal repeats an address or anything the caller sent", async () => {
  const ip = source();
  const host = await publish(ip, { password: { salt: hex("1", 32), verifier: hex("2") } });
  const other = source();
  for (const r of [
    await join(other, { room_id: host.room_id }),
    await join(other, { room_id: host.room_id, verifier: hex("3") }),
    await call("GET", `/v1/rooms/${host.room_id}/events`, { from: other, token: hex("4") }),
    await call("POST", "/v1/rooms", { from: other, json: room(other, { evil: "marker" }) }),
    await call("POST", "/v1/rooms", { from: other, json: room(other, { region: "marker" }) }),
  ]) {
    assert.ok(r.status >= 400);
    for (const s of [ip, other, "marker", "evil", hex("2"), hex("4")]) assert.ok(!r.text.includes(s), r.text);
  }
});

controlled("list filters", async () => {
  await publish(source(), { name: "one", region: "eu" });
  await publish(source(), { name: "two", region: "na" });
  await publish(source(), { name: "three", region: "eu", title: "mp5", build_id: `mp5-${hex("b", 16)}`, app_version: "2.0+a" });
  await publish(source(), { name: "secret", visibility: "unlisted" });
  const names = async (q) => (await list(q)).rooms.map((r) => r.name).sort();
  assert.deepEqual(await names(""), ["one", "three", "two"]);
  assert.deepEqual(await names("?region=eu"), ["one", "three"]);
  assert.deepEqual(await names("?title=mp5&region=eu"), ["three"]);
  assert.deepEqual(await names("?title=mp5&region=na"), []);
  assert.deepEqual(await names("?app_version=2.0%2Ba"), ["three"]);
  assert.deepEqual(await names("?app_version=2.0+a"), ["three"]);
  const from = source();
  for (const [q, code, field] of [["?region=xx", "invalid", "region"], ["?title=", "invalid", "title"], ["?title", "invalid", "title"],
    ["?region=eu&region=eu", "invalid", "region"], ["?region=%zz", "invalid", "region"], ["?region=%ff", "invalid", "region"],
    ["?app_version=a%20b", "invalid", "app_version"], ["?page=2", "unknown_field"], ["?&", "unknown_field"], ["?Title=mp4", "unknown_field"]]) {
    refused(await call("GET", `/v1/rooms${q}`, { from }), 422, code, field);
  }
});

controlled("the list is newest first and stops at 50 rooms", async () => {
  const made = [];
  for (let i = 0; i < 51; ++i) {
    if (i % 17 === 0) await advance(1000);  // groups of rooms with the same age
    made.push((await publish(source(), { name: `room ${i}`, region: i === 0 ? "oce" : "eu" })).room_id);
  }
  const all = await list();
  assert.equal(all.rooms.length, 50);
  assert.equal(all.truncated, true);
  const groups = [made.slice(34), made.slice(17, 34), made.slice(0, 17)].map((g) => g.sort());
  assert.deepEqual(all.rooms.map((r) => r.room_id), groups.flat().slice(0, 50));
  // Filters come before the cap: the oldest room is found although 50 newer ones exist.
  const oce = await list("?region=oce");
  assert.deepEqual([oce.rooms.map((r) => r.name), oce.truncated], [["room 0"], false]);
  const eu = await list("?region=eu");
  assert.deepEqual([eu.rooms.length, eu.truncated], [50, false]);
});

controlled("the list stops at 65536 bytes with whole rooms", async () => {
  const big = {
    name: "\u{1F3B2}".repeat(32), app_version: "9".repeat(96), platform: "p".repeat(32), protocol_version: "65535.65535",
    title: "mp10", build_id: `mp10-${hex("b", 16)}`, region: "asia", ruleset_summary: { preset: "\u{1F3B2}".repeat(48), options: Array(8).fill('"'.repeat(48)) },
    password: { salt: hex("1", 32), verifier: hex("2") },
  };
  const small = await publish(source(), { region: "oce" });
  await advance(1000);
  for (let i = 0; i < 49; ++i) await publish(source(), big);
  const r = await call("GET", "/v1/rooms", { from: source() });
  assert.equal(r.json.truncated, true);
  const entry = Buffer.byteLength(JSON.stringify(r.json.rooms[0])) + 1;
  assert.ok(r.json.rooms.length < 50 && r.bytes <= 65_536 && r.bytes + entry > 65_536, `${r.json.rooms.length} rooms, ${r.bytes} bytes`);
  assert.ok(r.json.rooms.every((x) => x.name === big.name && x.ruleset_summary.options.length === 8));
  assert.deepEqual((await list("?region=oce")).rooms.map((x) => x.room_id), [small.room_id]);
  const invite = await call("GET", `/v1/invites/${(await publish(source(), big)).invite_code}`, { from: source() });
  assert.ok(invite.bytes <= 4096, `${invite.bytes} bytes`);
});

controlled("hidden and expired rooms do not count towards the caps", async () => {
  const hosts = [];
  for (let i = 0; i < 51; ++i) hosts.push(await publish(source()));
  assert.equal((await list()).truncated, true);
  for (let i = 0; i < 3; ++i) {
    await call("POST", `/v1/rooms/${hosts[0].room_id}/report`, { from: source(), json: { reason: "name" } });
  }
  const after = await list();
  assert.deepEqual([after.rooms.length, after.truncated], [50, false]);
  await advance(45_000);
  assert.deepEqual(await list(), { api_version: 1, rooms: [], truncated: false });
});

controlled("room names: cleaning, length and the word filter", async () => {
  const accepted = {
    "  Friday  party  ": "Friday  party", "Cafe\u0301": "Caf\u00e9", "\u3000\u6771\u4eac\u3000": "\u6771\u4eac",
    "\u1112\u1161\u11ab": "\ud55c", "\u212b": "\u00c5", ["x".repeat(32)]: "x".repeat(32), ["e\u0301".repeat(32)]: "\u00e9".repeat(32),
    "\u{1F3B2} night": "\u{1F3B2} night", "Room 455": "Room 455", "Grape therapist": "Grape therapist", "Pass it on": "Pass it on",
    "Scunthorpe": "Scunthorpe", "a\u0323\u0301": "\u1ea1\u0301", "a\u0301\u0323": "\u1ea1\u0301",
  };
  for (const [sent, shown] of Object.entries(accepted)) {
    const host = await publish(source(), { name: sent });
    const got = await call("GET", `/v1/invites/${host.invite_code}`, { from: source() });
    assert.equal(got.json.name, shown);
  }
  const rejected = ["", "   ", "x".repeat(33), "\u{1F3B2}".repeat(33), "a\u0000b", "a\nb", "a\u007fb", "a\u0085b", "a\u200bb",
    "a\u200db", "a\u202eb", "a\u2066b", "a\u00adb", "\ufeffa", "a\ufe0f", "a\u2028b", "\ue000", "\ufdd0", "\u{e0041}", "\u115f",
    "\u2800", "\u0378",
    "fuck", "F U C K", "f.u-c_k", "FUCK", "f\u00fcck", "\uff46\uff55\uff43\uff4b", "fu\u0441k", "xfuckx", "sh1t", "a$$", "k k k",
    "you ass", "f\u0336uck", "b!tch", "\u24d5\u24e4\u24d2\u24da"];
  for (const name of rejected) {
    const ip = source();
    const r = await call("POST", "/v1/rooms", { from: ip, json: room(ip, { name }) });
    assert.equal(r.json.error, "name_rejected", `${JSON.stringify(name)}: ${r.text}`);
    refused(r, 422, "name_rejected", "name");
  }
  for (const ruleset_summary of [{ preset: "fuck", options: [] }, { preset: "x", options: ["ok", "sh1t"] }, { preset: "", options: [] },
    { preset: "a\u202eb", options: [] }]) {
    const ip = source();
    refused(await call("POST", "/v1/rooms", { from: ip, json: room(ip, { ruleset_summary }) }), 422, "name_rejected", "ruleset_summary");
  }
});

controlled("a -dirty build is never public", async () => {
  const ip = source();
  const json = room(ip, { app_version: "0.0.0+0123-dirty" });
  refused(await call("POST", "/v1/rooms", { from: ip, json }), 422, "dirty_build");
  assert.equal((await call("POST", "/v1/rooms", { from: ip, json: { ...json, visibility: "unlisted" } })).status, 201);
});

controlled("unlisted rooms are found only by code, typed loosely", async () => {
  const host = await publish(source(), { visibility: "unlisted" });
  assert.deepEqual((await list()).rooms, []);
  const plain = host.invite_code.replace("-", "");
  const loose = plain.toLowerCase().replaceAll("0", "o").replaceAll("1", "l");
  const from = source();
  for (const typed of [host.invite_code, plain, loose]) {
    const r = await call("GET", `/v1/invites/${typed}`, { from });
    assert.equal(r.json.room_id, host.room_id);
    assert.equal((await join(source(), { invite_code: typed })).status, 200);
  }
  for (const typed of ["UUUU-UUUU", "ABC", "AAAAAAAAA"]) refused(await call("GET", `/v1/invites/${typed}`, { from }), 404, "no_such_room");
});

controlled("password rooms: public salt, and the address only for the right verifier", async () => {
  const ip = source();
  const host = await publish(ip, { password: { salt: hex("1", 32), verifier: hex("2") } });
  const [entry] = (await list()).rooms;
  assert.deepEqual([entry.password_required, entry.password_salt], [true, hex("1", 32)]);
  assert.ok(!JSON.stringify(entry).includes(hex("2")));
  const guest = source();
  refused(await join(guest, { room_id: host.room_id }), 403, "password_required");
  for (const wrong of [hex("3"), changed(hex("2"), 0), changed(hex("2"), 63)]) {
    refused(await join(guest, { room_id: host.room_id, verifier: wrong }), 403, "wrong_password");
  }
  refused(await join(guest, { room_id: host.room_id, verifier: "short" }), 422, "invalid", "verifier");
  const good = await join(guest, { room_id: host.room_id, verifier: hex("2") });
  assert.equal(good.json.candidates[0].ip, ip);
  assert.equal((await events(host)).json.events.length, 1);  // the refused tries reached nobody
});

controlled("join refuses bad requests", async () => {
  const host = await publish(source());
  const g = source();
  refused(await join(g, {}), 422, "invalid", "room_id");
  refused(await join(g, { room_id: host.room_id, invite_code: host.invite_code }), 422, "invalid", "room_id");
  refused(await join(g, { room_id: "x" }), 422, "invalid", "room_id");
  refused(await join(g, { invite_code: "ABC" }), 422, "invalid", "invite_code");
  refused(await join(g, { invite_code: "ABCD EFGH" }), 422, "invalid", "invite_code");
  refused(await join(g, { room_id: NO_ROOM }), 404, "no_such_room");
  refused(await join(g, { invite_code: "ZZZZ-ZZZZ" }), 404, "no_such_room");
  refused(await join(g, { room_id: host.room_id, nat: undefined }), 422, "invalid", "nat");
  refused(await join(g, { room_id: host.room_id, candidates: undefined }), 422, "invalid", "candidates");
  refused(await join(g, { room_id: host.room_id, name: "me" }), 422, "unknown_field");
});

controlled("reflexive and UPnP candidates must match the request's address", async () => {
  const ip = source();
  const third = "203.0.113.254";
  const host = await publish(ip, { candidates: [{ kind: "server_reflexive", ip: third, port: 1 }, { kind: "upnp", ip, port: 2 },
    { kind: "manual", ip, port: 3 }, { kind: "server_reflexive", ip: "2001:db8::5", port: 4 }] });
  const r = await join(source(), { room_id: host.room_id });
  assert.deepEqual(r.json.candidates, [{ kind: "upnp", ip, port: 2 }, { kind: "manual", ip, port: 3 }]);
  const g = source();
  await join(g, { room_id: host.room_id, candidates: [{ kind: "upnp", ip: third, port: 9 }, { kind: "server_reflexive", ip: g, port: 8 },
    { kind: "manual", ip: g, port: 8 }] });
  assert.deepEqual((await events(host)).json.events[1].candidates, [{ kind: "server_reflexive", ip: g, port: 8 }]);
});

controlled("a manual candidate must be the caller's own address, or the whole request is refused", async () => {
  const manual = (ip, port = 9) => ({ kind: "manual", ip, port });
  const seats = { total: 4, humans: 2, cpus: 2, free: 0 };
  // IPv4 and IPv6 callers, each with an address of the other family to attest.
  for (const [ip, other, foreign] of [
    ["192.0.2.201", "2001:db8:20::1", ["192.0.2.202", "2001:db8:20::2", "192.168.0.1", "127.0.0.1"]],
    ["2001:db8:21::1", "192.0.2.203", ["2001:db8:21:1::1", "2001:db8:20:ffff::1", "192.0.2.203", "fd00::1"]],
  ]) {
    const attested = [(await call("POST", "/v1/attest", { from: other })).json.attest_token];
    const strangers = [(await call("POST", "/v1/attest", { from: "192.0.2.204" })).json.attest_token];
    const own = await publish(ip, { candidates: [manual(ip)], visibility: "unlisted" });
    const host = await publish(ip, { candidates: [manual(ip), manual(other)], attest_tokens: attested });
    const patch = (json) => call("PATCH", `/v1/rooms/${host.room_id}`, { from: ip, token: host.host_token, json });
    const guest = "198.51.100.201";
    const given = async (id) => (await join(guest, { room_id: id, candidates: [] })).json.candidates.map((c) => c.ip);
    assert.deepEqual(await given(own.room_id), [ip]);
    assert.deepEqual(await given(host.room_id), [ip, other]);
    assert.equal((await join(ip, { room_id: host.room_id, candidates: [manual(ip), manual(other)], attest_tokens: attested })).status, 200);

    // Refused wherever it stands in the list, and nothing is stored or changed.
    for (const bad of foreign) {
      for (const candidates of [[manual(bad)], [manual(ip), manual(bad)], [manual(bad), manual(ip)]]) {
        refused(await join(ip, { room_id: host.room_id, candidates }), 422, "address_not_yours", "candidates");
      }
      refused(await patch({ candidates: [manual(bad)], seats, state: "running", nat: "endpoint_dependent" }), 422, "address_not_yours", "candidates");
    }
    const third = await publish(ip, { candidates: [], visibility: "unlisted" });  // the address comes before too_many_rooms
    for (const bad of foreign.slice(0, 2)) {
      refused(await call("POST", "/v1/rooms", { from: ip, json: room(ip, { candidates: [manual(bad)] }) }), 422, "address_not_yours", "candidates");
    }
    // Someone else's token proves only someone else's address.
    refused(await patch({ candidates: [manual(other)], attest_tokens: strangers }), 422, "address_not_yours", "candidates");
    const [listed] = (await list("", "198.51.100.202")).rooms.filter((r) => r.room_id === host.room_id);
    assert.deepEqual([listed.state, listed.seats.humans], ["lobby", 1]);
    assert.deepEqual(await given(host.room_id), [ip, other]);
    assert.deepEqual((await events(host)).json.events.map((e) => e.candidates.length), [0, 2, 0]);

    assert.equal((await patch({ candidates: [manual(other), manual(ip)], attest_tokens: attested, seats })).status, 204);
    assert.deepEqual(await given(host.room_id), [other, ip]);
    for (const h of [own, host, third]) await call("DELETE", `/v1/rooms/${h.room_id}`, { token: h.host_token });
    await advance(60_000);
  }
});

controlled("IPv6 candidates of every kind may be any address in the caller's or an attested /64", async () => {
  const kinds = ["server_reflexive", "upnp", "manual"];
  const each = (ip) => kinds.map((kind, i) => ({ kind, ip, port: 100 + i }));
  const v6 = "2001:db8:30:7::1";
  const sameNet = ["2001:db8:30:7::2", "2001:db8:30:7:ffff:ffff:ffff:ffff", "2001:db8:30:7::"];
  const neighbours = ["2001:db8:30:6:ffff:ffff:ffff:ffff", "2001:db8:30:8::", "2001:db8:31:7::1"];
  const v4 = "192.0.2.205";
  const token = (await call("POST", "/v1/attest", { from: v6 })).json.attest_token;
  // The caller's own /64, then the same one attested by an IPv4 caller.
  for (const [ip, proof] of [[v6, {}], [v4, { attest_tokens: [token] }]]) {
    const host = await publish(ip, { candidates: [], visibility: "unlisted" });
    const patch = (candidates) => call("PATCH", `/v1/rooms/${host.room_id}`, { from: ip, token: host.host_token, json: { candidates, ...proof } });
    const given = async () => (await join("198.51.100.203", { room_id: host.room_id, candidates: [] })).json.candidates;
    for (const near of sameNet) {
      assert.equal((await patch(each(near))).status, 204);
      assert.deepEqual(await given(), each(near));
    }
    for (const far of neighbours) {
      const [reflexive, upnp, manual] = each(far);
      assert.equal((await patch([reflexive, upnp])).status, 204);
      assert.deepEqual(await given(), []);
      refused(await patch([manual]), 422, "address_not_yours", "candidates");
    }
    await call("DELETE", `/v1/rooms/${host.room_id}`, { token: host.host_token });
  }
  // IPv4 stays exact.
  const host = await publish(v4, { candidates: each("192.0.2.206").slice(0, 2) });
  assert.deepEqual((await join("198.51.100.204", { room_id: host.room_id, candidates: [] })).json.candidates, []);
});

controlled("an attest token vouches for the other address family for 60 s", async () => {
  const v4 = source();
  const v6 = "2001:db8:7::1";
  const both = [{ kind: "server_reflexive", ip: v4, port: 1 }, { kind: "server_reflexive", ip: "2001:DB8:7:0::1", port: 2 }];
  const a = await call("POST", "/v1/attest", { from: v6 });
  assert.equal(a.status, 200);
  assert.match(a.json.attest_token, /^[0-9a-f]{64}$/);
  assert.equal(a.json.ttl_s, 60);
  assert.ok(!a.text.includes("2001"));
  const host = await publish(v4, { candidates: both, attest_tokens: [a.json.attest_token, hex("9")] });
  const seen = async () => (await join(source(), { room_id: host.room_id })).json.candidates.map((c) => c.ip);
  assert.deepEqual(await seen(), [v4, v6]);
  const patch = (json) => call("PATCH", `/v1/rooms/${host.room_id}`, { from: v4, token: host.host_token, json });
  assert.equal((await patch({ candidates: both })).status, 204);
  assert.deepEqual(await seen(), [v4]);
  await advance(30_000);
  await events(host);  // keeps the room: the token must run out before it does
  await advance(29_999);
  assert.equal((await patch({ candidates: both, attest_tokens: [a.json.attest_token] })).status, 204);
  assert.deepEqual(await seen(), [v4, v6]);
  await advance(1);
  assert.equal((await patch({ candidates: both, attest_tokens: [a.json.attest_token] })).status, 204);
  assert.deepEqual(await seen(), [v4]);
});

controlled("LAN candidates are exchanged only behind one public address", async () => {
  const lan = (ip) => ({ kind: "lan", ip, port: 7 });
  const ip = source();
  const host = await publish(ip, { candidates: [{ kind: "manual", ip, port: 1 }, lan("192.168.0.2")] });
  const kinds = (r) => r.json.candidates.map((c) => c.kind);
  assert.deepEqual(kinds(await join(source(), { room_id: host.room_id, candidates: [lan("10.0.0.9")] })), ["manual"]);
  assert.deepEqual(kinds(await join(ip, { room_id: host.room_id, candidates: [lan("192.168.0.3")] })), ["manual", "lan"]);
  const got = (await events(host)).json.events.map((e) => e.candidates);
  assert.deepEqual(got, [[], [lan("192.168.0.3")]]);
  // IPv6 has one public address per device: the /64 counts.
  const six = await publish("2001:db8:5:6::1", { candidates: [lan("fd00::2")] });
  assert.deepEqual(kinds(await join("2001:db8:5:6::ffff", { room_id: six.room_id, candidates: [] })), ["lan"]);
  assert.deepEqual(kinds(await join("2001:db8:5:7::1", { room_id: six.room_id, candidates: [] })), []);
});

controlled("two closed NATs are refused before anyone learns an address", async () => {
  const closed = { nat: "endpoint_dependent" };
  const host = await publish(source(), closed);
  refused(await join(source(), { room_id: host.room_id, ...closed }), 409, "nat_blocked");
  assert.equal((await join(source(), { room_id: host.room_id, nat: "unknown" })).status, 200);
  assert.equal((await join(source(), { room_id: host.room_id })).status, 200);
  const open = source();
  assert.equal((await join(open, { room_id: host.room_id, ...closed, candidates: [{ kind: "upnp", ip: open, port: 5 }] })).status, 200);
  // A UPnP candidate that was dropped does not count as open.
  refused(await join(source(), { room_id: host.room_id, ...closed, candidates: [{ kind: "upnp", ip: "192.0.2.254", port: 5 }] }), 409, "nat_blocked");
  assert.equal((await join(host.ip, { room_id: host.room_id, ...closed })).status, 200);  // one household
  assert.equal((await events(host)).json.events.length, 4);
});

controlled("host requests need the host's token", async () => {
  const host = await publish(source());
  const path = `/v1/rooms/${host.room_id}`;
  for (const token of [undefined, "", hex("0"), host.host_token.slice(1), `${host.host_token}0`,
    ...[0, 34, 63].map((i) => changed(host.host_token, i))]) {
    const o = { from: host.ip, token };
    refused(await call("PATCH", path, { ...o, json: { state: "running" } }), 403, "forbidden");
    refused(await call("DELETE", path, o), 403, "forbidden");
    refused(await call("GET", `${path}/events`, o), 403, "forbidden");  // last: it would wait if let in
  }
  const other = await publish(source());
  refused(await call("DELETE", path, { token: other.host_token }), 403, "forbidden");
  for (const [method, p] of [["GET", `/v1/rooms/${NO_ROOM}/events`], ["DELETE", `/v1/rooms/${NO_ROOM}`], ["PATCH", `/v1/rooms/${NO_ROOM}`]]) {
    refused(await call(method, p, { token: host.host_token }), 404, "no_such_room");
  }
  assert.equal((await list()).rooms.length, 2);
});

controlled("PATCH changes seats and state, all or nothing", async () => {
  const host = await publish(source());
  const patch = (json) => call("PATCH", `/v1/rooms/${host.room_id}`, { from: host.ip, token: host.host_token, json });
  const full = { total: 4, humans: 2, cpus: 2, free: 0 };
  assert.equal((await patch({ seats: full, state: "running" })).status, 204);
  let [r] = (await list()).rooms;
  assert.deepEqual([r.seats, r.state], [full, "running"]);
  refused(await patch({ seats: { total: 4, humans: 1, cpus: 2, free: 1 }, state: "paused" }), 422, "invalid", "state");
  refused(await patch({}), 422, "invalid", "body");
  refused(await patch({ attest_tokens: [] }), 422, "invalid", "body");
  refused(await patch({ name: "new" }), 422, "unknown_field");
  refused(await patch({ nat: "x" }), 422, "invalid", "nat");
  [r] = (await list()).rooms;
  assert.deepEqual([r.seats, r.state], [full, "running"]);
});

controlled("a room lives while events requests start, and expires 45 s after the last", async () => {
  const host = await publish(source());
  await advance(44_999);
  assert.equal((await list()).rooms.length, 1);
  await quietPoll(host);
  // Only the start counts: 45 s after it the room is gone, although the poll ended 20 s ago. A
  // PATCH does not keep it either.
  await advance(19_999);
  assert.equal((await call("PATCH", `/v1/rooms/${host.room_id}`, { token: host.host_token, json: { state: "lobby" } })).status, 204);
  await advance(1);
  assert.deepEqual((await list()).rooms, []);
  refused(await events(host), 404, "no_such_room");
  refused(await call("GET", `/v1/invites/${host.invite_code}`, { from: source() }), 404, "no_such_room");
  refused(await join(source(), { room_id: host.room_id }), 404, "no_such_room");
});

controlled("the long poll: 5 s looks in the lobby, one look in a session, 25 s at most", async () => {
  const host = await publish(source());
  let done = false;
  let poll = events(host);
  void poll.then(() => (done = true));
  await sleeping(1);
  await join(source(), { room_id: host.room_id });
  await advance(4_999);
  assert.equal(done, false);
  await advance(1);
  assert.equal((await poll).json.events[0].seq, 1);

  assert.equal((await call("PATCH", `/v1/rooms/${host.room_id}`, { token: host.host_token, json: { state: "running" } })).status, 204);
  done = false;
  poll = events(host, 1);
  void poll.then(() => (done = true));
  await sleeping(1);
  await join(source(), { room_id: host.room_id });
  await advance(24_999);
  assert.equal(done, false);
  await advance(1);
  assert.deepEqual((await poll).json.events, []);
  assert.equal((await events(host, 1)).json.events[0].seq, 2);  // the next request has it at once
});

controlled("a room has one waiting poll: a new one ends the older with an empty answer", async () => {
  const host = await publish(source());
  for (const state of ["lobby", "running"]) {
    assert.equal((await call("PATCH", `/v1/rooms/${host.room_id}`, { token: host.host_token, json: { state } })).status, 204);
    const after = state === "lobby" ? 0 : 1;
    let ended = false;
    const older = events(host, after).then((r) => ((ended = true), r));
    await sleeping(1);
    const newer = events(host, after);
    // The C++ server ends the older at once, the Worker at its next look (server/README.md).
    for (;;) {
      const wanted = ended ? 1 : 2;
      if ((await call("GET", "/__test/sleeping")).json.count >= wanted) break;
    }
    await join(source(), { room_id: host.room_id });
    await advance(state === "lobby" ? 5_000 : 25_000);
    assert.deepEqual((await older).json, { api_version: 1, events: [] });
    const got = (await newer).json.events.map((e) => e.seq);
    assert.deepEqual(got, state === "lobby" ? [1] : []);  // in a session the next request has it
  }
  assert.deepEqual((await events(host, 1)).json.events.map((e) => e.seq), [2]);
});

controlled("a poll waiting on a room that closes ends with 404", async () => {
  const host = await publish(source());
  const poll = events(host);
  await sleeping(1);
  await call("DELETE", `/v1/rooms/${host.room_id}`, { token: host.host_token });
  await advance(5_000);
  refused(await poll, 404, "no_such_room");
});

controlled("events: acknowledged by `after`, expired after 60 s, in batches under 4 KiB", async () => {
  const host = await publish(source());
  const guest = "2001:db8:1111:2222:3333:4444:5555:6660";
  const wide = Array.from({ length: 4 }, (_, i) => ({ kind: "server_reflexive", ip: guest, port: 65535 - i }));
  for (let i = 0; i < 18; ++i) assert.equal((await join(guest, { room_id: host.room_id, candidates: wide })).status, 200);
  let r = await events(host);  // 16 are kept, the oldest went first
  assert.deepEqual(r.json.events.map((e) => e.seq), [3, 4, 5, 6, 7, 8, 9, 10]);
  assert.ok(r.bytes <= 4096, `${r.bytes} bytes`);
  r = await events(host, 10);
  assert.deepEqual(r.json.events.map((e) => e.seq), [11, 12, 13, 14, 15, 16, 17, 18]);
  assert.deepEqual((await events(host, 5)).json.events.map((e) => e.seq), [11, 12, 13, 14, 15, 16, 17, 18]);  // 6-10 are gone
  for (const bad of ["-1", "x", "01", "1.0", "", "9999999999"]) refused(await events(host, bad), 422, "invalid", "after");
  await advance(40_000);
  assert.equal((await events(host, 10)).json.events.length, 8);
  await advance(20_000);
  await quietPoll(host, 10);
});

controlled("limits per address: publish 5 a minute and 3 open rooms", async () => {
  const ip = source();
  const post = () => call("POST", "/v1/rooms", { from: ip, json: room(ip) });
  const hosts = [];
  for (let i = 0; i < 3; ++i) hosts.push((await post()).json);
  refused(await post(), 429, "too_many_rooms");
  await call("DELETE", `/v1/rooms/${hosts[0].room_id}`, { token: hosts[0].host_token });
  assert.equal((await post()).status, 201);
  const r = await post();
  refused(r, 429, "rate_limited");
  assert.equal(r.headers["retry-after"], "60");
  assert.equal((await call("POST", "/v1/rooms", { from: source(), json: room(null) })).status, 201);
  await advance(59_999);
  refused(await post(), 429, "rate_limited");
  await advance(1);
  assert.equal((await post()).status, 201);
});

controlled("open rooms count for the publisher and every address seen, whatever a PATCH changes", async () => {
  const [v4, v6] = [source(), "2001:db8:40::1"];
  const post = (from) => call("POST", "/v1/rooms", { from, json: room(null) });
  const patch = (host, from, json) => call("PATCH", `/v1/rooms/${host.room_id}`, { from, token: host.host_token, json });
  for (let i = 0; i < 3; ++i) {
    const host = (await post(v4)).json;
    for (const json of [{ candidates: [] }, { candidates: [], attest_tokens: [hex("9")] }]) assert.equal((await patch(host, v6, json)).status, 204);
  }
  refused(await post(v4), 429, "too_many_rooms");
  refused(await post("2001:db8:40::2"), 429, "too_many_rooms");  // the address the PATCH came from

  const [a, b] = [source(), source()];
  for (let i = 0; i < 3; ++i) {
    const token = (await call("POST", "/v1/attest", { from: b })).json.attest_token;
    assert.equal((await call("POST", "/v1/rooms", { from: a, json: room(null, { attest_tokens: [token] }) })).status, 201);
  }
  refused(await post(b), 429, "too_many_rooms");  // attested when the rooms were published
});

controlled("a refused PATCH does not make its caller's address the room's", async () => {
  const [ip, other] = [source(), source()];
  const lan = (n) => ({ kind: "lan", ip: `192.168.0.${n}`, port: 7 });
  const manual = { kind: "manual", ip: "192.0.2.250", port: 9 };
  const kinds = async (from, host) => (await join(from, { room_id: host.room_id, candidates: [] })).json.candidates.map((c) => c.kind);
  const hosts = [];
  for (let i = 0; i < 3; ++i) hosts.push(await publish(ip, { candidates: [lan(2)] }));
  for (const host of hosts) {
    refused(await call("PATCH", `/v1/rooms/${host.room_id}`, { from: other, token: host.host_token, json: { candidates: [manual] } }),
      422, "address_not_yours", "candidates");
  }
  assert.deepEqual(await kinds(ip, hosts[0]), ["lan"]);  // still one household with the publisher
  assert.deepEqual(await kinds(other, hosts[0]), []);
  assert.equal((await call("POST", "/v1/rooms", { from: other, json: room(null) })).status, 201);  // none of the three counts here
});

controlled("limits per address: PATCH 30 a minute", async () => {
  const host = await publish(source());
  const patch = (from, token = host.host_token) => call("PATCH", `/v1/rooms/${host.room_id}`, { from, token, json: { state: "lobby" } });
  for (let i = 0; i < 30; ++i) assert.equal((await patch(host.ip)).status, 204);
  const r = await patch(host.ip);
  refused(r, 429, "rate_limited");
  assert.equal(r.headers["retry-after"], "60");
  const g = source();
  for (let i = 0; i < 30; ++i) refused(await patch(g, hex("0")), 403, "forbidden");
  refused(await patch(g, hex("0")), 429, "rate_limited");  // guesses count too
  assert.equal((await patch(source())).status, 204);
});

controlled("limits per address: join, invite and attest share 20 a minute", async () => {
  const host = await publish(source());
  const g = source();
  for (let i = 0; i < 7; ++i) {
    assert.equal((await call("GET", `/v1/invites/${host.invite_code}`, { from: g })).status, 200);
    assert.equal((await call("POST", "/v1/attest", { from: g })).status, 200);
    if (i < 6) assert.equal((await join(g, { room_id: host.room_id })).status, 200);
  }
  for (const r of [await join(g, { room_id: host.room_id }), await call("POST", "/v1/attest", { from: g }),
    await call("GET", `/v1/invites/${host.invite_code}`, { from: g })]) refused(r, 429, "rate_limited");
  assert.equal((await list("", g)).rooms.length, 1);  // the list has its own limit
});

controlled("limits per address: list 60 a minute, report 10 an hour, IPv6 by /64", async () => {
  for (let i = 0; i < 60; ++i) await list("", `2001:db8:9:9::${i + 1}`);
  refused(await call("GET", "/v1/rooms", { from: "2001:db8:9:9:ffff::1" }), 429, "rate_limited");
  await list("", "2001:db8:9:a::1");

  const host = await publish(source());
  const ip = source();
  const report = (id = NO_ROOM) => call("POST", `/v1/rooms/${id}/report`, { from: ip, json: { reason: "other" } });
  for (let i = 0; i < 10; ++i) assert.equal((await report(host.room_id)).status, 204);
  const r = await report(host.room_id);
  refused(r, 429, "rate_limited");
  assert.equal(r.headers["retry-after"], "3600");
  await advance(3_599_000);
  refused(await report(), 429, "rate_limited");
  await advance(1_000);
  refused(await report(), 404, "no_such_room");
});

controlled("three different reporters hide a room, but its code still works", async () => {
  const host = await publish(source());
  const report = (from, reason = "name") => call("POST", `/v1/rooms/${host.room_id}/report`, { from, json: { reason } });
  const [a, b, c] = [source(), source(), source()];
  refused(await report(a, "rude"), 422, "invalid", "reason");
  refused(await call("POST", `/v1/rooms/${host.room_id}/report`, { from: a, json: { reason: "name", text: "x" } }), 422, "unknown_field");
  for (const from of [a, a, a, b, b]) assert.equal((await report(from)).status, 204);
  assert.equal((await list()).rooms.length, 1);
  assert.equal((await report(c, "cheating")).status, 204);
  assert.deepEqual((await list()).rooms, []);
  assert.equal((await call("GET", `/v1/invites/${host.invite_code}`, { from: source() })).status, 200);
  assert.equal((await join(source(), { invite_code: host.invite_code })).status, 200);
});

// The Worker's storage and memory (section 7.3, R15-25).

const storage = async () => (await call("GET", "/__test/storage")).json;

controlled("the object stores rooms only: no counter, reporter or attest token", async () => {
  const host = await publish(source());
  const [a, b] = [source(), source()];
  await call("POST", "/v1/attest", { from: a });
  for (const from of [a, b]) await call("POST", `/v1/rooms/${host.room_id}/report`, { from, json: { reason: "name" } });
  await join(a, { room_id: host.room_id });
  const { rows, alarm } = await storage();
  assert.deepEqual(Object.keys(rows), [`room:${host.room_id}`]);
  assert.ok(alarm > 0);
  assert.deepEqual(Object.keys(rows[`room:${host.room_id}`]).sort(), ["appVersion", "buildId", "candidates", "code", "created",
    "dumpSha256", "events", "hidden", "hostKey", "id", "lastSeen", "moduleSha256", "name", "nat", "nextSeq", "password", "platform", "poll",
    "protocolVersion", "publisher", "region", "seats", "seen", "state", "summary", "title", "token", "visibility"]);
  assert.ok(!JSON.stringify(rows).includes(b), "a reporter's address was stored");
  await call("DELETE", `/v1/rooms/${host.room_id}`, { token: host.host_token });
  assert.deepEqual((await storage()).rows, {});
}, "worker");

controlled("rooms survive the object losing its memory, counters do not", async () => {
  const host = await publish(source());
  const g = source();
  for (let i = 0; i < 20; ++i) await call("POST", "/v1/attest", { from: g });
  refused(await join(g, { room_id: host.room_id }), 429, "rate_limited");
  await call("GET", "/__test/evict");
  const joined = await join(g, { room_id: host.room_id });
  assert.equal(joined.status, 200, joined.text);
  await call("GET", "/__test/evict");
  assert.equal((await events(host)).json.events[0].join_id, joined.json.join_id);
  assert.equal((await list()).rooms.length, 1);
}, "worker");

controlled("a room keeps its state, heartbeat, hiding and code when the object loses its memory", async () => {
  const evict = () => call("GET", "/__test/evict");
  const host = await publish(source());
  const patch = (json) => call("PATCH", `/v1/rooms/${host.room_id}`, { from: host.ip, token: host.host_token, json });
  const seats = { total: 4, humans: 3, cpus: 1, free: 0 };
  assert.equal((await patch({ state: "running", seats })).status, 204);
  await evict();
  const [r] = (await list()).rooms;
  assert.deepEqual([r.state, r.seats], ["running", seats]);

  // The heartbeat: 45 s count from the last events request, not from the publishing.
  await advance(30_000);
  await quietPoll(host);
  await evict();
  await advance(19_999);
  assert.equal((await list()).rooms.length, 1);
  await quietPoll(host);

  for (let i = 0; i < 3; ++i) {
    await call("POST", `/v1/rooms/${host.room_id}/report`, { from: source(), json: { reason: "name" } });
  }
  await evict();
  assert.deepEqual((await list()).rooms, []);
  const typed = host.invite_code.toLowerCase();
  assert.equal((await call("GET", `/v1/invites/${typed}`, { from: source() })).json.room_id, host.room_id);
  assert.equal((await join(source(), { invite_code: typed })).status, 200);
  await evict();
  await advance(20_000);
  refused(await call("GET", `/v1/invites/${typed}`, { from: source() }), 404, "no_such_room");
}, "worker");

controlled("open rooms are counted and a waiting poll is ended across a loss of memory", async () => {
  const ip = source();
  const hosts = [];
  for (let i = 0; i < 3; ++i) hosts.push(await publish(ip));
  const patch = (host, state) => call("PATCH", `/v1/rooms/${host.room_id}`, { from: "2001:db8:41::1", token: host.host_token, json: { candidates: [], state } });
  for (const host of hosts) assert.equal((await patch(host, "lobby")).status, 204);
  await call("GET", "/__test/evict");  // the counters are gone, the rooms are not
  refused(await call("POST", "/v1/rooms", { from: ip, json: room(ip) }), 429, "too_many_rooms");

  const older = events(hosts[0]);
  await sleeping(1);
  await call("GET", "/__test/evict");
  const newer = events(hosts[0]);
  await sleeping(2);
  await join(source(), { room_id: hosts[0].room_id });
  await advance(5_000);
  assert.deepEqual((await older).json.events, []);
  assert.equal((await newer).json.events.length, 1);
}, "worker");

controlled("a failure is a 503 that says nothing about the caller", async () => {
  const ip = "192.0.2.77";
  for (const [method, path, json] of [["GET", "/v1/rooms"], ["POST", "/v1/rooms", room(ip)]]) {
    await call("GET", "/__test/fail");
    const r = await call(method, path, { from: ip, json });
    refused(r, 503, "unavailable");
    assert.ok(!JSON.stringify(r.headers).includes(ip));
  }
  assert.equal((await list()).rooms.length, 0);
}, "worker");

controlled("rows of rooms and events are deleted without any request, at most 60 s late", async () => {
  const host = await publish(source());
  await join(source(), { room_id: host.room_id });
  await call("GET", "/__test/evict");
  await advance(105_000);
  assert.deepEqual(await storage(), { rows: {}, alarm: null });
}, "worker");
