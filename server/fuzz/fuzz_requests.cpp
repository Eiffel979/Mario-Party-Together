// Fuzz target for the room service's request handling (ADR 0015 §5, O10, P2-73): request lines,
// query strings, headers, the strict JSON reader, every field check, names and the word filter,
// and the room store under a fuzzed sequence of requests from a few addresses over fuzzed time.
//
// An input is a list of steps: op, source, time step, length (one byte each), then that many
// bytes. Built two ways (see server/CMakeLists.txt): as a libFuzzer target with clang
// (MPT_SERVER_LIBFUZZER=ON), and always as mpt_room_fuzz_replay.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "fuzz_steps.h"
#include "mpt/net/candidates.h"
#include "mpt/server/json_in.h"
#include "mpt/server/room_service.h"
#include "seeded_random.h"

// Set by mpt_room_fuzz_replay to the index of the mutation being run (UINT64_MAX for seeds and
// corpus files), so a failed check names the case that broke it.
std::uint64_t g_mpt_fuzz_case = UINT64_MAX;

namespace {

using namespace mpt::server;
using mpt::server::fuzz::Op;

std::span<const std::uint8_t> g_input;

void check(bool ok, const std::source_location& where = std::source_location::current()) {
  if (ok) return;
  std::fprintf(stderr, "fuzz check failed: %s:%u\n", where.file_name(), static_cast<unsigned>(where.line()));
  if (g_mpt_fuzz_case != UINT64_MAX) {
    std::fprintf(stderr, "mutation index: %llu\n", static_cast<unsigned long long>(g_mpt_fuzz_case));
  }
  std::fprintf(stderr, "input (%zu bytes):", g_input.size());
  for (std::uint8_t b : g_input) std::fprintf(stderr, " %02x", static_cast<unsigned>(b));
  std::fprintf(stderr, "\n");
  std::abort();
}

mpt::net::NetAddress sourceAddress(std::uint8_t n) {
  mpt::net::NetAddress a;
  if (n % 4 == 3) {
    a.family = mpt::net::NetAddress::Family::ipv6;  // 2001:db8::/32
    a.ip = {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, static_cast<std::uint8_t>(n / 8)};
    a.ip[15] = 1;
  } else {
    a.family = mpt::net::NetAddress::Family::ipv4;
    a.ip = {192, 0, 2, static_cast<std::uint8_t>(1 + n)};
  }
  return a;
}

struct Target {
  std::string id, token, code;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  g_input = {data, size};
  RoomService service{test::SeededRandom(7)};
  std::int64_t now = 1'000'000;
  std::vector<mpt::net::NetAddress> callers;
  std::int64_t poll = 0;
  Target room;  // the newest room, so that fuzzed bodies reach the host's requests

