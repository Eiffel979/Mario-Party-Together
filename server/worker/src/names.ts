// Room names (ADR 0015 section 5.4): cleaning and the basic word filter. The rules and the word
// list are data (server/data/name_filter.json, unicode_ranges.ts) shared with the C++ server.

import filter from "../../data/name_filter.json" with { type: "json" };
import { REFUSED_RANGES } from "./unicode_ranges.ts";

const LOOKALIKES = new Map<string, string[]>(Object.entries(filter.lookalikes));

function refused(cp: number): boolean {
  let lo = 0;
  let hi = REFUSED_RANGES.length / 2;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (cp > REFUSED_RANGES[2 * mid + 1]) lo = mid + 1;
    else hi = mid;
  }
  return 2 * lo < REFUSED_RANGES.length && cp >= REFUSED_RANGES[2 * lo];
}

// The name after NFC and trimming, or null if it is empty, longer than `max` Unicode scalar
// values, or holds a control, bidirectional, zero-width, private-use or unassigned character.
export function cleanName(text: string, max: number): string | null {
  for (const c of text) {
    if (refused(c.codePointAt(0)!)) return null;
  }
  const name = text.normalize("NFC").replace(/^\p{Zs}+|\p{Zs}+$/gu, "");
  const length = [...name].length;
  return length >= 1 && length <= max ? name : null;
}

interface Word {
  text: string;
  letters: boolean;  // holds a real letter, not only look-alikes ("455" is a number)
}

function blockedAs(chars: string[], choice: number): boolean {
  const words: Word[] = [{ text: "", letters: false }];
  for (const c of chars) {
    const word = words[words.length - 1];
    const cp = c.codePointAt(0)!;
    const lower = cp >= 0x41 && cp <= 0x5a ? c.toLowerCase() : c;
    const like = LOOKALIKES.get(c);
    if (lower >= "a" && lower <= "z" && lower.length === 1) {
      word.text += lower;
      word.letters = true;
    } else if (like) {
      word.text += like[Math.min(choice, like.length - 1)];
      if (cp > 0x7f) word.letters = true;
    } else if (cp < 0x300 || cp > 0x36f) {  // combining marks disappear, the rest separates
      if (word.text !== "") words.push({ text: "", letters: false });
    }
  }
  const joined: Word = { text: words.map((w) => w.text).join(""), letters: words.some((w) => w.letters) };
  if (filter.anywhere.some((b) => joined.text.includes(b))) return true;
  return [joined, ...words].some((w) => w.letters && filter.word.includes(w.text));
}

export function isBlocked(name: string): boolean {
  const chars = [...name.normalize("NFKD")];
  return blockedAs(chars, 0) || blockedAs(chars, 1);
}
