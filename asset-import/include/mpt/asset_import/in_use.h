#pragma once

// Is a finished build in use, so that it cannot be replaced now? (P2-23, ADR 0015 amendment for
// #189, item 2.)
//
// On Windows a folder cannot be renamed while a file below it is open, and BuildCache replaces a
// build by renaming its folder. A process that has a game module loaded keeps the module's file open
// with FILE_SHARE_READ only. BuildCache asks here before it builds, so that a rebuild is refused at
// once and not after minutes of compiling.

#include <filesystem>
#include <optional>

namespace mpt::asset_import {

// A file below `dir` that some process (this one included) holds open without sharing deletion, or
// nullopt. A file held only briefly, as by a virus scanner, is asked about again for up to about 1 s.
// Changes nothing. It answers for this moment only: a process can open a file right after it.
// It does not see a folder that is held itself (a program's working folder, for example).
// Always nullopt on POSIX, where an open file does not block a rename (the Linux rule is D-2's).
std::optional<std::filesystem::path> find_file_in_use(const std::filesystem::path& dir);

}  // namespace mpt::asset_import
