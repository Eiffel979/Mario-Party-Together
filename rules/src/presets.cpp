// Built-in presets (mpt/rules/presets.h).
#include "mpt/rules/presets.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "embedded.h"

namespace mpt::rules {

const std::vector<Preset>& builtin_presets() {
  static const std::vector<Preset> presets = [] {
    constexpr std::string_view kDir = "presets/";
    constexpr std::string_view kExt = ".json";
    std::vector<Preset> out;
    for (const embedded::File& f : embedded::files()) {
      if (f.path.substr(0, kDir.size()) != kDir || f.path.size() <= kDir.size() + kExt.size() ||
          f.path.substr(f.path.size() - kExt.size()) != kExt)
        continue;
      ParseOutcome parsed = parse_ruleset(f.text);
      if (!parsed.ruleset) {
        for (const Diagnostic& d : parsed.diagnostics)
          std::fprintf(stderr, "rules: built-in %.*s: %s\n", static_cast<int>(f.path.size()), f.path.data(), to_string(d).c_str());
        std::abort();
      }
      const std::string_view id = f.path.substr(kDir.size(), f.path.size() - kDir.size() - kExt.size());
      out.push_back({std::string(id), std::move(*parsed.ruleset)});
    }
    std::sort(out.begin(), out.end(), [](const Preset& a, const Preset& b) { return a.id < b.id; });
    return out;
  }();
  return presets;
}

}  // namespace mpt::rules
