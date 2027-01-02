#pragma once

// A temporary folder of this test process's own, so that two runs at once (from two worktrees, say)
// do not take each other's files away. Removed when the process ends.

#include <filesystem>
#include <random>
#include <string>
#include <system_error>

namespace mpt::ui::test {

inline const std::filesystem::path& temp_root() {
  struct Root {
    std::filesystem::path path;
    Root() {
      std::random_device random;
      do {
        path = std::filesystem::temp_directory_path() / ("mpt_ui_tests_" + std::to_string(random()));
      } while (!std::filesystem::create_directory(path));
    }
    ~Root() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  };
  static const Root root;
  return root.path;
}

}  // namespace mpt::ui::test
