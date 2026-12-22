// UpnpPortMapper over a fake router (no network, no real gateway).

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "mpt/net/upnp.h"

using namespace mpt::net;

namespace {

struct FakeRouter final : IUpnpBackend {
  std::mutex m;
  std::condition_variable cv;
  bool gated = false;      // add() waits until release()
  bool has_gateway = true;
  std::uint32_t grant_lease_s = 100;
  std::uint16_t external_port = 50000;
  std::array<std::uint8_t, 4> external_ip = {198, 51, 100, 20};
  std::string gateway = "fake";
  int adds = 0;
  std::uint32_t asked_lease_s = 0;
  std::vector<std::uint16_t> removed;  // external ports
  std::set<std::uint16_t> active;      // external ports mapped now

  std::optional<Mapping> add(std::uint16_t internal_port, std::uint32_t lease_s) override {
    std::unique_lock l(m);
    ++adds;
    cv.notify_all();
    cv.wait(l, [&] { return !gated; });
    asked_lease_s = lease_s;  // checked on the test thread
    if (!has_gateway) return std::nullopt;
    Mapping mp;
    mp.external.family = NetAddress::Family::ipv4;
    std::copy(external_ip.begin(), external_ip.end(), mp.external.ip.begin());
    mp.external.port = external_port;
    mp.internal_port = internal_port;
    mp.lease_s = grant_lease_s;
    mp.gateway = gateway;
    active.insert(mp.external.port);
    return mp;
  }
  void remove(const Mapping& mp) override {
    std::lock_guard l(m);
    removed.push_back(mp.external.port);
    active.erase(mp.external.port);
    cv.notify_all();
  }
  void release() {
    {
      std::lock_guard l(m);
      gated = false;
    }
    cv.notify_all();
  }
  // Waits (real time, the worker is a thread) until pred holds; false after about 5 s.
  bool waitFor(const std::function<bool()>& pred) {
    std::unique_lock l(m);
    return cv.wait_for(l, std::chrono::seconds(5), pred);
  }
};

constexpr std::uint64_t kS = 1'000'000;

// Polls at `now` until the mapper leaves `mapping` (or about 5 s of real time).
void settle(UpnpPortMapper& mapper, std::uint64_t now) {
  for (int i = 0; i < 500; ++i) {
    mapper.poll(now);
    if (mapper.state() != UpnpPortMapper::State::mapping) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

// Polls at `now` for `ms` of real time, so finished work is collected.
void pump(UpnpPortMapper& mapper, std::uint64_t now, int ms = 100) {
  for (int i = 0; i < ms / 5; ++i) {
    mapper.poll(now);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

}  // namespace

TEST_CASE("a UPnP mapping becomes a upnp candidate, and stop removes it") {
  auto router = std::make_shared<FakeRouter>();
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  CHECK(mapper.state() == UpnpPortMapper::State::mapping);
  settle(mapper, 1 * kS);
  REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
  const auto c = mapper.candidate();
  REQUIRE(c);
  CHECK(c->kind == CandidateKind::upnp);
  CHECK(c->address.port == 50000);
  CHECK(router->asked_lease_s == UpnpPortMapper::kLeaseS);
  CHECK(mapper.takeChanged());
  CHECK_FALSE(mapper.takeChanged());

  mapper.stop();
  CHECK(mapper.state() == UpnpPortMapper::State::idle);
  CHECK_FALSE(mapper.candidate());
  CHECK(mapper.takeChanged());
  CHECK(router->waitFor([&] { return router->removed.size() == 1; }));
}

TEST_CASE("no gateway: the mapper fails and offers nothing") {
  auto router = std::make_shared<FakeRouter>();
  router->has_gateway = false;
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  settle(mapper, 1 * kS);
  CHECK(mapper.state() == UpnpPortMapper::State::failed);
  CHECK_FALSE(mapper.candidate());
  CHECK_FALSE(mapper.takeChanged());
}

TEST_CASE("the lease is renewed at half time; a failed renewal takes the candidate away") {
  auto router = std::make_shared<FakeRouter>();
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  settle(mapper, 1 * kS);
  REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
  (void)mapper.takeChanged();

  mapper.poll(50 * kS);  // granted 100 s at t = 1 s: renew at 51 s
  CHECK(router->adds == 1);
  mapper.poll(51 * kS);
  CHECK(router->waitFor([&] { return router->adds == 2; }));
  pump(mapper, 52 * kS);  // collects the renewal: next one at 52 + 50 s
  CHECK(mapper.state() == UpnpPortMapper::State::mapped);
  mapper.poll(101 * kS);
  CHECK(router->waitFor([&] { return router->adds == 2; }));  // not yet
  CHECK_FALSE(mapper.takeChanged());  // the same mapping

  {
    std::lock_guard l(router->m);
    router->has_gateway = false;  // the router forgets UPnP
  }
  mapper.poll(102 * kS);  // renewed at 52 s: next at 102 s
  CHECK(router->waitFor([&] { return router->adds == 3; }));
  for (int i = 0; i < 500 && mapper.state() == UpnpPortMapper::State::mapped; ++i) {
    mapper.poll(103 * kS);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(mapper.state() == UpnpPortMapper::State::failed);
  CHECK_FALSE(mapper.candidate());
  CHECK(mapper.takeChanged());
}

TEST_CASE("a permanent lease is never renewed") {
  auto router = std::make_shared<FakeRouter>();
  router->grant_lease_s = 0;
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  settle(mapper, 1 * kS);
  REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
  mapper.poll(100'000 * kS);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(router->adds == 1);
}

TEST_CASE("a router that answers after the timeout: failed, and the late mapping is removed") {
  auto router = std::make_shared<FakeRouter>();
  router->gated = true;
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  CHECK(router->waitFor([&] { return router->adds == 1; }));
  mapper.poll(UpnpPortMapper::kTimeoutUs - 1);
  CHECK(mapper.state() == UpnpPortMapper::State::mapping);
  mapper.poll(UpnpPortMapper::kTimeoutUs);
  CHECK(mapper.state() == UpnpPortMapper::State::failed);
  router->release();
  bool removed = false;
  for (int i = 0; i < 500 && !removed; ++i) {
    mapper.poll(UpnpPortMapper::kTimeoutUs + 1);
    {
      // Never held while sleeping: the worker needs it to finish the late add and to remove it.
      std::lock_guard l(router->m);
      removed = router->removed.size() == 1;
    }
    if (!removed) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(removed);
  CHECK_FALSE(mapper.candidate());
}

TEST_CASE("destroying the mapper removes its mapping, even one still being made") {
  SUBCASE("a mapping in place") {
    auto router = std::make_shared<FakeRouter>();
    {
      UpnpPortMapper mapper(router);
      mapper.start(40000, 0);
      settle(mapper, 1 * kS);
      REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
    }
    CHECK(router->waitFor([&] { return router->removed.size() == 1; }));
  }
  SUBCASE("an add in flight: the destructor does not wait, and the worker undoes it") {
    auto router = std::make_shared<FakeRouter>();
    router->gated = true;
    {
      UpnpPortMapper mapper(router);
      mapper.start(40000, 0);
      CHECK(router->waitFor([&] { return router->adds == 1; }));
    }  // returns while add() is blocked
    router->release();
    CHECK(router->waitFor([&] { return router->removed.size() == 1; }));
  }
}

namespace {

std::set<std::uint16_t> activeOf(FakeRouter& r) {
  std::lock_guard l(r.m);
  return r.active;
}

}  // namespace

TEST_CASE("a cancelled add is undone before the next add, so it never closes the new mapping") {
  SUBCASE("start, stop and start again while the router is still answering") {
    auto router = std::make_shared<FakeRouter>();
    router->gated = true;
    UpnpPortMapper mapper(router);
    mapper.start(40000, 0);
    REQUIRE(router->waitFor([&] { return router->adds == 1; }));
    mapper.stop();
    mapper.start(40000, 1 * kS);
    router->release();
    settle(mapper, 2 * kS);
    REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
    CHECK(router->waitFor([&] { return router->adds == 2 && router->removed.size() == 1; }));
    pump(mapper, 3 * kS);  // anything queued behind would have run by now
    CHECK(mapper.candidate());
    CHECK(activeOf(*router) == std::set<std::uint16_t>{50000});  // the port the candidate names is open
  }
  SUBCASE("a timeout, then a retry, while the first add is still in the router") {
    auto router = std::make_shared<FakeRouter>();
    router->gated = true;
    UpnpPortMapper mapper(router);
    mapper.start(40000, 0);
    REQUIRE(router->waitFor([&] { return router->adds == 1; }));
    mapper.poll(UpnpPortMapper::kTimeoutUs);
    REQUIRE(mapper.state() == UpnpPortMapper::State::failed);
    mapper.start(40000, UpnpPortMapper::kTimeoutUs + 1);
    router->release();
    settle(mapper, UpnpPortMapper::kTimeoutUs + 2);
    REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
    CHECK(router->waitFor([&] { return router->adds == 2 && router->removed.size() == 1; }));
    pump(mapper, UpnpPortMapper::kTimeoutUs + 3);
    CHECK(mapper.candidate());
    CHECK(activeOf(*router) == std::set<std::uint16_t>{50000});
  }
}

TEST_CASE("destroying the mapper removes an add that finished but was never collected") {
  auto router = std::make_shared<FakeRouter>();
  {
    UpnpPortMapper mapper(router);
    mapper.start(40000, 0);
    REQUIRE(router->waitFor([&] { return router->adds == 1 && !router->active.empty(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // in `done`; nobody polls
  }
  CHECK(router->waitFor([&] { return router->active.empty() && router->removed.size() == 1; }));
}

TEST_CASE("a renewal that gets another port removes the old mapping") {
  auto router = std::make_shared<FakeRouter>();
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  settle(mapper, 1 * kS);
  REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
  (void)mapper.takeChanged();
  {
    std::lock_guard l(router->m);
    router->external_port = 50001;
  }
  mapper.poll(51 * kS);  // renewal due
  REQUIRE(router->waitFor([&] { return router->adds == 2; }));
  pump(mapper, 52 * kS);
  REQUIRE(mapper.candidate());
  CHECK(mapper.candidate()->address.port == 50001);
  CHECK(mapper.takeChanged());
  CHECK(router->waitFor([&] { return router->active == std::set<std::uint16_t>{50001}; }));
  std::lock_guard l(router->m);
  CHECK(router->removed == std::vector<std::uint16_t>{50000});
}

TEST_CASE("a renewal that times out removes the old mapping and the late answer") {
  auto router = std::make_shared<FakeRouter>();
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  settle(mapper, 1 * kS);
  REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
  {
    std::lock_guard l(router->m);
    router->gated = true;
    router->external_port = 50001;
  }
  mapper.poll(51 * kS);
  REQUIRE(router->waitFor([&] { return router->adds == 2; }));
  mapper.poll(51 * kS + UpnpPortMapper::kTimeoutUs);
  CHECK(mapper.state() == UpnpPortMapper::State::failed);
  CHECK_FALSE(mapper.candidate());
  router->release();
  CHECK(router->waitFor([&] { return router->removed.size() == 2 && router->active.empty(); }));
}

TEST_CASE("flush waits for the removal at exit, and gives up after its limit") {
  SUBCASE("a router that answers") {
    auto router = std::make_shared<FakeRouter>();
    UpnpPortMapper mapper(router);
    mapper.start(40000, 0);
    settle(mapper, 1 * kS);
    REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
    mapper.stop();
    CHECK(mapper.flush());
    CHECK(activeOf(*router).empty());
  }
  SUBCASE("a router that never answers") {
    auto router = std::make_shared<FakeRouter>();
    router->gated = true;
    UpnpPortMapper mapper(router);
    mapper.start(40000, 0);
    REQUIRE(router->waitFor([&] { return router->adds == 1; }));
    mapper.stop();
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(mapper.flush(std::chrono::milliseconds(100)));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    router->release();
    CHECK(mapper.flush());  // the late add undone
    CHECK(activeOf(*router).empty());
  }
  CHECK(UpnpPortMapper::kMaxFlush == std::chrono::milliseconds(2000));
}

TEST_CASE("a renewal with a new public IP and the same port keeps the port open") {
  for (const bool new_gateway : {false, true}) {
    CAPTURE(new_gateway);
    auto router = std::make_shared<FakeRouter>();
    UpnpPortMapper mapper(router);
    mapper.start(40000, 0);
    settle(mapper, 1 * kS);
    REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
    (void)mapper.takeChanged();
    {
      std::lock_guard l(router->m);
      router->external_ip = {203, 0, 113, 7};  // the router's public IP changed
      // The same router answering under another control URL (after a restart, say).
      if (new_gateway) router->gateway = "fake-restarted";
    }
    mapper.poll(51 * kS);  // renewal due
    REQUIRE(router->waitFor([&] { return router->adds == 2; }));
    pump(mapper, 52 * kS);
    REQUIRE(mapper.candidate());
    CHECK(mapper.candidate()->address.ip[0] == 203);
    CHECK(mapper.candidate()->address.port == 50000);
    CHECK(mapper.takeChanged());  // the address changed
    CHECK(mapper.flush());
    std::lock_guard l(router->m);
    CHECK(router->removed.empty());  // nothing closed the port just renewed
    CHECK(router->active == std::set<std::uint16_t>{50000});
  }
}

TEST_CASE("a failed renewal removes the old mapping") {
  auto router = std::make_shared<FakeRouter>();
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  settle(mapper, 1 * kS);
  REQUIRE(mapper.state() == UpnpPortMapper::State::mapped);
  {
    std::lock_guard l(router->m);
    router->has_gateway = false;  // the renewal is refused
  }
  mapper.poll(51 * kS);
  REQUIRE(router->waitFor([&] { return router->adds == 2; }));
  for (int i = 0; i < 500 && mapper.state() == UpnpPortMapper::State::mapped; ++i) {
    mapper.poll(52 * kS);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(mapper.state() == UpnpPortMapper::State::failed);
  CHECK_FALSE(mapper.candidate());
  CHECK(mapper.flush());
  std::lock_guard l(router->m);
  CHECK(router->removed == std::vector<std::uint16_t>{50000});
  CHECK(router->active.empty());
}

TEST_CASE("flush returns promptly when only cancelled adds were queued") {
  auto router = std::make_shared<FakeRouter>();
  router->gated = true;
  UpnpPortMapper mapper(router);
  mapper.start(40000, 0);
  REQUIRE(router->waitFor([&] { return router->adds == 1; }));
  mapper.stop();
  mapper.start(40000, 1 * kS);  // queued behind the held add
  mapper.stop();                // cancelled before it runs
  router->release();
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(mapper.flush());
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1000));
  std::lock_guard l(router->m);
  CHECK(router->adds == 1);  // the cancelled add never reached the router
  CHECK(router->active.empty());
}
