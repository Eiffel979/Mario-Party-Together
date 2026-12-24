// IP literals in canonical text form, as the C++ side's parseIpLiteral and formatAddress
// (net/src/candidates.cpp) read and write them.

export interface Ip {
  v6: boolean;
  bytes: number[];  // 4 or 16
}

function parseV4(s: string): number[] | null {
  const parts = s.split(".");
  if (parts.length !== 4) return null;
  const out: number[] = [];
  for (const p of parts) {
    if (!/^(?:0|[1-9][0-9]{0,2})$/.test(p) || Number(p) > 255) return null;
    out.push(Number(p));
  }
  return out;
}

function parseV6(s: string): number[] | null {
  const halves = s.split("::");
  if (halves.length > 2) return null;
  const groups = (t: string): number[] | null => {
    if (t === "") return [];
    const out: number[] = [];
    for (const g of t.split(":")) {
      if (!/^[0-9a-fA-F]{1,4}$/.test(g)) return null;
      out.push(parseInt(g, 16));
    }
    return out;
  };
  const head = groups(halves[0]);
  const tail = halves.length === 2 ? groups(halves[1]) : [];
  if (!head || !tail) return null;
  const missing = 8 - head.length - tail.length;
  if (halves.length === 2 ? missing < 1 : missing !== 0) return null;
  const all = [...head, ...new Array<number>(missing).fill(0), ...tail];
  return all.flatMap((g) => [g >> 8, g & 0xff]);
}

// "192.0.2.1" or "2001:db8::1". No brackets, zones or dotted IPv6 tails. An IPv4-mapped IPv6
// address is refused: it has an IPv4 form, and one address must have one spelling.
export function parseIp(s: string): Ip | null {
  if (!s.includes(":")) {
    const b = parseV4(s);
    return b && { v6: false, bytes: b };
  }
  const b = parseV6(s);
  if (!b) return null;
  if (b.slice(0, 10).every((x) => x === 0) && b[10] === 0xff && b[11] === 0xff) return null;
  return { v6: true, bytes: b };
}

// RFC 5952 text for IPv6.
export function formatIp(ip: Ip): string {
  if (!ip.v6) return ip.bytes.join(".");
  const g: number[] = [];
  for (let k = 0; k < 8; ++k) g.push(ip.bytes[2 * k] * 256 + ip.bytes[2 * k + 1]);
  let best = -1;
  let bestLen = 1;
  for (let k = 0; k < 8; ++k) {
    let e = k;
    while (e < 8 && g[e] === 0) ++e;
    if (e - k > bestLen) {
      best = k;
      bestLen = e - k;
    }
    if (e > k) k = e;
  }
  const hex = g.map((x) => x.toString(16));
  if (best < 0) return hex.join(":");
  return `${hex.slice(0, best).join(":")}::${hex.slice(best + bestLen).join(":")}`;
}

// Never a peer: unspecified, multicast, IPv4 broadcast.
export function isUsable(ip: Ip): boolean {
  const b = ip.bytes;
  if (b.every((x) => x === 0)) return false;
  if (ip.v6) return b[0] !== 0xff;
  return b[0] !== 0 && !(b[0] >= 224 && b[0] <= 239) && !b.every((x) => x === 255);
}

// Private, link-local or loopback: the only addresses a LAN candidate may name.
export function isLocal(ip: Ip): boolean {
  const b = ip.bytes;
  if (ip.v6) {
    return (b[0] & 0xfe) === 0xfc || (b[0] === 0xfe && (b[1] & 0xc0) === 0x80) ||
      (b.slice(0, 15).every((x) => x === 0) && b[15] === 1);
  }
  return b[0] === 10 || b[0] === 127 || (b[0] === 172 && b[1] >= 16 && b[1] <= 31) ||
    (b[0] === 192 && b[1] === 168) || (b[0] === 169 && b[1] === 254);
}

// What rate limits and "the same public address" compare: the IPv4 address or the IPv6 /64, as
// NetAddress::source() in net/.
export function sourceKey(ip: string): string {
  const p = parseIp(ip);
  if (!p || !p.v6) return ip;
  return formatIp({ v6: true, bytes: p.bytes.map((x, i) => (i < 8 ? x : 0)) }) + "/64";
}

// The address the platform reported, with an IPv4-mapped one in its IPv4 form.
export function normalizeSource(text: string): string | null {
  const mapped = /^::ffff:([0-9.]+)$/i.exec(text);
  const ip = parseIp(mapped ? mapped[1] : text);
  return ip && formatIp(ip);
}
