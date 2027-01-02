#pragma once

// What the online screens remember between runs, in <user data>/online.json: the last room's
// settings, the manual port, and games to rebuild from scratch. Never a password.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/title_id.h"
#include "mpt/ui/model/online_room.h"

namespace mpt::ui {

inline constexpr std::size_t kMaxRoomName = 32;  // characters (ADR 0015 §5.4)
inline constexpr std::uint16_t kMinManualPort = 1024;

struct OnlineSettings {
  std::string name = "My room";
  bool listed = false;
  Region region = Region::europe;
  std::uint8_t seats_here = 1;
  std::uint16_t manual_port = 0;  // 0, or from kMinManualPort on
  std::string manual_address{};
  std::vector<TitleId> rebuild{};  // before the next online play

  // Anything missing, damaged or out of range keeps its default.
  static OnlineSettings parse(std::string_view json);
  std::string to_json() const;

  friend bool operator==(const OnlineSettings&, const OnlineSettings&) = default;
};

}  // namespace mpt::ui
