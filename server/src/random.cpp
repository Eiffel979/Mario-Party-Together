#include "mpt/server/random.h"

#include <cstdlib>

#include <sodium.h>

namespace mpt::server {

RoomService::Random systemRandom() {
  if (sodium_init() < 0) std::abort();  // no system random source: nothing safe can follow
  return [](std::span<std::uint8_t> out) { randombytes_buf(out.data(), out.size()); };
}

}  // namespace mpt::server
