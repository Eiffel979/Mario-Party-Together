#pragma once

// The input delay the host picks from the round trips it measured in the lobby (ADR 0015 §3.4).

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace mpt::net::lobby {

inline constexpr std::uint8_t kMinAutoDelay = 2;
inline constexpr std::uint8_t kMaxAutoDelay = 15;

// D = clamp(ceil((rtt + 2 * jitter) / frame_period), 2, 15) in frames, for the peer that needs the
// most. `rtt` is the median of its samples. `jitter` is their 90th percentile (nearest rank: sorted sample
// number ceil(0.9 * n), counted from 1) minus the median, so a few late packets do not count.
// `samples_us` holds one list a peer (HostLobby::rttSamples()); a peer without a sample does not
// count, and with none at all the answer is 2. `chosen` is the host's own choice: it wins if it is
// 2 to 15, and is ignored otherwise. Pure: the same arguments always give the same answer.
std::uint8_t autoInputDelay(std::span<const std::vector<std::uint64_t>> samples_us, std::uint64_t frame_period_us,
                            std::optional<std::uint8_t> chosen = std::nullopt);

}  // namespace mpt::net::lobby
