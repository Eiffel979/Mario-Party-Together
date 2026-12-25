// Starting a test server and talking to one. Node's standard library only.

import { spawn } from "node:child_process";
import http from "node:http";
import https from "node:https";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";

// Reused connections: thousands of short ones would use up the machine's free ports.
const agents = { "http:": new http.Agent({ keepAlive: true }), "https:": new https.Agent({ keepAlive: true }) };

// Starts one of the two test servers. Closing its standard input stops it.
export async function start(program, seed = 1) {
  const worker = fileURLToPath(new URL("../../worker/tests/serve.mjs", import.meta.url));
  const [command, args] = program ? [program, []] : [process.execPath, [worker]];
  const child = spawn(command, [...args, "--seed", String(seed)], { stdio: ["pipe", "pipe", "inherit"] });
  const url = await new Promise((resolve, reject) => {
    child.on("error", reject);
    child.on("exit", (code) => reject(new Error(`the server exited with ${code}`)));
    createInterface({ input: child.stdout }).on("line", (l) => resolve(l.replace("listening on ", "")));
  });
  return { url, stop: () => new Promise((done) => child.on("exit", done).stdin.end()) };
}

// options: from (source address), token, json (a value to send), body (raw bytes or text), type,
// base (the server's URL).
export function call(method, path, options = {}) {
  const headers = { ...options.headers };
  let body = options.body;
  if (options.json !== undefined) body = JSON.stringify(options.json);
  if (body !== undefined) {
    body = Buffer.from(body);
    headers["content-type"] = options.type ?? "application/json";
  }
  if (method !== "GET") headers["content-length"] = body?.length ?? 0;
  if (options.from) headers["x-test-source"] = options.from;
  if (options.token !== undefined) headers.authorization = `Bearer ${options.token}`;
  const url = new URL(options.base);
  return new Promise((resolve, reject) => {
    const request = (url.protocol === "https:" ? https : http).request({
      hostname: url.hostname, port: url.port, method, path, headers, // A server may hang up after refusing a large body, so that connection is not reused.
      agent: body?.length > 4096 ? false : agents[url.protocol],
    }, async (res) => {
      const chunks = [];
      for await (const c of res) chunks.push(c);
      const bytes = Buffer.concat(chunks);
      resolve({ status: res.statusCode, headers: res.headers, bytes: bytes.length, text: bytes.toString("utf8"),
        json: bytes.length > 0 && res.headers["content-type"] === "application/json" ? JSON.parse(bytes) : null });
    });
    request.on("error", (e) => reject(new Error(`${method} ${options.base}${path}`, { cause: e })));
    request.end(body);
  });
}
