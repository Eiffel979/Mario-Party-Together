// File reading and SQLite availability for aurora's renderer sources (ADR 0009, P2-21 amendment
// item 8). The game module links no SDL, libpng or zlib: aurora's pipeline-cache seed reader uses
// these functions instead of SDL_IOStream, and on Windows its SQLite is the system's winsqlite3.dll,
// whose header and import library come from the Windows SDK.
#pragma once

#include <cstddef>
#include <cstdint>

namespace mpt::gx::host_io {

struct File;

// Opens a file for reading; the path is UTF-8. nullptr if it cannot be opened.
File* open_read(const char* utf8_path) noexcept;
void close(File* file) noexcept;
bool seek(File* file, std::int64_t offset) noexcept;
// Bytes read; 0 at the end of the file or on an error (at_eof tells which).
std::size_t read(File* file, void* dst, std::size_t bytes) noexcept;
bool at_eof(File* file) noexcept;
// The file's size in bytes, or -1.
std::int64_t size(File* file) noexcept;

// True if SQLite can be called. On Windows: winsqlite3.dll is loaded from System32 and exports every
// function aurora calls (kSqliteFunctions in host_io.cpp), at a version with all the SQL it uses. It is
// delay-loaded, so a missing or old DLL only means no pipeline or shader cache, never a module that
// fails to load. Elsewhere SQLite is linked normally and this is always true.
bool sqlite_available() noexcept;

}  // namespace mpt::gx::host_io
