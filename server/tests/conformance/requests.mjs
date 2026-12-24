// Valid request bodies, with changes.

export const hex = (digit, n = 64) => digit.repeat(n);

export function room(ip, changes = {}) {
  return {
    name: "Friday party", visibility: "public", title: "mp4",
    ruleset_summary: { preset: "Star Market", options: ["20 turns", "Star cost 30"] },
    seats: { total: 4, humans: 1, cpus: 2, free: 1 },
    app_version: "0.0.0+0123456789abcdef0123456789abcdef01234567", protocol_version: "1.0", platform: "windows-x64",
    dump_sha256: hex("a"), build_id: `mp4-${hex("b", 16)}`, module_sha256: hex("c"), region: "eu", nat: "endpoint_independent",
    host_key: hex("d"), password: null,
    candidates: ip ? [{ kind: "server_reflexive", ip, port: 40000 }] : [],
    ...changes,
  };
}

export function joiner(ip, changes = {}) {
  return { nat: "endpoint_independent", candidates: ip ? [{ kind: "server_reflexive", ip, port: 50000 }] : [], ...changes };
}
