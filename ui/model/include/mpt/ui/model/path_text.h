#pragma once

// Paths as UTF-8 text and back. std::filesystem's own conversions throw on Windows for a name
// that is not valid Unicode (an unpaired surrogate), which any program can create. These never
// throw: use them for every path in ui/.

#include <filesystem>
#include <optional>
#include <string>

namespace mpt::ui {

// Exact, or nullopt when the path is not valid Unicode.
std::optional<std::string> path_text(const std::filesystem::path& path);
// For showing it: U+FFFD stands for what is not valid.
std::string to_utf8(const std::filesystem::path& path);
// On Windows, broken UTF-8 becomes U+FFFD: a path to no file. Elsewhere the bytes are kept.
std::filesystem::path from_utf8(const std::string& text);

}  // namespace mpt::ui
