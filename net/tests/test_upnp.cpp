// UpnpPortMapper over a fake router (no network, no real gateway).

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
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
  int adds = 0;
  std::uint32_t asked_lease_s = 0;
  std::vector<std::uint16_t> removed;  // external ports

  std::optional<Mapping> add(std::uint16_t internal_port, std::uint32_t lease_s) override {
    std::unique_lock l(m);
    ++adds;
    cv.notify_all();
    cv.wait(l, [&] { return !gated; });
    asked_lease_s = lease_s;  // checked on the test thread
    if (!has_gateway) return std::nullopt;
    Mapping mp;
    mp.external.family = NetAddress::Family::ipv4;
    mp.external.ip = {198, 51, 100, 20};
    mp.external.port = external_port;
    mp.internal_port = internal_port;
    mp.lease_s = grant_lease_s;
    mp.gateway = "fake";
    return mp;
  }
  void remove(const Mapping& mp) override {
    std::lock_guard l(m);
    removed.push_back(mp.external.port);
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
    std::lock_guard l(router->m);
    removed = router->removed.size() == 1;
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
