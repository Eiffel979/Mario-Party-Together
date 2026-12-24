// Runs test_entry.ts in workerd, the open-source Workers runtime, on 127.0.0.1. Prints
// "listening on http://127.0.0.1:<port>" and runs until its standard input closes. Local and
// offline: no account, no login, and miniflare's request-metadata download is off.
//
//   node server/worker/tests/serve.mjs [--seed N]

import { build } from "esbuild";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { convertV4MiniflareOptions, Miniflare } from "miniflare";

const at = process.argv.indexOf("--seed");
const seed = at > 0 ? process.argv[at + 1] : "1";
const toml = readFileSync(new URL("../wrangler.toml", import.meta.url), "utf8");
const bundle = await build({
  entryPoints: [fileURLToPath(new URL("test_entry.ts", import.meta.url))],
  bundle: true, format: "esm", target: "es2024", write: false,
  external: ["cloudflare:*", "node:*"],
});
const mf = new Miniflare(convertV4MiniflareOptions({
  host: "127.0.0.1",
  port: 0,
  cf: false,
  modules: [{ type: "ESModule", path: "test_entry.js", contents: bundle.outputFiles[0].text }],
  // As deployed, so the tests run under the same runtime behaviour.
  compatibilityDate: /^compatibility_date = "(.+)"$/m.exec(toml)[1],
  compatibilityFlags: ["nodejs_compat"],
  bindings: { SEED: seed },
  durableObjects: { ROOMS: { className: "TestDirectory", useSQLite: true } },
}));
const url = await mf.ready;
console.log(`listening on http://127.0.0.1:${url.port}`);
process.stdin.on("end", async () => {
  await mf.dispose();
  process.exit(0);
}).resume();
