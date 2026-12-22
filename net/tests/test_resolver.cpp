#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mpt/net/candidates.h"
#include "mpt/net/resolver.h"

using namespace mpt::net;

namespace {

// A lookup that waits until the test opens the gate, so the test decides when it finishes.
struct Gate {
  std::mutex m;
  std::condition_variable cv;
  bool open = false;
  std::atomic<int> started{0};
  void release() {
    {
      std::lock_guard l(m);
      open = true;
    }
    cv.notify_all();
  }
  void wait() {
    ++started;
    std::unique_lock l(m);
    cv.wait(l, [&] { return open; });
  }
};

NetAddress v4(std::uint8_t last, std::uint16_t port) {
  auto a = parseIpLiteral("192.0.2.0");
  a->ip[3] = last;
  a->port = port;
  return *a;
}

// Polls until `n` results arrived or about 5 s of real time passed (the worker is a real thread).
std::vector<Resolver::Result> drain(Resolver& r, std::size_t n, std::uint64_t now) {
  std::vector<Resolver::Result> out;
  for (int i = 0; i < 500 && out.size() < n; ++i) {
    for (auto& x : r.poll(now)) out.push_back(std::move(x));
    if (out.size() < n) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return out;
}

}  // namespace

TEST_CASE("the resolver runs lookups on its worker and hands results back through poll") {
  auto gate = std::make_shared<Gate>();
  Resolver r([gate](const std::string& host, std::uint16_t port) {
    gate->wait();
    return host == "two.example" ? std::vector<NetAddress>{v4(1, port), v4(2, port)} : std::vector<NetAddress>{};
  });
  const auto a = r.resolve("two.example", 3478, 0);
  const auto b = r.resolve("none.example", 3478, 0);
  REQUIRE(a != 0);
  REQUIRE(b != 0);
  CHECK(r.poll(0).empty());  // nothing is done yet, and poll did not wait
  CHECK(r.pending() == 2);
  gate->release();
  const auto results = drain(r, 2, 0);
  REQUIRE(results.size() == 2);
  CHECK(results[0].id == a);
  CHECK(results[0].addresses == std::vector<NetAddress>{v4(1, 3478), v4(2, 3478)});
  CHECK_FALSE(results[0].timed_out);
  CHECK(results[1].id == b);
  CHECK(results[1].addresses.empty());
  CHECK(r.pending() == 0);
}

TEST_CASE("a lookup past its deadline is reported as timed out and its late answer dropped") {
  auto gate = std::make_shared<Gate>();
  Resolver r([gate](const std::string&, std::uint16_t port) {
    gate->wait();
    return std::vector<NetAddress>{v4(9, port)};
  });
  const auto slow = r.resolve("slow.example", 1, 0, 1'000'000);
  const auto queued = r.resolve("queued.example", 1, 0, 1'000'000);
  for (int i = 0; i < 500 && gate->started == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  REQUIRE(gate->started == 1);
  CHECK(r.poll(999'999).empty());
  const auto late = r.poll(1'000'000);
  REQUIRE(late.size() == 2);
  CHECK(late[0].id == slow);
  CHECK(late[0].timed_out);
  CHECK(late[1].id == queued);
  CHECK(late[1].timed_out);
  gate->release();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(r.poll(2'000'000).empty());  // the slow lookup's answer, and the queued one never ran
  CHECK(gate->started == 1);
}

TEST_CASE("the resolver caps its queue, and destroying it never waits for a lookup") {
  auto gate = std::make_shared<Gate>();
  {
    Resolver r([gate](const std::string&, std::uint16_t) {
      gate->wait();
      return std::vector<NetAddress>{};
    });
    for (std::size_t i = 0; i < Resolver::kMaxQueued; ++i) REQUIRE(r.resolve("x.example", 1, 0) != 0);
    CHECK(r.resolve("x.example", 1, 0) == 0);
    for (int i = 0; i < 500 && gate->started == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }  // the worker is blocked in a lookup: this must return at once
  gate->release();  // the worker finishes its lookup and exits; the gate outlives it (shared)
}

TEST_CASE("the system lookup answers numeric hosts and localhost without the network") {
  const auto numeric = Resolver::systemLookup("127.0.0.1", 3478);
  REQUIRE_FALSE(numeric.empty());
  CHECK(numeric[0] == [] {
    auto a = parseIpLiteral("127.0.0.1");
    a->port = 3478;
    return *a;
  }());
  Resolver r;
  const auto id = r.resolve("localhost", 9, 0);
  REQUIRE(id != 0);
  const auto results = drain(r, 1, 0);
  REQUIRE(results.size() == 1);
  // AI_ADDRCONFIG may leave localhost out on a machine with no configured address; when it
  // answers, every address is a loopback one.
  for (const auto& a : results[0].addresses) {
    CHECK(a.port == 9);
    if (a.family == NetAddress::Family::ipv4) CHECK(a.ip[0] == 127);
  }
}

TEST_CASE("the system lookup keeps an IPv6 result's scope id") {
  // A link-local literal with interface index 1. AI_ADDRCONFIG drops IPv6 results on a machine
  // with no IPv6 address configured; when one comes back, it names its interface.
  const auto out = Resolver::systemLookup("fe80::1%1", 3478);
  if (out.empty()) MESSAGE("no IPv6 result on this machine: scope id not checked");
  for (const auto& a : out) {
    CHECK(a.family == NetAddress::Family::ipv6);
    CHECK(a.port == 3478);
    CHECK(a.scope_id == 1);
  }
}
