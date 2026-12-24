#pragma once

// Words that no player should meet in the online texts (P2-62).

#include <algorithm>
#include <cctype>
#include <string>

namespace mpt::ui::test {

inline std::string developer_word(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  for (const char* word : {"sync", "frame", "checkpoint", "lockstep", "peer", "hash", "tick", "packet", "rtt", "latency", "resim",
                           "simulat", "session", "timeout", "protocol", "malformed", "runtime", "driver", "libsodium", "recover"}) {
    if (text.find(word) != std::string::npos) return word;
  }
  return {};
}

}  // namespace mpt::ui::test
