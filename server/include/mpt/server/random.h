#pragma once

#include "mpt/server/room_service.h"

namespace mpt::server {

// The operating system's random source (libsodium), for a real server.
RoomService::Random systemRandom();

}  // namespace mpt::server
