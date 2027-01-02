#include "mpt/asset_import/in_use.h"

#ifdef _WIN32
#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include "mpt/asset_import/fs_retry.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mpt::asset_import {

namespace fs = std::filesystem;

#ifdef _WIN32
namespace {

// Opening for DELETE fails with a sharing violation exactly when someone has the file open without
// FILE_SHARE_DELETE. Our own handle shares everything and is closed at once. Other errors (the file
// is gone, no permission) do not mean "in use".
bool is_held(const fs::path& file) {
  const HANDLE handle = CreateFileW(file.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
  CloseHandle(handle);
  return false;
}

}  // namespace

std::optional<fs::path> find_file_in_use(const fs::path& dir) {
  std::vector<fs::path> held;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(extended_length_path(dir), ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code type_ec;
    if (it->symlink_status(type_ec).type() != fs::file_type::directory) it.disable_recursion_pending();  // a link
    if (it->is_regular_file(type_ec) && is_held(it->path())) held.push_back(it->path());
  }
  // 20, 40, 80, 160, 320 and 320 ms: just under a second for a scanner to let go.
  std::chrono::milliseconds delay{20};
  for (int retry = 0; retry < 6 && !held.empty(); ++retry) {
    std::this_thread::sleep_for(delay);
    delay = std::min(delay * 2, std::chrono::milliseconds{320});
    std::erase_if(held, [](const fs::path& file) { return !is_held(file); });
  }
  if (held.empty()) return std::nullopt;
  return held.front();
}
#else
std::optional<fs::path> find_file_in_use(const fs::path&) { return std::nullopt; }
#endif

}  // namespace mpt::asset_import
