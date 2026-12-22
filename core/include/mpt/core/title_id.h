#pragma once

#include <array>
#include <optional>
#include <string_view>

namespace mpt {

// Every mainline title the shell knows about. Values are stable and appear in
// save states, replays and netplay handshakes, so never reorder. 10 and 11 were smp and mpss (the
// Switch titles, not part of the project): reserved, never reuse them (ADR 0016 ruling A-5).
enum class TitleId : unsigned char {
  mp1 = 0,
  mp2,
  mp3,
  mp4,
  mp5,
  mp6,
  mp7,
  mp8,
  mp9,
  mp10,
};

inline constexpr std::array<TitleId, 10> kAllTitles = {
    TitleId::mp1, TitleId::mp2, TitleId::mp3, TitleId::mp4, TitleId::mp5, TitleId::mp6,
    TitleId::mp7, TitleId::mp8, TitleId::mp9, TitleId::mp10,
};

// Short ID used in content IDs, file names and docs ("mp4", "mp10", ...).
std::string_view to_string(TitleId id);
std::optional<TitleId> parse_title_id(std::string_view text);

}  // namespace mpt
