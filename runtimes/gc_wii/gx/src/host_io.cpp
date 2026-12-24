#include "host_io.hpp"

#include <cstdio>
#include <filesystem>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mpt::gx::host_io {

struct File {
  std::FILE* f = nullptr;
};

File* open_read(const char* utf8_path) noexcept {
  if (utf8_path == nullptr) return nullptr;
  try {
    const std::filesystem::path path(std::u8string(reinterpret_cast<const char8_t*>(utf8_path)));
#ifdef _WIN32
    std::FILE* f = _wfopen(path.c_str(), L"rb");
#else
    std::FILE* f = std::fopen(path.c_str(), "rb");
#endif
    if (f == nullptr) return nullptr;
    return new File{f};
  } catch (...) {
    return nullptr;
  }
}

void close(File* file) noexcept {
  if (file == nullptr) return;
  std::fclose(file->f);
  delete file;
}

bool seek(File* file, std::int64_t offset) noexcept {
  if (file == nullptr || offset < 0) return false;
#ifdef _WIN32
  return _fseeki64(file->f, offset, SEEK_SET) == 0;
#else
  return fseeko(file->f, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

std::size_t read(File* file, void* dst, std::size_t bytes) noexcept {
  if (file == nullptr) return 0;
  return std::fread(dst, 1, bytes, file->f);
}

bool at_eof(File* file) noexcept { return file != nullptr && std::feof(file->f) != 0; }

std::int64_t size(File* file) noexcept {
  if (file == nullptr) return -1;
#ifdef _WIN32
  const std::int64_t here = _ftelli64(file->f);
  if (here < 0 || _fseeki64(file->f, 0, SEEK_END) != 0) return -1;
  const std::int64_t end = _ftelli64(file->f);
  if (_fseeki64(file->f, here, SEEK_SET) != 0) return -1;
#else
  const std::int64_t here = ftello(file->f);
  if (here < 0 || fseeko(file->f, 0, SEEK_END) != 0) return -1;
  const std::int64_t end = ftello(file->f);
  if (fseeko(file->f, static_cast<off_t>(here), SEEK_SET) != 0) return -1;
#endif
  return end;
}

#ifdef _WIN32
// Every SQLite function aurora's renderer sources call. gx/CMakeLists.txt checks this list against
// the patched sources at configure time, so a pin bump that calls a new function fails the configure
// instead of a delay-load at run time.
constexpr const char* kSqliteFunctions[] = {
    "sqlite3_bind_blob",      "sqlite3_bind_blob64",  "sqlite3_bind_int",      "sqlite3_bind_int64",
    "sqlite3_bind_null",      "sqlite3_changes64",    "sqlite3_clear_bindings", "sqlite3_close",
    "sqlite3_column_blob",    "sqlite3_column_bytes", "sqlite3_column_int",    "sqlite3_column_int64",
    "sqlite3_errmsg",         "sqlite3_exec",         "sqlite3_finalize",      "sqlite3_libversion",
    "sqlite3_libversion_number", "sqlite3_open",      "sqlite3_open_v2",       "sqlite3_prepare_v3",
    "sqlite3_reset",          "sqlite3_snprintf",     "sqlite3_step",          "sqlite3_vfs_find",
    "sqlite3_vfs_register",
};
// sqlite3_changes64 is the newest function (3.37.0); UPSERT needs 3.24.0, prepare_v3 3.20.0.
constexpr int kMinSqliteVersion = 3037000;

static bool probe_sqlite() noexcept {
  // System32 only: a winsqlite3.dll beside the program is never used. The delay-load helper then finds
  // this already loaded module by its name.
  HMODULE dll = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (dll == nullptr) return false;
  for (const char* name : kSqliteFunctions) {
    if (GetProcAddress(dll, name) == nullptr) return false;
  }
  using VersionFn = int(__stdcall*)();
  auto version = reinterpret_cast<VersionFn>(
      reinterpret_cast<void*>(GetProcAddress(dll, "sqlite3_libversion_number")));
  return version() >= kMinSqliteVersion;
}

bool sqlite_available() noexcept {
  static const bool available = probe_sqlite();
  return available;
}
#else
bool sqlite_available() noexcept { return true; }
#endif

}  // namespace mpt::gx::host_io
