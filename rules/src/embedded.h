// Data files compiled into the library (rules/CMakeLists.txt): the schema, the title rules and the
// built-in presets. Embedding them means every copy of one app version reads the same bytes, which
// the canonical ruleset hash relies on.
#pragma once

#include <optional>
#include <span>
#include <string_view>

namespace mpt::rules::embedded {

struct File {
  std::string_view path;  // relative to rules/, with '/' separators: "schema/ruleset.v1.schema.json"
  std::string_view text;
};

std::span<const File> files();  // in the order rules/CMakeLists.txt lists them

inline std::optional<std::string_view> find(std::string_view path) {
  for (const File& f : files())
    if (f.path == path) return f.text;
  return std::nullopt;
}

}  // namespace mpt::rules::embedded
