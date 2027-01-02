#include "mpt/asset_import/fs_retry.h"

#include <algorithm>
#include <thread>

namespace mpt::asset_import {

namespace fs = std::filesystem;

bool is_transient_rename_error(const std::error_code& ec) {
  if (!ec) return false;
  if (ec == std::errc::permission_denied) return true;
#ifdef _WIN32
  // Win32 codes, spelled out to keep <windows.h> out of this file. (On POSIX,
  // system_category values are errno values, where 5, 32 and 33 mean other things.)
  constexpr int kErrorAccessDenied = 5;
  constexpr int kErrorSharingViolation = 32;
  constexpr int kErrorLockViolation = 33;
  if (ec.category() == std::system_category()) {
    const int value = ec.value();
    return value == kErrorAccessDenied || value == kErrorSharingViolation || value == kErrorLockViolation;
  }
#endif
  return false;
}

void rename_with_retry(const fs::path& from, const fs::path& to, std::error_code& ec, const RenameRetryPolicy& policy,
                       const RenameFunction& rename, const SleepFunction& sleep) {
  std::chrono::milliseconds delay = policy.first_delay;
  for (int retry = 0;; ++retry) {
    ec.clear();
    rename(from, to, ec);
    if (!ec || !is_transient_rename_error(ec) || retry >= policy.max_retries) return;
    sleep(delay);
    delay = std::min(delay * 2, policy.max_delay);
  }
}

fs::path extended_length_path(const fs::path& path) {
#ifdef _WIN32
  std::error_code ec;
  const fs::path absolute = fs::absolute(path, ec);
  if (ec) return path;
  const std::wstring text = absolute.lexically_normal().make_preferred().native();
  if (text.starts_with(L"\\\\?\\")) return absolute;
  if (text.starts_with(L"\\\\")) return fs::path(L"\\\\?\\UNC\\" + text.substr(2));
  return fs::path(L"\\\\?\\" + text);
#else
  return path;
#endif
}

bool is_real_directory(const fs::path& path) {
  std::error_code ec;
  return fs::symlink_status(path, ec).type() == fs::file_type::directory;  // a junction has its own type
}

void remove_all_long_paths(const fs::path& path, std::error_code& ec) {
  ec.clear();
  fs::remove_all(path, ec);
#ifdef _WIN32
  if (ec) {
    ec.clear();
    fs::remove_all(extended_length_path(path), ec);
  }
#endif
}

void rename_with_retry(const fs::path& from, const fs::path& to, std::error_code& ec) {
#ifdef _WIN32
  rename_with_retry(
      from, to, ec, RenameRetryPolicy{},
      [](const fs::path& a, const fs::path& b, std::error_code& e) { fs::rename(a, b, e); },
      [](std::chrono::milliseconds d) { std::this_thread::sleep_for(d); });
#else
  fs::rename(from, to, ec);
#endif
}

}  // namespace mpt::asset_import
