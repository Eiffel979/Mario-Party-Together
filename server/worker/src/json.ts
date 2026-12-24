// Strict JSON for requests (ADR 0015 section 5.2). JSON.parse is not enough: it takes duplicate
// keys, unpaired surrogates and fractions, and the C++ reference server must accept exactly the
// same bodies (server/src/json_in.cpp follows the same rules). Integers only, no duplicate keys,
// well-formed UTF-8 without a byte order mark, at most kMaxDepth nested containers.

export type Json = null | boolean | number | string | Json[] | JsonObject;
export type JsonObject = Map<string, Json>;

const MAX_DEPTH = 8;

class Malformed extends Error {}

class Parser {
  text: string;
  at = 0;
  constructor(text: string) {
    this.text = text;
  }

  fail(): never {
    throw new Malformed();
  }

  space(): void {
    for (;;) {
      const c = this.text.charCodeAt(this.at);
      if (c !== 0x20 && c !== 0x09 && c !== 0x0a && c !== 0x0d) return;
      ++this.at;
    }
  }

  word(w: string, value: Json): Json {
    if (!this.text.startsWith(w, this.at)) this.fail();
    this.at += w.length;
    return value;
  }

  value(depth: number): Json {
    this.space();
    const c = this.text[this.at];
    if (c === "{") return this.object(depth + 1);
    if (c === "[") return this.array(depth + 1);
    if (c === '"') return this.string();
    if (c === "t") return this.word("true", true);
    if (c === "f") return this.word("false", false);
    if (c === "n") return this.word("null", null);
    return this.integer();
  }

  integer(): number {
    const m = /^-?(?:0|[1-9][0-9]*)/.exec(this.text.slice(this.at, this.at + 24));
    if (!m) this.fail();
    this.at += m[0].length;
    // A digit here means a leading zero or a number too long to be in range.
    if (/[0-9.eE]/.test(this.text[this.at] ?? "")) this.fail();
    const n = Number(m[0]);
    if (!Number.isSafeInteger(n)) this.fail();
    return n === 0 ? 0 : n;
  }

  string(): string {
    let out = "";
    ++this.at;
    for (;;) {
      const c = this.text[this.at++];
      if (c === undefined || c < " ") this.fail();
      if (c === '"') break;
      if (c !== "\\") {
        out += c;
        continue;
      }
      const e = this.text[this.at++];
      const plain = e === undefined ? -1 : '"\\/bfnrt'.indexOf(e);
      if (plain >= 0) {
        out += '"\\/\b\f\n\r\t'[plain];
      } else if (e === "u") {
        const hex = this.text.slice(this.at, this.at + 4);
        if (!/^[0-9a-fA-F]{4}$/.test(hex)) this.fail();
        this.at += 4;
        out += String.fromCharCode(parseInt(hex, 16));
      } else {
        this.fail();
      }
    }
    // The raw text is well-formed, so an unpaired surrogate can only come from an escape.
    if (/[\ud800-\udbff](?![\udc00-\udfff])|(?<![\ud800-\udbff])[\udc00-\udfff]/.test(out)) this.fail();
    return out;
  }

  array(depth: number): Json[] {
    if (depth > MAX_DEPTH) this.fail();
    const out: Json[] = [];
    ++this.at;
    this.space();
    if (this.text[this.at] === "]") {
      ++this.at;
      return out;
    }
    for (;;) {
      out.push(this.value(depth));
      this.space();
      const c = this.text[this.at++];
      if (c === "]") return out;
      if (c !== ",") this.fail();
    }
  }

  object(depth: number): JsonObject {
    if (depth > MAX_DEPTH) this.fail();
    const out: JsonObject = new Map();
    ++this.at;
    this.space();
    if (this.text[this.at] === "}") {
      ++this.at;
      return out;
    }
    for (;;) {
      this.space();
      if (this.text[this.at] !== '"') this.fail();
      const key = this.string();
      if (out.has(key)) this.fail();
      this.space();
      if (this.text[this.at++] !== ":") this.fail();
      out.set(key, this.value(depth));
      this.space();
      const c = this.text[this.at++];
      if (c === "}") return out;
      if (c !== ",") this.fail();
    }
  }
}

// The request's JSON object, or null if the body is not exactly one.
export function parseObject(body: Uint8Array): JsonObject | null {
  try {
    const text = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true }).decode(body);
    const p = new Parser(text);
    const v = p.value(0);
    p.space();
    return p.at === text.length && v instanceof Map ? v : null;
  } catch {
    return null;  // malformed, or not UTF-8
  }
}
