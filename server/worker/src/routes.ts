// The paths of API v1 (ADR 0015 section 5.2). Used by the Worker, which answers unknown paths
// without waking the Durable Object, and by the room service itself.

export const API_VERSION = 1;
export const MAX_BODY = 4096;    // requests, and every response but the public list
export const MAX_TARGET = 1024;  // path and query

export interface ApiRequest {
  method: string;
  path: string;
  query: string;        // without "?", still percent-encoded
  contentType: string;
  authorization: string;
  body: Uint8Array;
  ip: string;           // canonical text (address.ts)
  poll?: number;        // a later look of the long poll with this number: does not refresh the room
}

export interface ApiResponse {
  status: number;
  body: string;         // JSON, or "" for 204
  retryAfter?: number;
  // An empty events answer only: whether the long poll looks again while it waits (R15-23).
  wait?: "lobby" | "running";
  // With `wait`: the long poll's number. A new poll of the room ends the older one.
  poll?: number;
}

export type Route =
  | { name: "publish" | "list" | "attest" | "join" }
  | { name: "events" | "patch" | "close" | "report"; id: string }
  | { name: "invite"; code: string };

export function error(status: number, code: string, extra: Record<string, string | number> = {}): ApiResponse {
  return { status, body: JSON.stringify({ api_version: API_VERSION, error: code, ...extra }) };
}

export function route(method: string, path: string): Route | ApiResponse {
  const at: Record<string, Route> = {};
  const room = /^\/v1\/rooms\/([0-9a-f]{32})(\/events|\/report)?$/.exec(path);
  const invite = /^\/v1\/invites\/([0-9A-Za-z-]{1,16})$/.exec(path);
  if (path === "/v1/rooms") {
    at.POST = { name: "publish" };
    at.GET = { name: "list" };
  } else if (path === "/v1/attest") {
    at.POST = { name: "attest" };
  } else if (path === "/v1/join") {
    at.POST = { name: "join" };
  } else if (invite) {
    at.GET = { name: "invite", code: invite[1] };
  } else if (room && room[2] === "/events") {
    at.GET = { name: "events", id: room[1] };
  } else if (room && room[2] === "/report") {
    at.POST = { name: "report", id: room[1] };
  } else if (room) {
    at.PATCH = { name: "patch", id: room[1] };
    at.DELETE = { name: "close", id: room[1] };
  } else {
    return error(404, "not_found");
  }
  return Object.hasOwn(at, method) ? at[method] : error(405, "method_not_allowed");
}

// Checks that need no state, in the order the room service makes them.
export function precheck(method: string, path: string, query: string, bodySize: number): ApiResponse | null {
  if (path.length + query.length > MAX_TARGET) return error(414, "uri_too_long");
  const r = route(method, path);
  if ("status" in r) return r;
  return bodySize > MAX_BODY ? error(413, "too_large") : null;
}