  const std::string_view all(reinterpret_cast<const char*>(data), size);
  std::size_t at = 0;
  for (int step = 0; step < 64 && at + 4 <= size; ++step) {
    const auto op = static_cast<Op>(data[at] % static_cast<unsigned>(Op::count));
    const std::uint8_t from = data[at + 1];
    now += std::array<std::int64_t, 8>{0, 0, 1, 900, 5'000, 25'000, 46'000, 3'600'000}[data[at + 2] % 8];
    // Lengths in steps of 16 above 127, so a step can pass the 4 KiB body limit together with padding.
    const std::size_t want = data[at + 3] < 128 ? data[at + 3] : (data[at + 3] - 127) * std::size_t{16};
    at += 4;
    const std::string_view bytes = all.substr(at, want);
    at += bytes.size();

    std::string path, query, authorization = "Bearer " + room.token;
    std::string_view method = "POST";
    std::string_view body = bytes;
    std::string_view type = "application/json";
    const std::string at_room = "/v1/rooms/" + (room.id.empty() ? std::string(32, '0') : room.id);
    switch (op) {
      case Op::raw: {  // method, path, query, content type and authorization, one per line
        std::array<std::string_view, 6> part{};
        std::string_view rest = bytes;
        for (std::size_t i = 0; i < part.size(); ++i) {
          const std::size_t end = i + 1 == part.size() ? rest.size() : std::min(rest.find('\n'), rest.size());
          part[i] = rest.substr(0, end);
          rest = rest.substr(std::min(end + 1, rest.size()));
        }
        method = part[0];
        path = part[1];
        query = part[2];
        type = part[3];
        authorization = part[4];
        body = part[5];
        break;
      }
      case Op::publish: path = "/v1/rooms"; break;
      case Op::join: path = "/v1/join"; break;
      case Op::patch: method = "PATCH"; path = at_room; break;
      case Op::report: path = at_room + "/report"; break;
      case Op::events: method = "GET"; path = at_room + "/events"; query = bytes; body = {}; break;
      case Op::list: method = "GET"; path = "/v1/rooms"; query = bytes; body = {}; break;
      case Op::invite:
        method = "GET";
        path = "/v1/invites/" + (bytes.empty() ? room.code : std::string(bytes));
        body = {};
        break;
      case Op::attest: path = "/v1/attest"; break;
      case Op::close: method = "DELETE"; path = at_room; body = {}; break;
      case Op::count: break;
    }

    ApiRequest r;
    r.method = method;
    r.path = path;
    r.query = query;
    r.content_type = type;
    r.authorization = authorization;
    r.body = body;
    r.source = sourceAddress(from);
    callers.push_back(r.source.source());
    // A later look of the newest long poll, or of one it has ended.
    const std::uint8_t flags = data[at - bytes.size() - 2];
    if ((flags & 0x80) != 0) r.poll = std::max<std::int64_t>(1, (flags & 0x40) != 0 ? poll - 1 : poll);
    const ApiResponse out = service.handle(r, now);
    if (out.poll != 0) poll = out.poll;

    constexpr std::array<int, 14> kStatuses = {200, 201, 204, 400, 403, 404, 405, 409, 413, 414, 415, 422, 429, 503};
    check(std::find(kStatuses.begin(), kStatuses.end(), out.status) != kStatuses.end());
    check((out.status == 204) == out.body.empty());
    check((out.retry_after_s > 0) == (out.status == 429 && out.body.find("rate_limited") != std::string::npos));
    const bool listing = method == "GET" && path == "/v1/rooms";
    check(out.body.size() <= (listing ? kMaxListBytes : kMaxBody));
    check(service.roomCount() <= kMaxRooms && service.attestationCount() <= kMaxAttestations &&
          service.counterCount() <= RateLimiter::kMaxKeys);
    if (out.status == 204) continue;

    const auto v = nlohmann::json::parse(out.body);  // aborts the run if a response is not JSON
    check(v.at("api_version") == kApiVersion);
    if (out.status >= 400) check(v.contains("error") && v.size() <= 3);
    // Addresses are given out by a join and to the host in events, nowhere else (§7.2).
    const bool may_name_addresses = v.contains("punch_token") || v.contains("events");
    check(may_name_addresses || (!v.contains("candidates") && !v.contains("host_key")));
    // An address given out belongs to someone who has asked, for IPv6 by /64 (item 5).
    const auto own = [&](const nlohmann::json& list) {
      for (const auto& c : list) {
        const auto ip = mpt::net::parseIpLiteral(c.at("ip").get<std::string>());
        check(ip.has_value());
        check(c.at("kind") == "lan" || std::find(callers.begin(), callers.end(), ip->source()) != callers.end());
      }
    };
    if (v.contains("punch_token")) own(v.at("candidates"));
    if (v.contains("events")) {
      for (const auto& e : v.at("events")) own(e.at("candidates"));
    }
    if (listing && out.status == 200) {
      check(v.at("rooms").size() <= kMaxListed);
      for (const auto& e : v.at("rooms")) check(!e.contains("candidates") && !e.contains("host_key"));
    }
    if (out.status == 201) {
      room = {v.at("room_id").get<std::string>(), v.at("host_token").get<std::string>(),
              v.at("invite_code").get<std::string>()};
    }
  }
  // Everything that was stored runs out.
  service.expire(now + 3'600'000);
  check(service.roomCount() == 0 && service.attestationCount() == 0 && service.counterCount() == 0);
  return 0;
}
