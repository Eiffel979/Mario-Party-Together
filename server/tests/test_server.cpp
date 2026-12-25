// mpt_room_test_server: the real HTTP front and RoomService with a clock moved by hand and seeded
// ids, for server/tests/conformance. Listens on 127.0.0.1 only. Never deploy it.
//
//   mpt_room_test_server [--seed N]      prints "listening on http://127.0.0.1:<port>", then runs
//                                        until its standard input closes
//
// Controls, the same as server/worker/tests/test_entry.ts:
//   header x-test-source: <ip>    the source address of this request
//   /__test/info                  what this server is
//   /__test/advance?ms=N          moves the clock, waking long polls in order
//   /__test/sleeping              how many long polls are waiting

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "mpt/server/http_front.h"
#include "seeded_random.h"

namespace {

class VirtualClock : public mpt::server::Clock {
 public:
  std::int64_t nowMs() override {
    const std::lock_guard lock(mutex_);
    return now_;
  }

  void sleep(mpt::server::Nap& nap, std::int64_t ms) override {
    std::unique_lock lock(mutex_);
    const auto mine = sleepers_.emplace(now_ + ms, false);
    changed_.notify_all();
    changed_.wait(lock, [&] { return now_ >= mine->first || nap.ended; });
    sleepers_.erase(mine);
    changed_.notify_all();
  }

  void end(mpt::server::Nap& nap) override {
    const std::lock_guard lock(mutex_);
    nap.ended = true;
    changed_.notify_all();
  }

  // Stops at every wake-up time on the way, and lets the woken long polls look before going on.
  void advance(std::int64_t ms) {
    std::unique_lock lock(mutex_);
    const std::int64_t target = now_ + ms;
    while (!sleepers_.empty() && sleepers_.begin()->first <= target) {
      now_ = std::max(now_, sleepers_.begin()->first);
      changed_.notify_all();
      changed_.wait(lock, [&] { return sleepers_.empty() || sleepers_.begin()->first > now_; });
      // A woken poll either finishes or sleeps again: every request in progress but this one.
      changed_.wait_for(lock, std::chrono::seconds(10), [&] { return in_progress_ == sleepers_.size() + 1; });
    }
    now_ = target;
  }

  std::size_t sleeping() {
    const std::lock_guard lock(mutex_);
    return sleepers_.size();
  }
  void begin() {
    const std::lock_guard lock(mutex_);
    ++in_progress_;
  }
  void end() {
    const std::lock_guard lock(mutex_);
    --in_progress_;
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::int64_t now_ = 1'800'000'000'000;
  std::multimap<std::int64_t, bool> sleepers_;  // by wake-up time
  std::size_t in_progress_ = 0;
};

mpt::server::ApiResponse json(std::string body) {
  mpt::server::ApiResponse r;
  r.status = 200;
  r.body = std::move(body);
  return r;
}

}  // namespace

int main(int argc, char** argv) {
  std::uint32_t seed = 1;
  if (argc == 3 && std::string_view(argv[1]) == "--seed") {
    seed = static_cast<std::uint32_t>(std::strtoul(argv[2], nullptr, 10));
  }
  VirtualClock clock;
  mpt::server::RoomService service{mpt::server::test::SeededRandom(seed)};
  mpt::server::HttpFront::Options options;
  options.source_header = "x-test-source";
  options.on_request = [&clock](bool starts) { starts ? clock.begin() : clock.end(); };
  options.intercept = [&clock](std::string_view target) -> std::optional<mpt::server::ApiResponse> {
    constexpr std::string_view kAdvance = "/__test/advance?ms=";
    if (target == "/__test/info") return json(R"({"impl":"cpp","controls":true})");
    if (target == "/__test/sleeping") return json("{\"count\":" + std::to_string(clock.sleeping()) + "}");
    if (target.starts_with(kAdvance)) {
      clock.advance(std::strtoll(std::string(target.substr(kAdvance.size())).c_str(), nullptr, 10));
      return json("{}");
    }
    return std::nullopt;
  };
  mpt::server::HttpFront front(service, clock, options);
  const auto port = front.bind("127.0.0.1", 0);
  if (!port) return 1;
  std::printf("listening on http://127.0.0.1:%d\n", *port);
  std::fflush(stdout);
  std::thread([] {
    while (std::getchar() != EOF) {
    }
    std::_Exit(0);  // long polls may still be waiting for a clock nobody moves
  }).detach();
  front.run();
  return 0;
}
