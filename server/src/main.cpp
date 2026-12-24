// mpt_room_server: the self-hosted room-listing service (server/README.md).

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "mpt/server/http_front.h"
#include "mpt/server/random.h"

namespace {

// Monotonic, so a change of the system time neither expires nor revives a room.
class SteadyClock : public mpt::server::Clock {
 public:
  std::int64_t nowMs() override {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }
  void sleepMs(std::int64_t ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
};

int usage() {
  std::fputs(
      "usage: mpt_room_server [--bind ADDRESS] [--port PORT] [--source-header NAME]\n"
      "  --bind           address to listen on (default 127.0.0.1, for a reverse proxy on this machine)\n"
      "  --port           TCP port (default 8080)\n"
      "  --source-header  header in which that proxy names the client, e.g. X-Forwarded-For\n",
      stderr);
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  std::string address = "127.0.0.1";
  int port = 8080;
  mpt::server::HttpFront::Options options;
  for (int i = 1; i < argc; i += 2) {
    const std::string_view name = argv[i];
    if (i + 1 >= argc) return usage();
    const std::string value = argv[i + 1];
    if (name == "--bind") {
      address = value;
    } else if (name == "--port") {
      char* end = nullptr;
      const long p = std::strtol(value.c_str(), &end, 10);
      if (value.empty() || *end != '\0' || p < 0 || p > 65535) return usage();
      port = static_cast<int>(p);
    } else if (name == "--source-header") {
      options.source_header = value;
    } else {
      return usage();
    }
  }

  SteadyClock clock;
  mpt::server::RoomService service(mpt::server::systemRandom());
  mpt::server::HttpFront front(service, clock, options);
  const auto bound = front.bind(address, port);
  if (!bound) {
    std::fprintf(stderr, "cannot listen on %s port %d\n", address.c_str(), port);
    return 1;
  }
  std::printf("listening on %s port %d\n", address.c_str(), *bound);
  std::fflush(stdout);

  std::mutex mutex;
  std::condition_variable wake;
  bool done = false;
  std::thread ticker([&] {
    std::unique_lock lock(mutex);
    while (!wake.wait_for(lock, std::chrono::seconds(1), [&] { return done; })) front.tick();
  });
  front.run();
  {
    const std::lock_guard lock(mutex);
    done = true;
  }
  wake.notify_all();
  ticker.join();
  return 0;
}
